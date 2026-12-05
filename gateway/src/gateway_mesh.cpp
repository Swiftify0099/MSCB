#include "gateway_mesh.h"

#include <cstdio>
#include <time.h>
#include "app_config.h"

namespace mscb {

namespace {
constexpr uint32_t kGatewayBeaconIntervalMs = 4000;
constexpr uint32_t kCmdTxSpacingMs          = 120;
constexpr uint32_t kOtaStepSpacingMs        = 90;
constexpr uint32_t kOfflineEvalIntervalMs   = 1000;
constexpr uint32_t kMinValidUnixEpoch       = 1700000000UL;
} // namespace

bool GatewayMesh::isGatewayTimeValid(uint32_t& outUnixEpoch) {
    const time_t now = time(nullptr);
    if (now >= static_cast<time_t>(kMinValidUnixEpoch)) {
        outUnixEpoch = static_cast<uint32_t>(now);
        return true;
    }
    outUnixEpoch = 0;
    return false;
}

GatewayMesh::GatewayMesh(LoraRadio& radio,
                         PoleRegistryStore& registry,
                         ConfigStore& configStore,
                         GatewayOtaManager& otaMgr)
    : radio_(radio), registry_(registry), configStore_(configStore), otaMgr_(otaMgr) {
    cmdMutex_ = xSemaphoreCreateMutex();
}

void GatewayMesh::syncSecurityKey() {
    const auto& cfg = configStore_.get();
    if (cfg.meshAesKeyHex != activeKeyHex_) {
        activeKeyHex_ = cfg.meshAesKeyHex;
        if (!activeKeyHex_.empty() && codec_.setKeyHex(activeKeyHex_)) {
            codec_.setNonceState(mesh::kGatewayNodeId, cfg.meshBootEpoch);
            Serial.println("[MeshSec] AES-128-GCM mesh security key active.");
        } else {
            codec_.clearKey();
        }
    }
}

void GatewayMesh::begin() {
    noticeQueue_ = xQueueCreate(16, sizeof(MeshAdminNotice));
    lastBeaconMs_ = 0;
    dedup_.clear();

    syncSecurityKey();

    // Seed CommandManager with persisted per-Pole SEQ so SEQ strictly increases across reboots
    const auto all = registry_.snapshotAll();
    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    for (const auto& p : all) {
        if (p.lastCmdSeq > 0) {
            cmdMgr_.seedMinSeqForPole(p.poleId, p.lastCmdSeq);
        }
    }
    xSemaphoreGive(cmdMutex_);
}

bool GatewayMesh::isSecurityReady() const {
    return codec_.isKeyConfigured();
}

void GatewayMesh::enqueueNotice(const MeshAdminNotice& notice) {
    if (!noticeQueue_) return;
    xQueueSend(noticeQueue_, &notice, 0);
}

bool GatewayMesh::dequeueAdminNotice(MeshAdminNotice& outNotice) {
    if (!noticeQueue_) return false;
    return xQueueReceive(noticeQueue_, &outNotice, 0) == pdTRUE;
}

bool GatewayMesh::transmitPacket(const mesh::MeshPacket& pkt) {
    if (!radio_.isReady()) {
        return false;
    }
    uint8_t wire[mesh::kMaxPacketBytes];
    size_t wireLen = 0;
    if (!mesh::encodePacket(pkt, wire, sizeof(wire), wireLen)) {
        return false;
    }
    if (radio_.sendFrame(wire, wireLen)) {
        ++txCount_;
        return true;
    }
    return false;
}

void GatewayMesh::sendGatewayBeacon() {
    mesh::MeshPacket pkt;
    pkt.msgType     = mesh::MeshMsgType::GATEWAY_BEACON;
    pkt.originId    = mesh::kGatewayNodeId;
    pkt.finalDestId = mesh::kBroadcastNodeId;
    pkt.prevHopId   = mesh::kGatewayNodeId;
    pkt.nextHopId   = mesh::kBroadcastNodeId;
    pkt.packetId    = nextPacketId_++;
    pkt.hopCount    = 0;
    pkt.maxHops     = 1;

    mesh::GatewayBeaconPayload bp{++beaconSeq_};
    if (mesh::encodeGatewayBeacon(bp, pkt.payload, sizeof(pkt.payload), pkt.payloadLen)) {
        transmitPacket(pkt);
    }
}

bool GatewayMesh::sendRouteAssign(uint64_t poleId) {
    PoleRecord rec;
    if (!registry_.findCopy(poleId, rec)) {
        return false;
    }

    std::vector<uint64_t> route;
    if (!registry_.computeRouteTo(poleId, route) || route.empty()) {
        route.clear();
        route.push_back(poleId);
    }

    mesh::RouteAssignPayload assign;
    assign.regState = static_cast<uint8_t>(
        rec.state == PoleRegState::ACTIVE
            ? mesh::RegStateWire::ACTIVE
            : (rec.state == PoleRegState::DELETED
                   ? mesh::RegStateWire::DELETED
                   : mesh::RegStateWire::UNREGISTERED_OR_PENDING));
    assign.assignedParentId = rec.parentId;
    assign.epoch            = millis() / 1000UL;

    uint8_t inner[32];
    uint8_t innerLen = 0;
    if (!mesh::encodeRouteAssign(assign, inner, sizeof(inner), innerLen)) {
        return false;
    }

    mesh::MeshPacket pkt;
    pkt.msgType     = mesh::MeshMsgType::ROUTE_ASSIGN;
    pkt.originId    = mesh::kGatewayNodeId;
    pkt.finalDestId = poleId;
    pkt.prevHopId   = mesh::kGatewayNodeId;
    pkt.nextHopId   = route[0];
    pkt.packetId    = nextPacketId_++;
    pkt.hopCount    = 0;
    pkt.maxHops     = mesh::kMaxMeshHops;

    if (!mesh::wrapRouteEnvelope(route, inner, innerLen, pkt.payload, sizeof(pkt.payload), pkt.payloadLen)) {
        return false;
    }

    return transmitPacket(pkt);
}

bool GatewayMesh::sendMeshPing(uint64_t targetPoleId, std::string& outError) {
    if (!radio_.isReady()) {
        outError = "LoRa radio is not operational (" + std::string(radio_.statusSummary().c_str()) + ").";
        return false;
    }
    PoleRecord rec;
    if (!registry_.findCopy(targetPoleId, rec)) {
        outError = "Pole not found in registry.";
        return false;
    }
    std::vector<uint64_t> route;
    if (!registry_.computeRouteTo(targetPoleId, route) || route.empty()) {
        outError = "No active multi-hop route to target Pole.";
        return false;
    }

    const uint32_t nonce = nextPingNonce_++;
    const uint32_t nowMs = millis();

    mesh::MeshPingPayload ping{nonce, nowMs};
    uint8_t inner[16];
    uint8_t innerLen = 0;
    if (!mesh::encodeMeshPing(ping, inner, sizeof(inner), innerLen)) {
        outError = "Failed to encode ping payload.";
        return false;
    }

    mesh::MeshPacket pkt;
    pkt.msgType     = mesh::MeshMsgType::MESH_PING;
    pkt.originId    = mesh::kGatewayNodeId;
    pkt.finalDestId = targetPoleId;
    pkt.prevHopId   = mesh::kGatewayNodeId;
    pkt.nextHopId   = route[0];
    pkt.packetId    = nextPacketId_++;
    pkt.hopCount    = 0;
    pkt.maxHops     = mesh::kMaxMeshHops;

    if (!mesh::wrapRouteEnvelope(route, inner, innerLen, pkt.payload, sizeof(pkt.payload), pkt.payloadLen)) {
        outError = "Route exceeds max payload/hop limit.";
        return false;
    }

    if (!transmitPacket(pkt)) {
        outError = "LoRa TX failed.";
        return false;
    }

    pendingPingNonce_  = nonce;
    pendingPingTarget_ = targetPoleId;
    pendingPingTxMs_   = nowMs;
    return true;
}

bool GatewayMesh::enqueueRelayCommands(const std::vector<CommandTargetSpec>& targets,
                                       uint8_t action,
                                       CommandScope scope,
                                       EnqueueBatchResult& outResult,
                                       std::string& outError) {
    syncSecurityKey();
    if (!codec_.isKeyConfigured()) {
        outError = "Mesh AES-128-GCM key not provisioned. Configure via Serial `SET_MESH_KEY <32hex>`.";
        return false;
    }
    if (targets.empty()) {
        outError = "No Active Registered target Poles selected.";
        return false;
    }

    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    outResult = cmdMgr_.enqueueTargets(targets, action, scope, millis());
    xSemaphoreGive(cmdMutex_);

    if (outResult.queuedCount == 0) {
        outError = "No valid target Poles queued.";
        return false;
    }
    return true;
}

std::vector<PoleCommandRecord> GatewayMesh::snapshotRecentCommands(size_t maxItems) const {
    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    auto copy = cmdMgr_.snapshotRecent(maxItems);
    xSemaphoreGive(cmdMutex_);
    return copy;
}

bool GatewayMesh::startPoleOtaCampaign(const std::vector<PoleRecord>& targets, std::string& outError) {
    syncSecurityKey();
    if (!codec_.isKeyConfigured()) {
        outError = "Mesh AES-128-GCM key not provisioned.";
        return false;
    }
    if (!radio_.isReady()) {
        outError = "LoRa radio is not operational (" + std::string(radio_.statusSummary().c_str()) + ").";
        return false;
    }
    const auto staged = otaMgr_.stagedPoleInfo();
    if (!staged.ready) {
        outError = "No Pole ESP32 firmware staged yet. Stage a Pole .bin first.";
        return false;
    }
    if (targets.empty()) {
        outError = "No Active Registered Poles selected for OTA.";
        return false;
    }

    std::vector<ota::OtaPoleJob> jobs;
    jobs.reserve(targets.size());
    for (const auto& t : targets) {
        if (t.state != PoleRegState::ACTIVE) continue;
        ota::OtaPoleJob j;
        j.poleId     = t.poleId;
        j.poleName   = t.name;
        j.isIndirect = (t.parentId != mesh::kGatewayNodeId);
        jobs.push_back(j);
    }
    if (jobs.empty()) {
        outError = "No Active target Poles available.";
        return false;
    }

    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    if (otaCampaign_.isRunning()) {
        xSemaphoreGive(cmdMutex_);
        outError = "An OTA campaign is already in progress. Check OTA Status.";
        return false;
    }
    const bool ok = otaCampaign_.startCampaign(jobs,
                                               staged.totalBytes,
                                               staged.totalChunks,
                                               staged.sha256,
                                               millis());
    xSemaphoreGive(cmdMutex_);
    if (!ok) {
        outError = "Failed to initialize OTA campaign.";
        return false;
    }
    return true;
}

std::vector<ota::OtaPoleJob> GatewayMesh::snapshotOtaJobs() const {
    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    auto copy = otaCampaign_.jobs();
    xSemaphoreGive(cmdMutex_);
    return copy;
}

bool GatewayMesh::isPoleOtaRunning() const {
    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    const bool r = otaCampaign_.isRunning();
    xSemaphoreGive(cmdMutex_);
    return r;
}

void GatewayMesh::drivePoleOtaCampaign() {
    const uint32_t now = millis();
    if (now - lastOtaStepMs_ < kOtaStepSpacingMs) {
        return;
    }
    lastOtaStepMs_ = now;

    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    const auto timeoutErrors = otaCampaign_.checkTimeouts(now);
    ota::OtaPoleJob* job = otaCampaign_.currentActiveJob();
    ota::OtaPoleJob jobCopy{};
    bool hasJob = (job != nullptr);
    if (hasJob) {
        jobCopy = *job;
    }
    const uint32_t totalBytes = otaCampaign_.stagedTotalBytes();
    const uint16_t totalChunks = otaCampaign_.stagedTotalChunks();
    uint8_t shaCopy[ota::kSha256Bytes]{};
    memcpy(shaCopy, otaCampaign_.stagedSha256(), ota::kSha256Bytes);
    xSemaphoreGive(cmdMutex_);

    for (const auto& errJob : timeoutErrors) {
        MeshAdminNotice n;
        n.type   = MeshNoticeType::POLE_OTA_EVENT;
        n.poleId = errJob.poleId;
        std::snprintf(n.detail, sizeof(n.detail), "%s: %s",
                      errJob.poleName.c_str(), errJob.detail.c_str());
        enqueueNotice(n);
    }

    if (!hasJob || !radio_.isReady()) {
        return;
    }

    if (jobCopy.state == ota::OtaJobState::AWAITING_FINAL_VERIFY) {
        return; // Waiting for target Pole to reboot and report INSTALLED_VERIFIED
    }

    std::vector<uint64_t> route;
    if (!registry_.computeRouteTo(jobCopy.poleId, route) || route.empty()) {
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        ota::OtaPoleJob* active = otaCampaign_.currentActiveJob();
        if (active && active->poleId == jobCopy.poleId) {
            active->state  = ota::OtaJobState::UNREACHABLE;
            active->detail = "No active multi-hop route to target Pole";
            otaCampaign_.advanceToNextJob(now);
        }
        xSemaphoreGive(cmdMutex_);
        MeshAdminNotice n;
        n.type   = MeshNoticeType::POLE_OTA_EVENT;
        n.poleId = jobCopy.poleId;
        std::snprintf(n.detail, sizeof(n.detail), "%s: Unreachable (no active mesh route)",
                      jobCopy.poleName.c_str());
        enqueueNotice(n);
        return;
    }

    if (jobCopy.state == ota::OtaJobState::SENDING_META) {
        ota::OtaMetaPlain meta;
        meta.targetPoleId = jobCopy.poleId;
        meta.sessionId    = jobCopy.sessionId;
        meta.totalBytes   = totalBytes;
        meta.totalChunks  = totalChunks;
        meta.chunkSize    = ota::kOtaChunkBytes;
        memcpy(meta.sha256, shaCopy, ota::kSha256Bytes);

        uint8_t sealed[96];
        uint8_t sealedLen = 0;
        if (ota::sealOtaMeta(codec_, meta, mesh::kGatewayNodeId, jobCopy.poleId,
                             sealed, sizeof(sealed), sealedLen)) {
            mesh::MeshPacket pkt;
            pkt.msgType     = mesh::MeshMsgType::OTA_META;
            pkt.originId    = mesh::kGatewayNodeId;
            pkt.finalDestId = jobCopy.poleId;
            pkt.prevHopId   = mesh::kGatewayNodeId;
            pkt.nextHopId   = route[0];
            pkt.packetId    = nextPacketId_++;
            pkt.hopCount    = 0;
            pkt.maxHops     = mesh::kMaxMeshHops;
            if (mesh::wrapRouteEnvelope(route, sealed, sealedLen,
                                         pkt.payload, sizeof(pkt.payload), pkt.payloadLen)) {
                transmitPacket(pkt);
            }
        }
        return;
    }

    if (jobCopy.state == ota::OtaJobState::TRANSFERRING_CHUNKS &&
        jobCopy.nextChunkToSend < totalChunks) {
        ota::OtaChunkWire chunk;
        chunk.sessionId  = jobCopy.sessionId;
        chunk.chunkIndex = jobCopy.nextChunkToSend;
        if (!otaMgr_.readStagedPoleChunk(chunk.chunkIndex,
                                         chunk.data,
                                         sizeof(chunk.data),
                                         chunk.dataLen)) {
            return;
        }
        uint8_t inner[96];
        uint8_t innerLen = 0;
        if (!ota::encodeOtaChunk(chunk, inner, sizeof(inner), innerLen)) {
            return;
        }
        mesh::MeshPacket pkt;
        pkt.msgType     = mesh::MeshMsgType::OTA_CHUNK;
        pkt.originId    = mesh::kGatewayNodeId;
        pkt.finalDestId = jobCopy.poleId;
        pkt.prevHopId   = mesh::kGatewayNodeId;
        pkt.nextHopId   = route[0];
        pkt.packetId    = nextPacketId_++;
        pkt.hopCount    = 0;
        pkt.maxHops     = mesh::kMaxMeshHops;
        if (mesh::wrapRouteEnvelope(route, inner, innerLen,
                                     pkt.payload, sizeof(pkt.payload), pkt.payloadLen)) {
            if (transmitPacket(pkt)) {
                xSemaphoreTake(cmdMutex_, portMAX_DELAY);
                ota::OtaPoleJob* active = otaCampaign_.currentActiveJob();
                if (active && active->poleId == jobCopy.poleId &&
                    active->nextChunkToSend == jobCopy.nextChunkToSend) {
                    ++active->nextChunkToSend;
                    active->lastActivityMs = now;
                }
                xSemaphoreGive(cmdMutex_);
            }
        }
    }
}

bool GatewayMesh::sendScheduleToPole(uint64_t poleId, const PoleSchedule& sched, std::string& outError) {
    syncSecurityKey();
    if (!codec_.isKeyConfigured()) {
        outError = "Mesh AES-128-GCM key not provisioned.";
        return false;
    }
    std::string valErr;
    if (!validatePoleSchedule(sched, valErr)) {
        outError = valErr;
        return false;
    }
    uint32_t schedSeq = 0;
    if (!registry_.setPoleSchedule(poleId, sched, schedSeq)) {
        outError = "Pole not found or not Active.";
        return false;
    }
    if (!radio_.isReady()) {
        outError = "Schedule saved at Gateway, but LoRa radio is offline/conflict.";
        return false;
    }
    std::vector<uint64_t> route;
    if (!registry_.computeRouteTo(poleId, route) || route.empty()) {
        outError = "Schedule saved at Gateway, but no active route to Pole.";
        return false;
    }

    security::ScheduleSetPlain sp{};
    sp.targetPoleId = poleId;
    sp.scheduleSeq  = schedSeq;
    sp.enabled      = sched.enabled ? 1 : 0;
    sp.onHour       = sched.onHour;
    sp.onMinute     = sched.onMinute;
    sp.offHour      = sched.offHour;
    sp.offMinute    = sched.offMinute;

    uint8_t sealed[64];
    uint8_t sealedLen = 0;
    if (!codec_.sealScheduleSet(sp, mesh::kGatewayNodeId, poleId, sealed, sizeof(sealed), sealedLen)) {
        outError = "Failed to encrypt schedule payload.";
        return false;
    }

    mesh::MeshPacket pkt;
    pkt.msgType     = mesh::MeshMsgType::SCHEDULE_SET;
    pkt.originId    = mesh::kGatewayNodeId;
    pkt.finalDestId = poleId;
    pkt.prevHopId   = mesh::kGatewayNodeId;
    pkt.nextHopId   = route[0];
    pkt.packetId    = nextPacketId_++;
    pkt.hopCount    = 0;
    pkt.maxHops     = mesh::kMaxMeshHops;
    if (!mesh::wrapRouteEnvelope(route, sealed, sealedLen, pkt.payload, sizeof(pkt.payload), pkt.payloadLen)) {
        outError = "Route envelope overflow.";
        return false;
    }
    if (!transmitPacket(pkt)) {
        outError = "LoRa TX failed sending schedule.";
        return false;
    }
    return true;
}

void GatewayMesh::dispatchNextQueuedCommand() {
    const uint32_t nowMs = millis();
    if (nowMs - lastCmdDispatchMs_ < kCmdTxSpacingMs) {
        return;
    }

    PoleCommandRecord cmdRec;
    bool hasCmd = false;
    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    hasCmd = cmdMgr_.popNextReadyToSend(cmdRec);
    xSemaphoreGive(cmdMutex_);
    if (!hasCmd) {
        return;
    }

    lastCmdDispatchMs_ = nowMs;

    if (!radio_.isReady()) {
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        cmdMgr_.markSendFailed(cmdRec.commandId, "LoRa radio not operational", nowMs);
        xSemaphoreGive(cmdMutex_);
        return;
    }

    std::vector<uint64_t> route;
    if (!registry_.computeRouteTo(cmdRec.targetPoleId, route) || route.empty()) {
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        cmdMgr_.markSendFailed(cmdRec.commandId, "No active multi-hop route to target Pole", nowMs);
        xSemaphoreGive(cmdMutex_);
        return;
    }

    security::RelayCommandPlain plain;
    plain.targetPoleId = cmdRec.targetPoleId;
    plain.commandId    = cmdRec.commandId;
    plain.seq          = cmdRec.seq;
    plain.action       = cmdRec.action;
    plain.scope        = static_cast<uint8_t>(cmdRec.scope);

    uint8_t sealed[64];
    uint8_t sealedLen = 0;
    if (!codec_.sealRelayCommand(plain,
                                 mesh::kGatewayNodeId,
                                 cmdRec.targetPoleId,
                                 sealed,
                                 sizeof(sealed),
                                 sealedLen)) {
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        cmdMgr_.markSendFailed(cmdRec.commandId, "AES-128-GCM sealing failed", nowMs);
        xSemaphoreGive(cmdMutex_);
        return;
    }

    mesh::MeshPacket pkt;
    pkt.msgType     = mesh::MeshMsgType::RELAY_CMD;
    pkt.originId    = mesh::kGatewayNodeId;
    pkt.finalDestId = cmdRec.targetPoleId;
    pkt.prevHopId   = mesh::kGatewayNodeId;
    pkt.nextHopId   = route[0];
    pkt.packetId    = nextPacketId_++;
    pkt.hopCount    = 0;
    pkt.maxHops     = mesh::kMaxMeshHops;

    if (!mesh::wrapRouteEnvelope(route, sealed, sealedLen, pkt.payload, sizeof(pkt.payload), pkt.payloadLen)) {
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        cmdMgr_.markSendFailed(cmdRec.commandId, "Route envelope overflow", nowMs);
        xSemaphoreGive(cmdMutex_);
        return;
    }

    if (transmitPacket(pkt)) {
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        cmdMgr_.markSent(cmdRec.commandId, nowMs);
        xSemaphoreGive(cmdMutex_);
    } else {
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        cmdMgr_.markSendFailed(cmdRec.commandId, "LoRa TX failed", nowMs);
        xSemaphoreGive(cmdMutex_);
    }
}

void GatewayMesh::handleIncomingPacket(const mesh::MeshPacket& pkt, int rxRssi, float rxSnr) {
    if (pkt.msgType == mesh::MeshMsgType::GATEWAY_BEACON ||
        pkt.msgType == mesh::MeshMsgType::POLE_BEACON) {
        return;
    }

    if (pkt.nextHopId != mesh::kGatewayNodeId && pkt.nextHopId != mesh::kBroadcastNodeId) {
        return;
    }

    if (dedup_.seenAndRecord(pkt.originId, pkt.packetId)) {
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::DISCOVERY_REPORT &&
        pkt.finalDestId == mesh::kGatewayNodeId) {
        mesh::DiscoveryReportPayload rpt;
        if (!mesh::decodeDiscoveryReport(pkt.payload, pkt.payloadLen, rpt)) {
            return;
        }
        if (rpt.hopCount == 1 && rpt.selectedParentId == mesh::kGatewayNodeId) {
            rpt.parentRssi = static_cast<int16_t>(rxRssi);
            rpt.parentSnrX4 = static_cast<int8_t>(rxSnr * 4.0f);
        }

        const DiscoveryOutcome outcome = registry_.onDiscoveryReport(rpt, millis());
        PoleRecord rec;
        if (registry_.findCopy(rpt.poleId, rec)) {
            if (outcome == DiscoveryOutcome::NEW_PENDING && !rec.pendingNotified) {
                registry_.markPendingNotified(rpt.poleId);
                MeshAdminNotice n;
                n.type      = MeshNoticeType::NEW_PENDING_POLE;
                n.poleId    = rpt.poleId;
                n.parentId  = rec.recommendedParentId;
                n.hopCount  = rec.hopCount;
                n.rssi      = rec.rssi;
                n.snrX4     = rec.snrX4;
                n.linkScore = rec.linkScore;
                enqueueNotice(n);
            } else if (outcome == DiscoveryOutcome::REDETECTED_DELETED && !rec.redetectNotified) {
                registry_.markRedetectNotified(rpt.poleId);
                MeshAdminNotice n;
                n.type      = MeshNoticeType::REDETECTED_DELETED_POLE;
                n.poleId    = rpt.poleId;
                n.parentId  = rec.recommendedParentId;
                n.hopCount  = rec.hopCount;
                n.rssi      = rec.rssi;
                n.snrX4     = rec.snrX4;
                n.linkScore = rec.linkScore;
                enqueueNotice(n);
            }
        }
        sendRouteAssign(rpt.poleId);
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::MESH_PONG &&
        pkt.finalDestId == mesh::kGatewayNodeId) {
        mesh::MeshPongPayload pong;
        if (!mesh::decodeMeshPong(pkt.payload, pkt.payloadLen, pong)) {
            return;
        }
        if (pkt.originId == pendingPingTarget_ && pong.nonce == pendingPingNonce_) {
            MeshAdminNotice n;
            n.type      = MeshNoticeType::MESH_PING_REPLY;
            n.poleId    = pkt.originId;
            n.parentId  = pong.parentId;
            n.hopCount  = pong.hopCount;
            n.rssi      = pong.rssi;
            n.snrX4     = pong.snrX4;
            n.linkScore = pong.linkScore;
            n.rttMs     = millis() - pendingPingTxMs_;
            enqueueNotice(n);
            pendingPingNonce_ = 0;
        }
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::RELAY_ACK &&
        pkt.finalDestId == mesh::kGatewayNodeId) {
        security::RelayAckPlain ack;
        if (!codec_.openRelayAck(pkt.payload,
                                 pkt.payloadLen,
                                 pkt.originId,
                                 pkt.finalDestId,
                                 ack)) {
            Serial.printf("[MeshSec] Rejected invalid/unauthenticated RELAY_ACK from %s\n",
                          mesh::formatNodeId(pkt.originId).c_str());
            return;
        }
        // Originator identity must match authenticated payload poleId
        if (ack.poleId != pkt.originId) {
            return;
        }

        PoleCommandRecord updated;
        bool matched = false;
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        matched = cmdMgr_.onAckReceived(ack, millis(), updated);
        xSemaphoreGive(cmdMutex_);

        if (matched) {
            if (updated.status == CommandStatus::CONFIRMED_ON ||
                updated.status == CommandStatus::CONFIRMED_OFF) {
                registry_.updateRelayFeedback(ack.poleId, ack.seq, ack.actualRelayState);
            }
            MeshAdminNotice n;
            n.type             = MeshNoticeType::CMD_ACK_RESULT;
            n.poleId           = ack.poleId;
            n.hopCount         = ack.hopCount;
            n.commandId        = updated.commandId;
            n.seq              = updated.seq;
            n.cmdStatus        = updated.status;
            n.actualRelayState = ack.actualRelayState;
            n.gpioReadback     = ack.gpioReadback;
            std::snprintf(n.detail, sizeof(n.detail), "%s", updated.detail.c_str());
            enqueueNotice(n);
        }
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::HEARTBEAT &&
        pkt.finalDestId == mesh::kGatewayNodeId) {
        mesh::HeartbeatPayload hb;
        if (!mesh::decodeHeartbeat(pkt.payload, pkt.payloadLen, hb) || hb.poleId != pkt.originId) {
            return;
        }
        uint32_t epochNow = 0;
        isGatewayTimeValid(epochNow);
        bool emitRecovery = false;
        HealthAlertEvent recEv;
        registry_.onHeartbeat(hb, millis(), epochNow, offlineMonitor_, emitRecovery, recEv);
        if (emitRecovery) {
            MeshAdminNotice n;
            n.type             = MeshNoticeType::POLE_RECOVERY_ALERT;
            n.poleId           = recEv.poleId;
            n.parentId         = recEv.parentId;
            n.hopCount         = recEv.hopCount;
            n.linkScore        = recEv.linkScore;
            n.lastCommEpochSec = recEv.lastCommEpochSec;
            n.offlineDurationSec = recEv.offlineDurationSec;
            enqueueNotice(n);
        }
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::CHILD_STATUS &&
        pkt.finalDestId == mesh::kGatewayNodeId) {
        mesh::ChildStatusPayload cs;
        if (!mesh::decodeChildStatus(pkt.payload, pkt.payloadLen, cs)) {
            return;
        }
        if (cs.eventCode == static_cast<uint8_t>(mesh::ChildEventCode::HEARTBEAT_LOST)) {
            // Grant brief route-recovery grace in case child is re-attaching to backup parent;
            // OfflineMonitor::evaluate() will confirm Offline if child truly stays silent.
            registry_.grantChildrenRecoveryGrace(offlineMonitor_, cs.parentPoleId, millis());
        } else if (cs.eventCode == static_cast<uint8_t>(mesh::ChildEventCode::RECOVERED)) {
            // Confirm via normal heartbeat / discovery; parent report noted
            PoleRecord childRec;
            if (registry_.findCopy(cs.childPoleId, childRec)) {
                Serial.printf("[Mesh] Parent %s reported child %s recovered.\n",
                              mesh::formatNodeId(cs.parentPoleId).c_str(),
                              mesh::formatNodeId(cs.childPoleId).c_str());
            }
        }
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::TIME_SYNC_REQ &&
        pkt.finalDestId == mesh::kGatewayNodeId) {
        mesh::TimeSyncReqPayload req;
        if (!mesh::decodeTimeSyncReq(pkt.payload, pkt.payloadLen, req) || req.poleId != pkt.originId) {
            return;
        }
        std::vector<uint64_t> route;
        if (!registry_.computeRouteTo(req.poleId, route) || route.empty()) {
            route.clear();
            route.push_back(req.poleId);
        }
        uint32_t epochNow = 0;
        const bool valid = isGatewayTimeValid(epochNow);
        mesh::TimeSyncRespPayload resp;
        resp.reqNonce     = req.reqNonce;
        resp.unixEpochSec = epochNow;
        resp.tzOffsetSec  = configStore_.get().tzOffsetSec;
        resp.timeValid    = valid ? 1 : 0;

        uint8_t inner[16];
        uint8_t innerLen = 0;
        if (mesh::encodeTimeSyncResp(resp, inner, sizeof(inner), innerLen)) {
            mesh::MeshPacket rp;
            rp.msgType     = mesh::MeshMsgType::TIME_SYNC_RESP;
            rp.originId    = mesh::kGatewayNodeId;
            rp.finalDestId = req.poleId;
            rp.prevHopId   = mesh::kGatewayNodeId;
            rp.nextHopId   = route[0];
            rp.packetId    = nextPacketId_++;
            rp.hopCount    = 0;
            rp.maxHops     = mesh::kMaxMeshHops;
            if (mesh::wrapRouteEnvelope(route, inner, innerLen, rp.payload, sizeof(rp.payload), rp.payloadLen)) {
                transmitPacket(rp);
            }
        }
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::SCHEDULE_ACK &&
        pkt.finalDestId == mesh::kGatewayNodeId) {
        security::ScheduleAckPlain ack;
        if (!codec_.openScheduleAck(pkt.payload, pkt.payloadLen, pkt.originId, pkt.finalDestId, ack) ||
            ack.poleId != pkt.originId) {
            return;
        }
        MeshAdminNotice n;
        n.type           = MeshNoticeType::SCHEDULE_ACK_RESULT;
        n.poleId         = ack.poleId;
        n.seq            = ack.scheduleSeq;
        n.schedAckStatus = ack.status;
        n.schedEnabled   = ack.enabled != 0;
        n.schedOnHour    = ack.onHour;
        n.schedOnMinute  = ack.onMinute;
        n.schedOffHour   = ack.offHour;
        n.schedOffMinute = ack.offMinute;
        enqueueNotice(n);
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::OTA_STATUS &&
        pkt.finalDestId == mesh::kGatewayNodeId) {
        ota::OtaStatusPlain st;
        if (!ota::openOtaStatus(codec_, pkt.payload, pkt.payloadLen,
                                pkt.originId, pkt.finalDestId, st) ||
            st.poleId != pkt.originId) {
            return;
        }
        std::string eventMsg;
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        const bool handled = otaCampaign_.handlePoleStatus(st, millis(), eventMsg);
        xSemaphoreGive(cmdMutex_);
        if (handled && !eventMsg.empty()) {
            MeshAdminNotice n;
            n.type   = MeshNoticeType::POLE_OTA_EVENT;
            n.poleId = st.poleId;
            std::snprintf(n.detail, sizeof(n.detail), "%s", eventMsg.c_str());
            enqueueNotice(n);
        }
    }
}

void GatewayMesh::poll() {
    syncSecurityKey();

    const uint32_t now = millis();
    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    const auto timedOut = cmdMgr_.checkTimeouts(now);
    xSemaphoreGive(cmdMutex_);

    for (const auto& t : timedOut) {
        MeshAdminNotice n;
        n.type      = MeshNoticeType::CMD_TIMEOUT_RESULT;
        n.poleId    = t.targetPoleId;
        n.commandId = t.commandId;
        n.seq       = t.seq;
        n.cmdStatus = t.status;
        std::snprintf(n.detail, sizeof(n.detail), "%s", t.detail.c_str());
        enqueueNotice(n);
    }

    if (now - lastOfflineEvalMs_ >= kOfflineEvalIntervalMs) {
        lastOfflineEvalMs_ = now;
        uint32_t epochNow = 0;
        isGatewayTimeValid(epochNow);
        const auto offAlerts = registry_.evaluateOffline(offlineMonitor_, now, epochNow);
        for (const auto& a : offAlerts) {
            MeshAdminNotice n;
            n.type                  = MeshNoticeType::POLE_OFFLINE_ALERT;
            n.poleId                = a.poleId;
            n.parentId              = a.parentId;
            n.lastCommEpochSec      = a.lastCommEpochSec;
            n.offlineDurationSec    = a.offlineDurationSec;
            n.hasLastKnownVoltage   = a.hasLastKnownVoltage;
            n.lastKnownVoltageDeciV = a.lastKnownVoltageDeciV;
            enqueueNotice(n);
        }
    }

    if (!radio_.isReady()) {
        return;
    }

    if (lastBeaconMs_ == 0 || (now - lastBeaconMs_ >= kGatewayBeaconIntervalMs)) {
        lastBeaconMs_ = now;
        sendGatewayBeacon();
    }

    dispatchNextQueuedCommand();
    drivePoleOtaCampaign();

    LoraRxFrame frame;
    while (radio_.receiveFrame(frame)) {
        mesh::MeshPacket pkt;
        if (mesh::decodePacket(frame.data, frame.len, pkt)) {
            ++rxCount_;
            handleIncomingPacket(pkt, frame.rssi, frame.snr);
        }
    }
}

} // namespace mscb
