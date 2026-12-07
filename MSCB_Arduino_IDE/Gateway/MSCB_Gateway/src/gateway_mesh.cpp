#include "gateway_mesh.h"

#include <cstdio>
#include <cstring>
#include <time.h>
#include "app_config.h"

namespace mscb {

namespace {
constexpr uint32_t kGatewayBeaconIntervalMs = 4000;
constexpr uint32_t kCmdTxSpacingMs          = 120;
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
    if (cfg.meshAesKeyHex != activeKeyHex_ || cfg.meshKeyRevision != activeKeyRevision_) {
        activeKeyHex_      = cfg.meshAesKeyHex;
        activeKeyRevision_ = cfg.meshKeyRevision;
        if (!cfg.hasMeshKey()) {
            codec_.clearKey();
            const char* reason = cfg.hasCorruptMeshKey ? "CORRUPT_KEY_IN_NVS" : "KEY_MISSING";
            Serial.printf("[MeshSec] KEY_MISSING KEY_FINGERPRINT=NONE NONCE_MANAGER_FAILED NONCE_FAILURE_REASON=%s\n",
                          reason);
        } else {
            const std::string fp = security::computeKeyFingerprintFromHex(activeKeyHex_);
            if (codec_.activateExistingKeyHex(activeKeyHex_, mesh::kGatewayNodeId)) {
                Serial.printf("[MeshSec] KEY_PRESENT KEY_FINGERPRINT=%s NONCE_MANAGER_READY NONCE_FAILURE_REASON=NONE\n",
                              fp.c_str());
            } else {
                codec_.clearKey();
                Serial.printf("[MeshSec] KEY_PRESENT KEY_FINGERPRINT=%s NONCE_MANAGER_FAILED NONCE_FAILURE_REASON=%s\n",
                              fp.c_str(),
                              security::NonceManager::statusToString(codec_.nonceStatus()));
            }
        }
    }
}

void GatewayMesh::setCommandIdStore(ICommandIdStore* store) {
    if (cmdMutex_) {
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        cmdMgr_.setCommandIdStore(store);
        xSemaphoreGive(cmdMutex_);
    } else {
        cmdMgr_.setCommandIdStore(store);
    }
}

void GatewayMesh::begin() {
    noticeQueue_ = xQueueCreate(16, sizeof(MeshAdminNotice));
    beaconScheduler_.reset();
    dedup_.clear();

    syncSecurityKey();

    // Seed outer packetId & OTA session counter monotonically across Gateway reboots
    const uint32_t bootEpoch = configStore_.get().meshBootEpoch;
    nextPacketId_ = mesh::seedPacketIdForBootEpoch(bootEpoch);
    const uint32_t epochSeed = ((bootEpoch & 0xFFFFUL) << 12) + 100UL;
    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    otaCampaign_.seedSessionBase(epochSeed);
    xSemaphoreGive(cmdMutex_);

    // Seed CommandManager with persisted per-Pole SEQ so SEQ strictly increases across reboots
    // and re-queue unresolved ROUTE_ASSIGN / undelivered Pending/Redetected Telegram notices.
    const auto all = registry_.snapshotAll();
    uint32_t maxRouteEpoch = 0;
    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    for (const auto& p : all) {
        if (p.lastCmdSeq > 0) {
            cmdMgr_.seedMinSeqForPole(p.poleId, p.lastCmdSeq);
        }
        if (p.routeEpoch > maxRouteEpoch) {
            maxRouteEpoch = p.routeEpoch;
        }
        if (p.pendingRouteAssignUnresolved && p.state != PoleRegState::PENDING) {
            pendingRouteAssigns_.enqueue(p.poleId, millis(), p.routeEpoch);
        }
    }
    nextRouteEpoch_ = (epochSeed > maxRouteEpoch + 1UL) ? epochSeed : (maxRouteEpoch + 1UL);
    xSemaphoreGive(cmdMutex_);

    for (const auto& p : all) {
        if (p.state == PoleRegState::PENDING && !p.pendingNoticeDelivered) {
            MeshAdminNotice n;
            n.type      = MeshNoticeType::NEW_PENDING_POLE;
            n.poleId    = p.poleId;
            n.parentId  = p.recommendedParentId;
            n.hopCount  = p.hopCount;
            n.rssi      = p.rssi;
            n.snrX4     = p.snrX4;
            n.linkScore = p.linkScore;
            const bool queued = enqueueNotice(n);
            registry_.markPendingNoticeQueued(p.poleId, queued, queued ? "" : "BOOT_NOTICE_QUEUE_FULL");
        } else if (p.state == PoleRegState::DELETED && p.redetectedAfterDelete && !p.redetectNoticeDelivered) {
            MeshAdminNotice n;
            n.type      = MeshNoticeType::REDETECTED_DELETED_POLE;
            n.poleId    = p.poleId;
            n.parentId  = p.recommendedParentId;
            n.hopCount  = p.hopCount;
            n.rssi      = p.rssi;
            n.snrX4     = p.snrX4;
            n.linkScore = p.linkScore;
            const bool queued = enqueueNotice(n);
            registry_.markRedetectNoticeQueued(p.poleId, queued, queued ? "" : "BOOT_NOTICE_QUEUE_FULL");
        }
    }
}

bool GatewayMesh::isSecurityReady() const {
    return codec_.isKeyConfigured();
}

std::string GatewayMesh::keyFingerprint() const {
    if (codec_.hasRawKey()) {
        return codec_.keyFingerprint();
    }
    return validateMeshKeyHex(activeKeyHex_).ok
        ? security::computeKeyFingerprintFromHex(activeKeyHex_)
        : "NONE";
}

GatewayPoleCmdDiag& GatewayMesh::findOrAddPoleDiagLocked(uint64_t poleId) {
    for (auto& d : poleCmdDiags_) {
        if (d.poleId == poleId) {
            return d;
        }
    }
    GatewayPoleCmdDiag entry;
    entry.poleId = poleId;
    poleCmdDiags_.push_back(entry);
    return poleCmdDiags_.back();
}

std::vector<GatewayPoleCmdDiag> GatewayMesh::snapshotPoleCmdDiags() const {
    if (!cmdMutex_) {
        return {};
    }
    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    auto copy = poleCmdDiags_;
    xSemaphoreGive(cmdMutex_);
    return copy;
}

bool GatewayMesh::enqueueNotice(const MeshAdminNotice& notice) {
    if (!noticeQueue_) {
        ++noticeQueueFailCount_;
        return false;
    }
    if (xQueueSend(noticeQueue_, &notice, 0) == pdTRUE) {
        ++noticeQueueOkCount_;
        return true;
    }
    ++noticeQueueFailCount_;
    return false;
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
        txPacer_.onRadioTxComplete(wireLen, millis());
        return true;
    }
    return false;
}

void GatewayMesh::sendGatewayBeacon() {
    const uint32_t seq = beaconScheduler_.beginAttempt();

    mesh::MeshPacket pkt;
    pkt.msgType     = mesh::MeshMsgType::GATEWAY_BEACON;
    pkt.originId    = mesh::kGatewayNodeId;
    pkt.finalDestId = mesh::kBroadcastNodeId;
    pkt.prevHopId   = mesh::kGatewayNodeId;
    pkt.nextHopId   = mesh::kBroadcastNodeId;
    pkt.packetId    = nextPacketId_++;
    pkt.hopCount    = 0;
    pkt.maxHops     = 1;

    mesh::GatewayBeaconPayload bp{seq};
    if (!mesh::encodeGatewayBeacon(bp, pkt.payload, sizeof(pkt.payload), pkt.payloadLen)) {
        const uint32_t failMs = millis();
        beaconScheduler_.recordEncodeResult(false, failMs);
        if (lastBeaconFailLogMs_ == 0 || (failMs - lastBeaconFailLogMs_ >= 5000UL)) {
            lastBeaconFailLogMs_ = failMs;
            Serial.printf("[Mesh] ERROR: GATEWAY_BEACON payload encode failed (seq=%lu).\n",
                          static_cast<unsigned long>(seq));
        }
        return;
    }

    uint8_t wire[mesh::kMaxPacketBytes];
    size_t wireLen = 0;
    if (!mesh::encodePacket(pkt, wire, sizeof(wire), wireLen)) {
        const uint32_t failMs = millis();
        beaconScheduler_.recordEncodeResult(false, failMs);
        if (lastBeaconFailLogMs_ == 0 || (failMs - lastBeaconFailLogMs_ >= 5000UL)) {
            lastBeaconFailLogMs_ = failMs;
            Serial.printf("[Mesh] ERROR: GATEWAY_BEACON packet encode failed (seq=%lu).\n",
                          static_cast<unsigned long>(seq));
        }
        return;
    }

    beaconScheduler_.recordEncodeResult(true, millis());

    const bool sent = radio_.sendFrame(wire, wireLen);
    const uint32_t txDoneMs = millis();
    if (sent) {
        ++txCount_;
        txPacer_.onRadioTxComplete(wireLen, txDoneMs);
        beaconScheduler_.recordTxResult(true, txDoneMs, "OK");
        if (beaconScheduler_.txOkCount() == 1) {
            Serial.printf("[Mesh] First GATEWAY_BEACON local TX succeeded (seq=%lu, bytes=%lu, origin=GATEWAY, dest=BROADCAST).\n",
                          static_cast<unsigned long>(seq),
                          static_cast<unsigned long>(wireLen));
        }
    } else {
        beaconScheduler_.recordTxResult(false, txDoneMs, radio_.lastTxDetail());
        if (lastBeaconFailLogMs_ == 0 || (txDoneMs - lastBeaconFailLogMs_ >= 5000UL)) {
            lastBeaconFailLogMs_ = txDoneMs;
            Serial.printf("[Mesh] ERROR: GATEWAY_BEACON LoRa TX failed (seq=%lu, detail=%s, tx_fail=%lu).\n",
                          static_cast<unsigned long>(seq),
                          radio_.lastTxDetail(),
                          static_cast<unsigned long>(beaconScheduler_.txFailCount()));
        }
    }
}

bool GatewayMesh::buildRouteAssignPacket(uint64_t poleId, uint32_t routeEpoch, mesh::MeshPacket& outPkt) {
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
    assign.epoch            = (routeEpoch != 0) ? routeEpoch : 1UL;

    uint8_t inner[32];
    uint8_t innerLen = 0;
    if (!mesh::encodeRouteAssign(assign, inner, sizeof(inner), innerLen)) {
        return false;
    }

    outPkt = mesh::MeshPacket{};
    outPkt.msgType     = mesh::MeshMsgType::ROUTE_ASSIGN;
    outPkt.originId    = mesh::kGatewayNodeId;
    outPkt.finalDestId = poleId;
    outPkt.prevHopId   = mesh::kGatewayNodeId;
    outPkt.nextHopId   = route[0];
    outPkt.packetId    = nextPacketId_++;
    outPkt.hopCount    = 0;
    outPkt.maxHops     = mesh::kMaxMeshHops;

    return mesh::wrapRouteEnvelope(route, inner, innerLen, outPkt.payload, sizeof(outPkt.payload), outPkt.payloadLen);
}

void GatewayMesh::emitRouteAssignNotice(const PoleRecord& rec,
                                        RouteAssignStatus status,
                                        uint8_t appliedRegState,
                                        uint64_t parentId,
                                        uint8_t hopCount,
                                        uint32_t routeEpoch,
                                        const char* detail) {
    MeshAdminNotice n;
    n.type              = MeshNoticeType::ROUTE_ASSIGN_RESULT;
    n.poleId            = rec.poleId;
    n.parentId          = parentId;
    n.hopCount          = hopCount;
    n.seq               = routeEpoch;
    n.routeAssignStatus = status;
    n.appliedRegState   = appliedRegState;
    std::snprintf(n.detail, sizeof(n.detail), "%s", (detail && detail[0] != '\0') ? detail : "NONE");
    enqueueNotice(n);
}

bool GatewayMesh::sendRouteAssign(uint64_t poleId, std::string* outDetail) {
    const uint32_t now = millis();
    uint32_t routeEpoch = 1;
    if (cmdMutex_) {
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        routeEpoch = nextRouteEpoch_++;
        if (routeEpoch == 0) routeEpoch = nextRouteEpoch_++;
        xSemaphoreGive(cmdMutex_);
    }

    PoleRecord rec;
    const bool hasRec = registry_.findCopy(poleId, rec);
    const bool trackAdminTransition = hasRec && rec.pendingRouteAssignUnresolved;

    mesh::MeshPacket pkt;
    if (!buildRouteAssignPacket(poleId, routeEpoch, pkt)) {
        registry_.updateRouteAssignLifecycle(
            poleId, RouteAssignStatus::BUILD_FAILED, routeEpoch, now, 0, "BUILD_PACKET_FAILED", false, trackAdminTransition);
        if (outDetail) *outDetail = "ROUTE_ASSIGN packet build failed (route/payload invalid)";
        return false;
    }

    if (!radio_.isReady() || !txPacer_.canTransmitRadio(now)) {
        bool queued = false;
        if (cmdMutex_) {
            xSemaphoreTake(cmdMutex_, portMAX_DELAY);
            queued = pendingRouteAssigns_.enqueue(poleId, now, routeEpoch);
            xSemaphoreGive(cmdMutex_);
        }
        registry_.updateRouteAssignLifecycle(
            poleId,
            queued ? RouteAssignStatus::QUEUED : RouteAssignStatus::QUEUE_FULL_REJECTED,
            routeEpoch,
            now,
            0,
            queued ? "NONE" : "PENDING_ROUTE_QUEUE_FULL",
            trackAdminTransition || queued,
            trackAdminTransition && !queued);
        if (outDetail) {
            *outDetail = queued
                ? "Queued for LoRa TX; awaiting destination ROUTE_ASSIGN_ACK"
                : "PendingRouteAssignQueue FULL; ROUTE_ASSIGN rejected";
        }
        return false;
    }

    const bool txOk = transmitPacket(pkt);
    if (cmdMutex_) {
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        if (txOk) {
            pendingRouteAssigns_.remove(poleId);
            if (trackAdminTransition) {
                pendingRouteAssigns_.trackAwaitingAck(poleId, routeEpoch, now);
            }
            registry_.updateRouteAssignLifecycle(
                poleId, RouteAssignStatus::LOCAL_TX_OK, routeEpoch, now, 1, "NONE", trackAdminTransition, false);
        } else {
            const bool queued = pendingRouteAssigns_.enqueue(poleId, now, routeEpoch);
            registry_.updateRouteAssignLifecycle(
                poleId,
                queued ? RouteAssignStatus::LOCAL_TX_FAIL : RouteAssignStatus::QUEUE_FULL_REJECTED,
                routeEpoch,
                now,
                1,
                queued ? "LORA_TX_FAILED" : "PENDING_ROUTE_QUEUE_FULL",
                trackAdminTransition || queued,
                trackAdminTransition && !queued);
            if (outDetail) {
                *outDetail = queued
                    ? "Local LoRa TX failed; re-queued for retry"
                    : "Local LoRa TX failed and PendingRouteAssignQueue FULL";
            }
        }
        xSemaphoreGive(cmdMutex_);
    }
    if (txOk && outDetail) {
        *outDetail = "Local TX OK; awaiting destination Pole ROUTE_ASSIGN_ACK";
    }
    return txOk;
}

void GatewayMesh::dispatchPendingRouteAssigns() {
    if (!radio_.isReady() || !cmdMutex_) {
        return;
    }
    const uint32_t now = millis();
    if (!txPacer_.canTransmitRadio(now)) {
        return;
    }
    DeferredRouteAssignEntry entry{};
    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    const bool hasReady = pendingRouteAssigns_.popNextReady(now, entry);
    uint32_t routeEpoch = entry.routeEpoch;
    if (hasReady && routeEpoch == 0) {
        routeEpoch = nextRouteEpoch_++;
        if (routeEpoch == 0) routeEpoch = nextRouteEpoch_++;
        entry.routeEpoch = routeEpoch;
    }
    xSemaphoreGive(cmdMutex_);
    if (!hasReady) {
        return;
    }

    PoleRecord rec;
    const bool hasRec = registry_.findCopy(entry.poleId, rec);
    const bool trackAdminTransition = hasRec && rec.pendingRouteAssignUnresolved;

    mesh::MeshPacket pkt;
    if (!buildRouteAssignPacket(entry.poleId, routeEpoch, pkt)) {
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        pendingRouteAssigns_.reportBuildFailure(entry, now, true);
        const bool exhausted = (entry.attempts + 1 >= PendingRouteAssignQueue::kMaxAttempts);
        xSemaphoreGive(cmdMutex_);
        registry_.updateRouteAssignLifecycle(
            entry.poleId,
            RouteAssignStatus::BUILD_FAILED,
            routeEpoch,
            now,
            static_cast<uint8_t>(entry.attempts + 1),
            "BUILD_PACKET_FAILED",
            !exhausted && trackAdminTransition,
            exhausted && trackAdminTransition);
        if (exhausted && hasRec && trackAdminTransition) {
            emitRouteAssignNotice(rec,
                                  RouteAssignStatus::BUILD_FAILED,
                                  static_cast<uint8_t>(rec.state),
                                  rec.parentId,
                                  rec.hopCount,
                                  routeEpoch,
                                  "ROUTE_ASSIGN build failed after max retries");
        }
        return;
    }

    const bool ok = transmitPacket(pkt);
    const uint32_t txMs = millis();
    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    pendingRouteAssigns_.reportOutcome(entry, ok, txMs);
    if (ok && trackAdminTransition) {
        pendingRouteAssigns_.trackAwaitingAck(entry.poleId, routeEpoch, txMs, entry.ackTimeouts);
    }
    xSemaphoreGive(cmdMutex_);

    const bool exhausted = (!ok) && (entry.attempts + 1 >= PendingRouteAssignQueue::kMaxAttempts);
    registry_.updateRouteAssignLifecycle(
        entry.poleId,
        ok ? RouteAssignStatus::LOCAL_TX_OK : RouteAssignStatus::LOCAL_TX_FAIL,
        routeEpoch,
        txMs,
        static_cast<uint8_t>(entry.attempts + 1),
        ok ? "NONE" : "LORA_TX_FAILED",
        ok ? trackAdminTransition : (!exhausted && trackAdminTransition),
        exhausted && trackAdminTransition);
    if (exhausted && hasRec && trackAdminTransition) {
        emitRouteAssignNotice(rec,
                              RouteAssignStatus::LOCAL_TX_FAIL,
                              static_cast<uint8_t>(rec.state),
                              rec.parentId,
                              rec.hopCount,
                              routeEpoch,
                              "ROUTE_ASSIGN local LoRa TX exhausted retries");
    }
}

void GatewayMesh::pollRouteAssignAckTimeouts(uint32_t nowMs) {
    if (!cmdMutex_) {
        return;
    }
    std::vector<DeferredRouteAssignEntry> requeued;
    std::vector<DeferredRouteAssignEntry> timedOut;
    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    pendingRouteAssigns_.pollAckTimeouts(nowMs, requeued, timedOut);
    xSemaphoreGive(cmdMutex_);

    for (const auto& r : requeued) {
        registry_.updateRouteAssignLifecycle(
            r.poleId,
            RouteAssignStatus::QUEUED,
            r.routeEpoch,
            nowMs,
            0,
            "ROUTE_ASSIGN_ACK_RETRY",
            true,
            false);
    }
    for (const auto& t : timedOut) {
        PoleRecord rec;
        const bool hasRec = registry_.findCopy(t.poleId, rec);
        registry_.updateRouteAssignLifecycle(
            t.poleId,
            RouteAssignStatus::TIMED_OUT,
            t.routeEpoch,
            nowMs,
            static_cast<uint8_t>(t.ackTimeouts + 1),
            "DESTINATION_ROUTE_ASSIGN_ACK_TIMEOUT",
            true,
            true);
        if (hasRec) {
            emitRouteAssignNotice(rec,
                                  RouteAssignStatus::TIMED_OUT,
                                  static_cast<uint8_t>(rec.state),
                                  rec.parentId,
                                  rec.hopCount,
                                  t.routeEpoch,
                                  "Destination Pole did not confirm ROUTE_ASSIGN_ACK before timeout");
        }
    }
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
        outError = (outResult.rejectedQueueFullCount > 0)
            ? "Active command queue is full (64/64 pending); existing pending commands preserved."
            : "No valid target Poles queued.";
        return false;
    }
    return true;
}

std::vector<PoleCommandRecord> GatewayMesh::snapshotRecentCommands(size_t maxItems) const {
    if (!cmdMutex_) {
        return {};
    }
    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    auto copy = cmdMgr_.snapshotRecent(maxItems);
    xSemaphoreGive(cmdMutex_);
    return copy;
}

std::vector<PoleCommandRecord> GatewayMesh::snapshotLatestCommandsPerPole() const {
    if (!cmdMutex_) {
        return {};
    }
    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    auto copy = cmdMgr_.snapshotLatestPerPole();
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

    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    const auto timeoutErrors = otaCampaign_.checkTimeouts(now);
    ota::OtaPoleJob* job = otaCampaign_.currentActiveJob();
    ota::OtaPoleJob jobCopy{};
    bool hasJob = (job != nullptr);
    uint16_t chunkIdxToSend = 0;
    bool hasChunkToSend = false;
    if (hasJob) {
        jobCopy = *job;
        hasChunkToSend = otaCampaign_.peekNextChunkToSend(chunkIdxToSend);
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

    if (!hasJob || !radio_.isReady() || !codec_.isKeyConfigured()) {
        return;
    }

    if (!txPacer_.canTransmitOta(now)) {
        return;
    }

    if (jobCopy.state == ota::OtaJobState::AWAITING_FINAL_VERIFY) {
        return; // Waiting for target Pole to reboot and report INSTALLED_VERIFIED
    }

    std::vector<uint64_t> route;
    if (!registry_.computeRouteTo(jobCopy.poleId, route) || route.empty()) {
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        otaCampaign_.noteRouteUnavailable(now);
        xSemaphoreGive(cmdMutex_);
        return;
    }

    const uint8_t routeHops = static_cast<uint8_t>(route.size());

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
                const size_t wireLen = mesh::kPacketHeaderBytes + pkt.payloadLen + mesh::kPacketCrcBytes;
                if (transmitPacket(pkt)) {
                    txPacer_.onOtaTxComplete(wireLen, routeHops, true, millis());
                }
            }
        }
        return;
    }

    if (jobCopy.state == ota::OtaJobState::TRANSFERRING_CHUNKS && hasChunkToSend) {
        ota::OtaChunkWire chunk;
        chunk.sessionId  = jobCopy.sessionId;
        chunk.chunkIndex = chunkIdxToSend;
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
            const size_t wireLen = mesh::kPacketHeaderBytes + pkt.payloadLen + mesh::kPacketCrcBytes;
            if (transmitPacket(pkt)) {
                txPacer_.onOtaTxComplete(wireLen, routeHops, false, millis());
                xSemaphoreTake(cmdMutex_, portMAX_DELAY);
                ota::OtaPoleJob* active = otaCampaign_.currentActiveJob();
                if (active && active->poleId == jobCopy.poleId &&
                    active->sessionId == jobCopy.sessionId) {
                    otaCampaign_.markChunkTransmitted(chunkIdxToSend, now);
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
    hasCmd = cmdMgr_.popNextReadyToSend(cmdRec, nowMs);
    xSemaphoreGive(cmdMutex_);
    if (!hasCmd) {
        return;
    }

    lastCmdDispatchMs_ = nowMs;

    // Persist monotonic dispatched SEQ before radio TX so Gateway reboot never reuses SEQ
    registry_.recordDispatchedCmdSeq(cmdRec.targetPoleId, cmdRec.seq);

    auto notifyIfTerminalFailure = [&](uint32_t commandId) {
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        const PoleCommandRecord* rec = cmdMgr_.findByCommandId(commandId);
        PoleCommandRecord snap{};
        bool terminal = (rec != nullptr && rec->status == CommandStatus::FAILED);
        if (terminal) snap = *rec;
        xSemaphoreGive(cmdMutex_);
        if (terminal) {
            MeshAdminNotice n;
            n.type             = MeshNoticeType::CMD_ACK_RESULT;
            n.poleId           = snap.targetPoleId;
            n.commandId        = snap.commandId;
            n.seq              = snap.seq;
            n.cmdStatus        = snap.status;
            n.actualRelayState = static_cast<uint8_t>(security::RelayOutputState::UNKNOWN);
            n.gpioReadback     = 0xFF;
            std::snprintf(n.detail, sizeof(n.detail), "%s", snap.detail.c_str());
            enqueueNotice(n);
        }
    };

    const uint8_t attemptNum = static_cast<uint8_t>(cmdRec.attemptCount + 1);
    const uint8_t maxAttempts = cmdRec.maxAttempts;

    auto recordAttemptDiag = [&](uint8_t hopsUsed,
                                 uint32_t pktId,
                                 const char* txResult,
                                 uint32_t timeoutMs,
                                 const char* retrySched,
                                 bool countTxSuccess) {
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        GatewayPoleCmdDiag& d = findOrAddPoleDiagLocked(cmdRec.targetPoleId);
        if (countTxSuccess) {
            ++d.cmdTxCount;
            if (cmdRec.attemptCount > 0) {
                ++d.cmdRetryCount;
            }
        }
        d.lastCommandId   = cmdRec.commandId;
        d.lastSeq         = cmdRec.seq;
        d.lastAttempt     = attemptNum;
        d.lastMaxAttempts = maxAttempts;
        d.lastHopCount    = hopsUsed;
        d.lastPacketId    = pktId;
        d.lastTimeoutMs   = timeoutMs;
        std::snprintf(d.lastTxResult, sizeof(d.lastTxResult), "%s", txResult);
        std::snprintf(d.lastRetrySched, sizeof(d.lastRetrySched), "%s", retrySched);
        xSemaphoreGive(cmdMutex_);
    };

    if (!radio_.isReady()) {
        bool retryScheduled = false;
        uint32_t backoffMs = 0;
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        cmdMgr_.markRetryOrFail(cmdRec.commandId, "LoRa radio not operational", nowMs, cmdRec.hopCount);
        const PoleCommandRecord* after = cmdMgr_.findByCommandId(cmdRec.commandId);
        if (after && after->status == CommandStatus::RETRY_PENDING) {
            retryScheduled = true;
            backoffMs = (after->nextRetryAtMs >= nowMs) ? (after->nextRetryAtMs - nowMs) : 0;
        }
        xSemaphoreGive(cmdMutex_);
        char schedBuf[28];
        std::snprintf(schedBuf, sizeof(schedBuf),
                      retryScheduled ? "RETRY_IN_%luMS" : "EXHAUSTED_FAIL",
                      static_cast<unsigned long>(backoffMs));
        recordAttemptDiag(cmdRec.hopCount, 0, "SKIP_RADIO_OFF", 0, schedBuf, false);
        Serial.printf("[Mesh] RELAY_CMD attempt: cmd=#%lu seq=%lu pole=%s attempt=%u/%u hops=%u pkt_id=0 tx=SKIP_RADIO_OFF timeout_ms=0 retry_sched=%s\n",
                      static_cast<unsigned long>(cmdRec.commandId),
                      static_cast<unsigned long>(cmdRec.seq),
                      mesh::formatNodeId(cmdRec.targetPoleId).c_str(),
                      static_cast<unsigned>(attemptNum),
                      static_cast<unsigned>(maxAttempts),
                      static_cast<unsigned>(cmdRec.hopCount),
                      schedBuf);
        notifyIfTerminalFailure(cmdRec.commandId);
        return;
    }

    std::vector<uint64_t> route;
    if (!registry_.computeRouteTo(cmdRec.targetPoleId, route) || route.empty()) {
        bool retryScheduled = false;
        uint32_t backoffMs = 0;
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        if (cmdRec.attemptCount == 0) {
            cmdMgr_.markSendFailed(cmdRec.commandId, "No active multi-hop route to target Pole", nowMs);
        } else {
            cmdMgr_.markRetryOrFail(cmdRec.commandId, "No active multi-hop route to target Pole", nowMs, cmdRec.hopCount);
        }
        const PoleCommandRecord* after = cmdMgr_.findByCommandId(cmdRec.commandId);
        if (after && after->status == CommandStatus::RETRY_PENDING) {
            retryScheduled = true;
            backoffMs = (after->nextRetryAtMs >= nowMs) ? (after->nextRetryAtMs - nowMs) : 0;
        }
        xSemaphoreGive(cmdMutex_);
        char schedBuf[28];
        if (cmdRec.attemptCount == 0) {
            std::snprintf(schedBuf, sizeof(schedBuf), "ABORT_NO_ROUTE");
        } else {
            std::snprintf(schedBuf, sizeof(schedBuf),
                          retryScheduled ? "RETRY_IN_%luMS" : "EXHAUSTED_FAIL",
                          static_cast<unsigned long>(backoffMs));
        }
        recordAttemptDiag(cmdRec.hopCount, 0, "SKIP_NO_ROUTE", 0, schedBuf, false);
        Serial.printf("[Mesh] RELAY_CMD attempt: cmd=#%lu seq=%lu pole=%s attempt=%u/%u hops=%u pkt_id=0 tx=SKIP_NO_ROUTE timeout_ms=0 retry_sched=%s\n",
                      static_cast<unsigned long>(cmdRec.commandId),
                      static_cast<unsigned long>(cmdRec.seq),
                      mesh::formatNodeId(cmdRec.targetPoleId).c_str(),
                      static_cast<unsigned>(attemptNum),
                      static_cast<unsigned>(maxAttempts),
                      static_cast<unsigned>(cmdRec.hopCount),
                      schedBuf);
        notifyIfTerminalFailure(cmdRec.commandId);
        return;
    }

    const uint8_t hops = static_cast<uint8_t>(route.size());
    const uint32_t attemptTimeoutMs = CommandManager::calculateAttemptTimeoutMs(hops);

    security::RelayCommandPlain plain;
    plain.targetPoleId = cmdRec.targetPoleId;
    plain.commandId    = cmdRec.commandId;
    plain.seq          = cmdRec.seq;
    plain.action       = cmdRec.action;
    plain.scope        = static_cast<uint8_t>(cmdRec.scope);

    // Every transmission/retry allocates a fresh NonceManager IV and fresh outer packetId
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
        recordAttemptDiag(hops, 0, "SKIP_SEAL_FAIL", attemptTimeoutMs, "ABORT_SECURITY", false);
        Serial.printf("[Mesh] RELAY_CMD attempt: cmd=#%lu seq=%lu pole=%s attempt=%u/%u hops=%u pkt_id=0 tx=SKIP_SEAL_FAIL timeout_ms=%lu retry_sched=ABORT_SECURITY nonce=%s\n",
                      static_cast<unsigned long>(cmdRec.commandId),
                      static_cast<unsigned long>(cmdRec.seq),
                      mesh::formatNodeId(cmdRec.targetPoleId).c_str(),
                      static_cast<unsigned>(attemptNum),
                      static_cast<unsigned>(maxAttempts),
                      static_cast<unsigned>(hops),
                      static_cast<unsigned long>(attemptTimeoutMs),
                      security::NonceManager::statusToString(codec_.nonceStatus()));
        notifyIfTerminalFailure(cmdRec.commandId);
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
        recordAttemptDiag(hops, pkt.packetId, "SKIP_WRAP_FAIL", attemptTimeoutMs, "ABORT_ROUTE_OVF", false);
        Serial.printf("[Mesh] RELAY_CMD attempt: cmd=#%lu seq=%lu pole=%s attempt=%u/%u hops=%u pkt_id=%lu tx=SKIP_WRAP_FAIL timeout_ms=%lu retry_sched=ABORT_ROUTE_OVF\n",
                      static_cast<unsigned long>(cmdRec.commandId),
                      static_cast<unsigned long>(cmdRec.seq),
                      mesh::formatNodeId(cmdRec.targetPoleId).c_str(),
                      static_cast<unsigned>(attemptNum),
                      static_cast<unsigned>(maxAttempts),
                      static_cast<unsigned>(hops),
                      static_cast<unsigned long>(pkt.packetId),
                      static_cast<unsigned long>(attemptTimeoutMs));
        notifyIfTerminalFailure(cmdRec.commandId);
        return;
    }

    if (transmitPacket(pkt)) {
        ++relayCmdTxCount_;
        if (cmdRec.attemptCount > 0) {
            ++relayCmdRetryCount_;
        }
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        cmdMgr_.markSent(cmdRec.commandId, nowMs, hops, attemptTimeoutMs);
        xSemaphoreGive(cmdMutex_);
        recordAttemptDiag(hops, pkt.packetId, "OK", attemptTimeoutMs, "WAIT_ACK", true);
        Serial.printf("[Mesh] RELAY_CMD attempt: cmd=#%lu seq=%lu pole=%s attempt=%u/%u hops=%u pkt_id=%lu tx=OK timeout_ms=%lu retry_sched=WAIT_ACK\n",
                      static_cast<unsigned long>(cmdRec.commandId),
                      static_cast<unsigned long>(cmdRec.seq),
                      mesh::formatNodeId(cmdRec.targetPoleId).c_str(),
                      static_cast<unsigned>(attemptNum),
                      static_cast<unsigned>(maxAttempts),
                      static_cast<unsigned>(hops),
                      static_cast<unsigned long>(pkt.packetId),
                      static_cast<unsigned long>(attemptTimeoutMs));
    } else {
        bool retryScheduled = false;
        uint32_t backoffMs = 0;
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        cmdMgr_.markRetryOrFail(cmdRec.commandId, "LoRa TX failed", nowMs, hops);
        const PoleCommandRecord* after = cmdMgr_.findByCommandId(cmdRec.commandId);
        if (after && after->status == CommandStatus::RETRY_PENDING) {
            retryScheduled = true;
            backoffMs = (after->nextRetryAtMs >= nowMs) ? (after->nextRetryAtMs - nowMs) : 0;
        }
        xSemaphoreGive(cmdMutex_);
        char schedBuf[28];
        std::snprintf(schedBuf, sizeof(schedBuf),
                      retryScheduled ? "RETRY_IN_%luMS" : "EXHAUSTED_FAIL",
                      static_cast<unsigned long>(backoffMs));
        recordAttemptDiag(hops, pkt.packetId, "FAILED", attemptTimeoutMs, schedBuf, false);
        Serial.printf("[Mesh] RELAY_CMD attempt: cmd=#%lu seq=%lu pole=%s attempt=%u/%u hops=%u pkt_id=%lu tx=FAILED timeout_ms=%lu retry_sched=%s\n",
                      static_cast<unsigned long>(cmdRec.commandId),
                      static_cast<unsigned long>(cmdRec.seq),
                      mesh::formatNodeId(cmdRec.targetPoleId).c_str(),
                      static_cast<unsigned>(attemptNum),
                      static_cast<unsigned>(maxAttempts),
                      static_cast<unsigned>(hops),
                      static_cast<unsigned long>(pkt.packetId),
                      static_cast<unsigned long>(attemptTimeoutMs),
                      schedBuf);
        notifyIfTerminalFailure(cmdRec.commandId);
    }
}

bool GatewayMesh::sendOtaVerifyAck(uint64_t poleId, uint32_t sessionId) {
    syncSecurityKey();
    if (!codec_.isKeyConfigured() || !radio_.isReady() || sessionId == 0) {
        return false;
    }

    std::vector<uint64_t> route;
    if (!registry_.computeRouteTo(poleId, route) || route.empty()) {
        route.clear();
        route.push_back(poleId);
    }

    ota::OtaVerifyAckPlain ack;
    ack.targetPoleId = poleId;
    ack.sessionId    = sessionId;
    ack.ackStatus    = static_cast<uint8_t>(ota::OtaVerifyAckStatus::CONFIRMED);

    uint8_t sealed[64];
    uint8_t sealedLen = 0;
    if (!ota::sealOtaVerifyAck(codec_, ack, mesh::kGatewayNodeId, poleId,
                               sealed, sizeof(sealed), sealedLen)) {
        return false;
    }

    mesh::MeshPacket rp;
    rp.msgType     = mesh::MeshMsgType::OTA_VERIFY_ACK;
    rp.originId    = mesh::kGatewayNodeId;
    rp.finalDestId = poleId;
    rp.prevHopId   = mesh::kGatewayNodeId;
    rp.nextHopId   = route[0];
    rp.packetId    = nextPacketId_++;
    rp.hopCount    = 0;
    rp.maxHops     = mesh::kMaxMeshHops;
    if (!mesh::wrapRouteEnvelope(route, sealed, sealedLen,
                                 rp.payload, sizeof(rp.payload), rp.payloadLen)) {
        return false;
    }
    return transmitPacket(rp);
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
            ++discoveryDecodeFailCount_;
            Serial.printf("[Mesh] Discovery decode failed from origin=%s len=%u (fail_cnt=%lu).\n",
                          mesh::formatNodeId(pkt.originId).c_str(),
                          static_cast<unsigned>(pkt.payloadLen),
                          static_cast<unsigned long>(discoveryDecodeFailCount_));
            return;
        }
        if (rpt.poleId != pkt.originId || rpt.poleId <= mesh::kGatewayNodeId) {
            ++discoveryDecodeFailCount_;
            Serial.printf("[Mesh] Discovery origin mismatch: pkt_origin=%s rpt_pole=%s (fail_cnt=%lu).\n",
                          mesh::formatNodeId(pkt.originId).c_str(),
                          mesh::formatNodeId(rpt.poleId).c_str(),
                          static_cast<unsigned long>(discoveryDecodeFailCount_));
            return;
        }
        ++discoveryRxCount_;
        if (rpt.hopCount == 1 && rpt.selectedParentId == mesh::kGatewayNodeId) {
            rpt.parentRssi = static_cast<int16_t>(rxRssi);
            long snrScaled = static_cast<long>(rxSnr * 4.0f);
            if (snrScaled < -128L) snrScaled = -128L;
            if (snrScaled > 127L) snrScaled = 127L;
            rpt.parentSnrX4 = static_cast<int8_t>(snrScaled);
        }

        const DiscoveryOutcome outcome = registry_.onDiscoveryReport(rpt, millis());
        PoleRecord rec;
        if (registry_.findCopy(rpt.poleId, rec)) {
            if ((outcome == DiscoveryOutcome::NEW_PENDING ||
                 outcome == DiscoveryOutcome::UPDATED_PENDING) &&
                !rec.pendingNoticeDelivered && !rec.pendingNoticeQueued) {
                if (outcome == DiscoveryOutcome::NEW_PENDING) {
                    ++registryNewPendingCount_;
                }
                MeshAdminNotice n;
                n.type      = MeshNoticeType::NEW_PENDING_POLE;
                n.poleId    = rpt.poleId;
                n.parentId  = rec.recommendedParentId;
                n.hopCount  = rec.hopCount;
                n.rssi      = rec.rssi;
                n.snrX4     = rec.snrX4;
                n.linkScore = rec.linkScore;
                const bool queued = enqueueNotice(n);
                registry_.markPendingNoticeQueued(
                    rpt.poleId, queued, queued ? "" : "NOTICE_QUEUE_FULL");
                Serial.printf("[Mesh] %s Pole=%s parent=%s hops=%u rssi=%d persist=%s tg_notice=%s\n",
                              (outcome == DiscoveryOutcome::NEW_PENDING) ? "NEW_PENDING" : "PENDING_RETRY_NOTICE",
                              mesh::formatNodeId(rpt.poleId).c_str(),
                              mesh::formatNodeId(rec.recommendedParentId).c_str(),
                              static_cast<unsigned>(rec.hopCount),
                              static_cast<int>(rec.rssi),
                              registry_.lastPersistSucceeded() ? "SAVED" : "FAILED",
                              queued ? "QUEUED_UNCONFIRMED" : "QUEUE_FULL");
            } else if (outcome == DiscoveryOutcome::REDETECTED_DELETED &&
                       !rec.redetectNoticeDelivered && !rec.redetectNoticeQueued) {
                MeshAdminNotice n;
                n.type      = MeshNoticeType::REDETECTED_DELETED_POLE;
                n.poleId    = rpt.poleId;
                n.parentId  = rec.recommendedParentId;
                n.hopCount  = rec.hopCount;
                n.rssi      = rec.rssi;
                n.snrX4     = rec.snrX4;
                n.linkScore = rec.linkScore;
                const bool queued = enqueueNotice(n);
                registry_.markRedetectNoticeQueued(
                    rpt.poleId, queued, queued ? "" : "NOTICE_QUEUE_FULL");
                Serial.printf("[Mesh] REDETECTED_DELETED Pole=%s (auto-activation blocked, tg_notice=%s)\n",
                              mesh::formatNodeId(rpt.poleId).c_str(),
                              queued ? "QUEUED_UNCONFIRMED" : "QUEUE_FULL");
            }
        }
        sendRouteAssign(rpt.poleId);
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::ROUTE_ASSIGN_ACK &&
        pkt.finalDestId == mesh::kGatewayNodeId) {
        mesh::RouteAssignAckPayload ack;
        if (!mesh::decodeRouteAssignAck(pkt.payload, pkt.payloadLen, ack) ||
            ack.poleId != pkt.originId || ack.poleId <= mesh::kGatewayNodeId) {
            return;
        }
        ++routeAssignAckRxCount_;
        const uint32_t nowMs = millis();
        PoleRecord rec;
        const bool hasRec = registry_.findCopy(ack.poleId, rec);
        const bool wasUnresolved = hasRec && rec.pendingRouteAssignUnresolved;
        bool confirmedByTracker = false;
        if (cmdMutex_) {
            xSemaphoreTake(cmdMutex_, portMAX_DELAY);
            confirmedByTracker = pendingRouteAssigns_.confirmAck(ack.poleId, ack.routeEpoch);
            xSemaphoreGive(cmdMutex_);
        }
        const bool applyOk = (ack.routeApplyOk != 0);
        registry_.updateRouteAssignLifecycle(
            ack.poleId,
            applyOk ? RouteAssignStatus::DESTINATION_CONFIRMED : RouteAssignStatus::BUILD_FAILED,
            ack.routeEpoch,
            nowMs,
            hasRec ? rec.routeAssignTxAttempts : 1,
            applyOk ? "NONE" : "POLE_REJECTED_ROUTE_ASSIGN",
            !applyOk,
            true);
        Serial.printf("[Mesh] ROUTE_ASSIGN_ACK rx: pole=%s state=%u parent=%s hops=%u epoch=%lu apply=%s\n",
                      mesh::formatNodeId(ack.poleId).c_str(),
                      static_cast<unsigned>(ack.appliedRegState),
                      mesh::formatNodeId(ack.appliedParentId).c_str(),
                      static_cast<unsigned>(ack.hopCount),
                      static_cast<unsigned long>(ack.routeEpoch),
                      applyOk ? "CONFIRMED" : "REJECTED");
        if (hasRec && (wasUnresolved || confirmedByTracker)) {
            emitRouteAssignNotice(rec,
                                  applyOk ? RouteAssignStatus::DESTINATION_CONFIRMED : RouteAssignStatus::BUILD_FAILED,
                                  ack.appliedRegState,
                                  ack.appliedParentId,
                                  ack.hopCount,
                                  ack.routeEpoch,
                                  applyOk ? "Destination Pole confirmed route/state assignment"
                                          : "Destination Pole rejected route/state payload");
        }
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

    if (pkt.msgType == mesh::MeshMsgType::RELAY_ACK) {
        if (pkt.finalDestId != mesh::kGatewayNodeId || pkt.originId <= mesh::kGatewayNodeId) {
            ++ackAuthFailCount_;
            const uint32_t nowMs = millis();
            if (lastAckAuthFailLogMs_ == 0 || (nowMs - lastAckAuthFailLogMs_ >= 5000UL)) {
                lastAckAuthFailLogMs_ = nowMs;
                Serial.printf("[MeshSec] RELAY_ACK rx=1 origin=%s dest=%s pkt_id=%lu auth=FAILED(INVALID_ENVELOPE) pole_match=N/A cmd_match=N/A seq_match=N/A result=REJECTED\n",
                              mesh::formatNodeId(pkt.originId).c_str(),
                              mesh::formatNodeId(pkt.finalDestId).c_str(),
                              static_cast<unsigned long>(pkt.packetId));
            }
            return;
        }
        security::RelayAckPlain ack;
        if (!codec_.openRelayAck(pkt.payload,
                                 pkt.payloadLen,
                                 pkt.originId,
                                 pkt.finalDestId,
                                 ack)) {
            ++ackAuthFailCount_;
            const char* reason = codec_.isKeyConfigured()
                ? "AES_GCM_AUTH_FAILED"
                : (!configStore_.get().hasMeshKey()
                       ? (configStore_.get().hasCorruptMeshKey ? "CORRUPT_KEY_IN_NVS" : "KEY_MISSING")
                       : security::NonceManager::statusToString(codec_.nonceStatus()));
            xSemaphoreTake(cmdMutex_, portMAX_DELAY);
            GatewayPoleCmdDiag& d = findOrAddPoleDiagLocked(pkt.originId);
            ++d.ackAuthFailCount;
            std::snprintf(d.lastAckAuth, sizeof(d.lastAckAuth), "%s", reason);
            std::snprintf(d.lastAckMatch, sizeof(d.lastAckMatch), "N/A");
            std::snprintf(d.lastFinalResult, sizeof(d.lastFinalResult), "AUTH_REJECTED");
            xSemaphoreGive(cmdMutex_);
            const uint32_t nowMs = millis();
            if (lastAckAuthFailLogMs_ == 0 || (nowMs - lastAckAuthFailLogMs_ >= 5000UL)) {
                lastAckAuthFailLogMs_ = nowMs;
                Serial.printf("[MeshSec] RELAY_ACK rx=1 origin=%s pkt_id=%lu auth=FAILED(%s) pole_match=N/A cmd_match=N/A seq_match=N/A result=AUTH_REJECTED (ack_auth_fail=%lu)\n",
                              mesh::formatNodeId(pkt.originId).c_str(),
                              static_cast<unsigned long>(pkt.packetId),
                              reason,
                              static_cast<unsigned long>(ackAuthFailCount_));
            }
            return;
        }
        ++ackRxCount_;

        // Originator identity must match authenticated payload poleId
        if (ack.poleId != pkt.originId) {
            ++ackAuthFailCount_;
            xSemaphoreTake(cmdMutex_, portMAX_DELAY);
            GatewayPoleCmdDiag& d = findOrAddPoleDiagLocked(pkt.originId);
            ++d.ackAuthFailCount;
            std::snprintf(d.lastAckAuth, sizeof(d.lastAckAuth), "OK");
            std::snprintf(d.lastAckMatch, sizeof(d.lastAckMatch), "POLE_ID_MISMATCH");
            std::snprintf(d.lastFinalResult, sizeof(d.lastFinalResult), "REJECTED_POLE_MISMATCH");
            xSemaphoreGive(cmdMutex_);
            const uint32_t nowMs = millis();
            if (lastAckAuthFailLogMs_ == 0 || (nowMs - lastAckAuthFailLogMs_ >= 2000UL)) {
                lastAckAuthFailLogMs_ = nowMs;
                Serial.printf("[MeshSec] RELAY_ACK rx=1 origin=%s pkt_id=%lu auth=OK pole_match=MISMATCH(ack=%s) cmd_match=N/A seq_match=N/A result=REJECTED_POLE_MISMATCH\n",
                              mesh::formatNodeId(pkt.originId).c_str(),
                              static_cast<unsigned long>(pkt.packetId),
                              mesh::formatNodeId(ack.poleId).c_str());
            }
            return;
        }

        const char* execName = "UNKNOWN";
        switch (static_cast<security::AckExecStatus>(ack.execStatus)) {
            case security::AckExecStatus::OK:                     execName = "OK"; break;
            case security::AckExecStatus::REJECTED_STALE_SEQ:     execName = "REJECTED_STALE_SEQ"; break;
            case security::AckExecStatus::REJECTED_TARGET:        execName = "REJECTED_TARGET"; break;
            case security::AckExecStatus::RELAY_UNCONFIGURED:     execName = "RELAY_UNCONFIGURED"; break;
            case security::AckExecStatus::INVALID_GPIO:           execName = "INVALID_GPIO"; break;
            case security::AckExecStatus::GPIO_READBACK_MISMATCH: execName = "GPIO_READBACK_MISMATCH"; break;
        }

        PoleCommandRecord updated;
        bool matched = false;
        AckMatchOutcome outcome = AckMatchOutcome::UNKNOWN_COMMAND_ID;
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        matched = cmdMgr_.onAckReceived(ack, millis(), updated, outcome);
        GatewayPoleCmdDiag& d = findOrAddPoleDiagLocked(ack.poleId);
        std::snprintf(d.lastAckAuth, sizeof(d.lastAckAuth), "OK");
        if (matched) {
            ++d.ackRxCount;
            std::snprintf(d.lastAckMatch, sizeof(d.lastAckMatch), "MATCHED");
            const char* finalTag = (updated.status == CommandStatus::CONFIRMED_ON)
                ? "CONFIRMED_ON"
                : ((updated.status == CommandStatus::CONFIRMED_OFF)
                       ? "CONFIRMED_OFF"
                       : execName);
            std::snprintf(d.lastFinalResult, sizeof(d.lastFinalResult), "%s", finalTag);
            std::snprintf(d.lastRetrySched, sizeof(d.lastRetrySched), "CANCELLED_ACKED");
        } else {
            ++d.ackUnmatchedCount;
        }
        xSemaphoreGive(cmdMutex_);

        if (matched) {
            const char* finalTag = (updated.status == CommandStatus::CONFIRMED_ON)
                ? "CONFIRMED_ON"
                : ((updated.status == CommandStatus::CONFIRMED_OFF)
                       ? "CONFIRMED_OFF"
                       : execName);
            Serial.printf("[Mesh] RELAY_ACK rx=1 pole=%s origin=%s pkt_id=%lu cmd=#%lu seq=%lu hops=%u auth=OK pole_match=OK cmd_match=OK seq_match=OK exec=%s relay=%u readback=%u result=%s\n",
                          mesh::formatNodeId(ack.poleId).c_str(),
                          mesh::formatNodeId(pkt.originId).c_str(),
                          static_cast<unsigned long>(pkt.packetId),
                          static_cast<unsigned long>(updated.commandId),
                          static_cast<unsigned long>(updated.seq),
                          static_cast<unsigned>(ack.hopCount),
                          execName,
                          static_cast<unsigned>(ack.actualRelayState),
                          static_cast<unsigned>(ack.gpioReadback),
                          finalTag);
            if (updated.status == CommandStatus::CONFIRMED_ON ||
                updated.status == CommandStatus::CONFIRMED_OFF) {
                registry_.updateRelayFeedback(ack.poleId, ack.seq, ack.actualRelayState);
            } else if (static_cast<security::AckExecStatus>(ack.execStatus) ==
                           security::AckExecStatus::REJECTED_STALE_SEQ &&
                       ack.lastExecSeq > 0) {
                registry_.recordDispatchedCmdSeq(ack.poleId, ack.lastExecSeq);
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
        } else {
            ++unmatchedAckCount_;
            const char* poleMatchStr = (outcome == AckMatchOutcome::POLE_ID_MISMATCH) ? "MISMATCH" : "OK";
            const char* cmdMatchStr  = (outcome == AckMatchOutcome::UNKNOWN_COMMAND_ID) ? "UNKNOWN" : "OK";
            const char* seqMatchStr  = "OK";
            const char* reasonStr    = "Unknown";
            switch (outcome) {
                case AckMatchOutcome::UNKNOWN_COMMAND_ID:
                    seqMatchStr = "N/A";
                    reasonStr   = "UNKNOWN_COMMAND_ID";
                    break;
                case AckMatchOutcome::POLE_ID_MISMATCH:
                    cmdMatchStr = "OK";
                    seqMatchStr = "N/A";
                    reasonStr   = "POLE_ID_MISMATCH";
                    break;
                case AckMatchOutcome::SEQ_MISMATCH:
                    seqMatchStr = "MISMATCH";
                    reasonStr   = "SEQ_MISMATCH";
                    break;
                case AckMatchOutcome::REJECTED_SUPERSEDED:
                    seqMatchStr = "SUPERSEDED";
                    reasonStr   = "REJECTED_SUPERSEDED";
                    break;
                case AckMatchOutcome::REJECTED_ALREADY_COMPLETED:
                    seqMatchStr = "ALREADY_COMPLETED";
                    reasonStr   = "ALREADY_COMPLETED";
                    break;
                case AckMatchOutcome::MATCHED:
                    reasonStr   = "MATCHED";
                    break;
            }
            xSemaphoreTake(cmdMutex_, portMAX_DELAY);
            if (outcome != AckMatchOutcome::POLE_ID_MISMATCH &&
                static_cast<security::AckExecStatus>(ack.execStatus) ==
                    security::AckExecStatus::REJECTED_STALE_SEQ &&
                ack.lastExecSeq > 0) {
                cmdMgr_.seedMinSeqForPole(ack.poleId, ack.lastExecSeq);
            }
            GatewayPoleCmdDiag& du = findOrAddPoleDiagLocked(ack.poleId);
            std::snprintf(du.lastAckMatch, sizeof(du.lastAckMatch), "%s", reasonStr);
            std::snprintf(du.lastFinalResult, sizeof(du.lastFinalResult), "UNMATCHED");
            xSemaphoreGive(cmdMutex_);
            if (outcome != AckMatchOutcome::POLE_ID_MISMATCH &&
                static_cast<security::AckExecStatus>(ack.execStatus) ==
                    security::AckExecStatus::REJECTED_STALE_SEQ &&
                ack.lastExecSeq > 0) {
                registry_.recordDispatchedCmdSeq(ack.poleId, ack.lastExecSeq);
            }

            const uint32_t nowMs = millis();
            if (lastUnmatchedAckLogMs_ == 0 || (nowMs - lastUnmatchedAckLogMs_ >= 2000UL)) {
                lastUnmatchedAckLogMs_ = nowMs;
                Serial.printf("[Mesh] RELAY_ACK rx=1 origin=%s pkt_id=%lu cmd=#%lu seq=%lu auth=OK pole_match=%s cmd_match=%s seq_match=%s result=UNMATCHED(%s) unmatched_cnt=%lu\n",
                              mesh::formatNodeId(ack.poleId).c_str(),
                              static_cast<unsigned long>(pkt.packetId),
                              static_cast<unsigned long>(ack.commandId),
                              static_cast<unsigned long>(ack.seq),
                              poleMatchStr,
                              cmdMatchStr,
                              seqMatchStr,
                              reasonStr,
                              static_cast<unsigned long>(unmatchedAckCount_));
            }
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
        if (handled) {
            if (!eventMsg.empty()) {
                MeshAdminNotice n;
                n.type   = MeshNoticeType::POLE_OTA_EVENT;
                n.poleId = st.poleId;
                std::snprintf(n.detail, sizeof(n.detail), "%s", eventMsg.c_str());
                enqueueNotice(n);
            }
            if (st.statusCode == static_cast<uint8_t>(ota::OtaPoleStatusCode::INSTALLED_VERIFIED)) {
                sendOtaVerifyAck(st.poleId, st.sessionId);
            }
        }
    }
}

void GatewayMesh::poll() {
    ++meshPollCount_;
    syncSecurityKey();

    const uint32_t now = millis();
    std::vector<PoleCommandRecord> retryScheduled;
    std::vector<PoleCommandRecord> timedOut;
    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    cmdMgr_.evaluateRetriesAndTimeouts(now, retryScheduled, timedOut);
    xSemaphoreGive(cmdMutex_);

    for (const auto& r : retryScheduled) {
        const uint32_t backoffMs = (r.nextRetryAtMs >= now) ? (r.nextRetryAtMs - now) : 0;
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        GatewayPoleCmdDiag& d = findOrAddPoleDiagLocked(r.targetPoleId);
        std::snprintf(d.lastRetrySched, sizeof(d.lastRetrySched),
                      "RETRY_%u_IN_%luMS",
                      static_cast<unsigned>(r.attemptCount + 1),
                      static_cast<unsigned long>(backoffMs));
        xSemaphoreGive(cmdMutex_);
        Serial.printf("[Mesh] RELAY_CMD retry_sched=SCHEDULED: cmd=#%lu seq=%lu pole=%s next_attempt=%u/%u hops=%u backoff_ms=%lu timeout_ms=%lu\n",
                      static_cast<unsigned long>(r.commandId),
                      static_cast<unsigned long>(r.seq),
                      mesh::formatNodeId(r.targetPoleId).c_str(),
                      static_cast<unsigned>(r.attemptCount + 1),
                      static_cast<unsigned>(r.maxAttempts),
                      static_cast<unsigned>(r.hopCount),
                      static_cast<unsigned long>(backoffMs),
                      static_cast<unsigned long>(r.attemptTimeoutMs));
    }

    for (const auto& t : timedOut) {
        ++commandTimeoutCount_;
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        GatewayPoleCmdDiag& d = findOrAddPoleDiagLocked(t.targetPoleId);
        ++d.cmdTimeoutCount;
        std::snprintf(d.lastRetrySched, sizeof(d.lastRetrySched), "EXHAUSTED_TIMEOUT");
        std::snprintf(d.lastFinalResult, sizeof(d.lastFinalResult), "TIMEOUT");
        xSemaphoreGive(cmdMutex_);
        Serial.printf("[Mesh] RELAY_CMD retry_sched=EXHAUSTED_TIMEOUT: cmd=#%lu seq=%lu pole=%s attempts=%u/%u hops=%u result=TIMEOUT\n",
                      static_cast<unsigned long>(t.commandId),
                      static_cast<unsigned long>(t.seq),
                      mesh::formatNodeId(t.targetPoleId).c_str(),
                      static_cast<unsigned>(t.attemptCount),
                      static_cast<unsigned>(t.maxAttempts),
                      static_cast<unsigned>(t.hopCount));
        MeshAdminNotice n;
        n.type             = MeshNoticeType::CMD_TIMEOUT_RESULT;
        n.poleId           = t.targetPoleId;
        n.commandId        = t.commandId;
        n.seq              = t.seq;
        n.cmdStatus        = t.status;
        n.actualRelayState = static_cast<uint8_t>(security::RelayOutputState::UNKNOWN);
        n.gpioReadback     = 0xFF;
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
        (void)beaconScheduler_.evaluatePollDecision(false, false, now);
        return;
    }

    // Drain incoming RX frames first (bounded per poll so glitched SPI IRQs cannot starve beacons/CLI)
    constexpr size_t kMaxRxFramesPerPoll = 8;
    LoraRxFrame frame;
    for (size_t rxIter = 0; rxIter < kMaxRxFramesPerPoll && radio_.receiveFrame(frame); ++rxIter) {
        mesh::MeshPacket pkt;
        mesh::PacketDecodeDetail detail{};
        if (mesh::decodePacketDetailed(frame.data, frame.len, pkt, &detail)) {
            ++rxCount_;
            ++packetDecodeOkCount_;
            handleIncomingPacket(pkt, frame.rssi, frame.snr);
        } else {
            ++packetDecodeFailCount_;
            if (detail.status == mesh::PacketDecodeStatus::WRONG_PROTOCOL_VERSION) {
                ++wrongProtocolVersionCount_;
            }
            const uint32_t decFailMs = millis();
            if (lastRxDecodeFailLogMs_ == 0 || (decFailMs - lastRxDecodeFailLogMs_ >= 5000UL)) {
                lastRxDecodeFailLogMs_ = decFailMs;
                Serial.printf("[Mesh] WARNING: RX frame decode failed status=%s obs_ver=%u(local=%u) bytes=%lu rssi=%d snr=%.2f total_fail=%lu.\n",
                              mesh::packetDecodeStatusToString(detail.status),
                              static_cast<unsigned>(detail.observedVersion),
                              static_cast<unsigned>(mesh::kProtocolVersion),
                              static_cast<unsigned long>(frame.len),
                              frame.rssi,
                              static_cast<double>(frame.snr),
                              static_cast<unsigned long>(packetDecodeFailCount_));
            }
        }
    }

    pollRouteAssignAckTimeouts(millis());

    const uint32_t beaconCheckMs = millis();
    if (beaconScheduler_.evaluatePollDecision(radio_.isReady(),
                                              txPacer_.canTransmitRadio(beaconCheckMs),
                                              beaconCheckMs)) {
        sendGatewayBeacon();
    }

    // Alternate turn priority fairly between pending route assignments and queued relay commands
    if (txPacer_.canTransmitRadio(millis())) {
        if (routeDispatchTurn_) {
            dispatchPendingRouteAssigns();
            if (txPacer_.canTransmitRadio(millis())) {
                dispatchNextQueuedCommand();
            }
        } else {
            dispatchNextQueuedCommand();
            if (txPacer_.canTransmitRadio(millis())) {
                dispatchPendingRouteAssigns();
            }
        }
        routeDispatchTurn_ = !routeDispatchTurn_;
    }

    drivePoleOtaCampaign();
}

} // namespace mscb
