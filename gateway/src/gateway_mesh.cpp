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

void GatewayMesh::setBootSessionContext(uint32_t bootEpoch,
                                        uint32_t sessionNonce,
                                        ResetReasonCode resetReason) {
    const uint32_t safeNonce = (sessionNonce != 0) ? sessionNonce : 1UL;
    bootSession_.init(bootEpoch, safeNonce, resetReason);
}

void GatewayMesh::begin() {
    if (!noticeMutex_) {
        noticeMutex_ = xSemaphoreCreateMutex();
    }
    if (noticeMutex_) {
        xSemaphoreTake(noticeMutex_, portMAX_DELAY);
        noticeBuffer_.clear();
        xSemaphoreGive(noticeMutex_);
    }
    beaconScheduler_.reset();
    dedup_.clear();

    syncSecurityKey();

    // Seed outer packetId & OTA session counter monotonically across Gateway reboots.
    // Pending relay commands are never auto-replayed from flash after reset/brownout.
    const uint32_t configEpoch = configStore_.get().meshBootEpoch;
    const uint32_t effectiveBootEpoch = (bootSession_.bootEpoch != 0) ? bootSession_.bootEpoch : configEpoch;
    if (bootSession_.bootEpoch == 0) {
        const uint32_t fallbackNonce = (millis() ^ static_cast<uint32_t>(effectiveBootEpoch * 2654435761UL)) | 1UL;
        bootSession_.init(effectiveBootEpoch, fallbackNonce, bootSession_.resetReason);
    }
    nextPacketId_ = mesh::seedPacketIdForBootEpoch(effectiveBootEpoch);
    const uint32_t epochSeed = ((effectiveBootEpoch & 0xFFFFUL) << 12) + 100UL;
    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    otaCampaign_.seedSessionBase(epochSeed);
    pendingRouteAssigns_.clear();
    routeNoticeTracker_.clear();
    poleRouteDiags_.clear();
    bootSession_.interruptedRouteAssignCount = 0;
    bootSession_.interruptedCommandCount     = 0;
    xSemaphoreGive(cmdMutex_);

    // Seed CommandManager with persisted per-Pole SEQ so SEQ strictly increases across reboots
    // and safely re-queue unresolved ROUTE_ASSIGN / undelivered Pending/Redetected Telegram notices.
    const auto all = registry_.snapshotAll();
    uint32_t maxRouteEpoch = 0;
    uint32_t interruptedRa = 0;
    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    for (const auto& p : all) {
        if (p.lastCmdSeq > 0) {
            cmdMgr_.seedMinSeqForPole(p.poleId, p.lastCmdSeq);
        }
        if (p.routeEpoch > maxRouteEpoch) {
            maxRouteEpoch = p.routeEpoch;
        }
        if (p.pendingRouteAssignUnresolved &&
            p.state != PoleRegState::PENDING &&
            p.routeAssignStatus != RouteAssignStatus::TIMED_OUT &&
            p.routeAssignStatus != RouteAssignStatus::QUEUE_FULL_REJECTED &&
            p.routeAssignStatus != RouteAssignStatus::BUILD_FAILED) {
            std::vector<uint64_t> routeHops;
            const uint8_t hops = (registry_.computeRouteTo(p.poleId, routeHops) && !routeHops.empty())
                ? static_cast<uint8_t>(routeHops.size()) : 1;
            if (pendingRouteAssigns_.enqueue(p.poleId,
                                             millis(),
                                             p.routeEpoch,
                                             hops,
                                             true,
                                             400UL,
                                             static_cast<uint8_t>(p.state),
                                             p.parentId,
                                             bootSession_.sessionNonce)) {
                ++interruptedRa;
            }
        }
    }
    bootSession_.interruptedRouteAssignCount = interruptedRa;
    nextRouteEpoch_ = (epochSeed > maxRouteEpoch + 1UL) ? epochSeed : (maxRouteEpoch + 1UL);
    xSemaphoreGive(cmdMutex_);
    Serial.printf("[Mesh] Boot session initialized: session=%s reset_reason=%s brownout=%s interrupted_ra=%lu next_route_epoch=%lu\n",
                  bootSession_.sessionId,
                  resetReasonToString(bootSession_.resetReason),
                  bootSession_.brownoutDetected ? "YES" : "NO",
                  static_cast<unsigned long>(interruptedRa),
                  static_cast<unsigned long>(nextRouteEpoch_));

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

GatewayPoleRouteDiag& GatewayMesh::findOrAddPoleRouteDiagLocked(uint64_t poleId) {
    for (auto& d : poleRouteDiags_) {
        if (d.poleId == poleId) {
            return d;
        }
    }
    GatewayPoleRouteDiag entry;
    entry.poleId = poleId;
    poleRouteDiags_.push_back(entry);
    return poleRouteDiags_.back();
}

std::vector<GatewayPoleRouteDiag> GatewayMesh::snapshotPoleRouteDiags() const {
    if (!cmdMutex_) {
        return {};
    }
    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    auto copy = poleRouteDiags_;
    xSemaphoreGive(cmdMutex_);
    return copy;
}

uint32_t GatewayMesh::meshNoticeDroppedCount() const {
    if (!noticeMutex_) return 0;
    xSemaphoreTake(noticeMutex_, portMAX_DELAY);
    const uint32_t v = noticeBuffer_.droppedCount();
    xSemaphoreGive(noticeMutex_);
    return v;
}

uint32_t GatewayMesh::meshNoticeCoalescedCount() const {
    if (!noticeMutex_) return 0;
    xSemaphoreTake(noticeMutex_, portMAX_DELAY);
    const uint32_t v = noticeBuffer_.coalescedCount();
    xSemaphoreGive(noticeMutex_);
    return v;
}

uint32_t GatewayMesh::meshNoticeCancelledCount() const {
    if (!noticeMutex_) return 0;
    xSemaphoreTake(noticeMutex_, portMAX_DELAY);
    const uint32_t v = noticeBuffer_.cancelledCount();
    xSemaphoreGive(noticeMutex_);
    return v;
}

size_t GatewayMesh::meshNoticeBufferDepth() const {
    if (!noticeMutex_) return 0;
    xSemaphoreTake(noticeMutex_, portMAX_DELAY);
    const size_t v = noticeBuffer_.size();
    xSemaphoreGive(noticeMutex_);
    return v;
}

size_t GatewayMesh::routeAssignQueueDepth() const {
    if (!cmdMutex_) return 0;
    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    const size_t v = pendingRouteAssigns_.size();
    xSemaphoreGive(cmdMutex_);
    return v;
}

size_t GatewayMesh::routeAssignAwaitingAckCount() const {
    if (!cmdMutex_) return 0;
    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    const size_t v = pendingRouteAssigns_.awaitingAckCount();
    xSemaphoreGive(cmdMutex_);
    return v;
}

bool GatewayMesh::enqueueNotice(const MeshAdminNotice& notice) {
    if (!noticeMutex_) {
        ++noticeQueueFailCount_;
        return false;
    }
    MeshAdminNotice stamped = notice;
    if (stamped.enqueuedAtMs == 0) {
        stamped.enqueuedAtMs = millis();
    }
    xSemaphoreTake(noticeMutex_, portMAX_DELAY);
    if (stamped.type == MeshNoticeType::ROUTE_ASSIGN_RESULT &&
        stamped.routeAssignStatus == RouteAssignStatus::DESTINATION_CONFIRMED) {
        noticeBuffer_.cancelRouteTimeoutsForPole(stamped.poleId, stamped.seq);
    }
    const bool ok = noticeBuffer_.push(stamped);
    xSemaphoreGive(noticeMutex_);
    if (ok) {
        ++noticeQueueOkCount_;
        return true;
    }
    ++noticeQueueFailCount_;
    return false;
}

bool GatewayMesh::dequeueAdminNotice(MeshAdminNotice& outNotice) {
    if (!noticeMutex_) return false;
    xSemaphoreTake(noticeMutex_, portMAX_DELAY);
    const bool ok = noticeBuffer_.popNext(outNotice);
    xSemaphoreGive(noticeMutex_);
    return ok;
}

bool GatewayMesh::transmitPacket(const mesh::MeshPacket& pkt) {
    if (!radio_.isReady()) {
        ++txFailCount_;
        return false;
    }
    uint8_t wire[mesh::kMaxPacketBytes];
    size_t wireLen = 0;
    if (!mesh::encodePacket(pkt, wire, sizeof(wire), wireLen)) {
        ++txFailCount_;
        return false;
    }
    if (radio_.sendFrame(wire, wireLen)) {
        ++txCount_;
        txPacer_.onRadioTxComplete(wireLen, millis());
        return true;
    }
    ++txFailCount_;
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
        ++txFailCount_;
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
        if (rec.state != PoleRegState::DELETED) {
            return false;
        }
        // Best-effort 1-hop fallback for DELETED cleanup if its prior relay parent left.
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

void GatewayMesh::emitRecoveryAlertNotice(const HealthAlertEvent& recEv) {
    MeshAdminNotice n;
    n.type               = MeshNoticeType::POLE_RECOVERY_ALERT;
    n.poleId             = recEv.poleId;
    n.parentId           = recEv.parentId;
    n.hopCount           = recEv.hopCount;
    n.linkScore          = recEv.linkScore;
    n.lastCommEpochSec   = recEv.lastCommEpochSec;
    n.offlineDurationSec = recEv.offlineDurationSec;
    enqueueNotice(n);
}

void GatewayMesh::emitRouteAssignNotice(const PoleRecord& rec,
                                        RouteAssignStatus status,
                                        uint8_t appliedRegState,
                                        uint64_t parentId,
                                        uint8_t hopCount,
                                        uint32_t routeEpoch,
                                        const char* detail) {
    bool allowEmit = true;
    if (cmdMutex_) {
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        allowEmit = routeNoticeTracker_.shouldEmitRouteState(
            rec.poleId, routeEpoch, status, appliedRegState, parentId, hopCount);
        xSemaphoreGive(cmdMutex_);
    }
    if (!allowEmit) {
        return;
    }
    MeshAdminNotice n;
    n.type              = MeshNoticeType::ROUTE_ASSIGN_RESULT;
    n.poleId            = rec.poleId;
    n.parentId          = parentId;
    n.hopCount          = hopCount;
    n.seq               = routeEpoch;
    n.routeAssignStatus = status;
    n.appliedRegState   = appliedRegState;
    n.isReregistration  = (rec.routeAssignOrigin == PoleRouteOrigin::REREGISTER);
    n.enqueuedAtMs      = millis();
    std::snprintf(n.detail, sizeof(n.detail), "%s", (detail && detail[0] != '\0') ? detail : "NONE");
    enqueueNotice(n);
}

bool GatewayMesh::initiateRouteAssign(uint64_t poleId,
                                      uint32_t reuseEpoch,
                                      bool trackNotice,
                                      RouteAssignTrigger trigger,
                                      uint32_t initialDelayMs,
                                      std::string* outDetail) {
    const uint32_t now = millis();
    PoleRecord rec;
    const bool hasRec = registry_.findCopy(poleId, rec);
    std::vector<uint64_t> routeHops;
    const bool hasRoute = registry_.computeRouteTo(poleId, routeHops) && !routeHops.empty();
    const uint8_t hopCount = hasRoute ? static_cast<uint8_t>(routeHops.size()) : 1;

    uint32_t routeEpoch = reuseEpoch;
    if (cmdMutex_) {
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        if (routeEpoch == 0) {
            routeEpoch = nextRouteEpoch_++;
            if (routeEpoch == 0) routeEpoch = nextRouteEpoch_++;
        }
        GatewayPoleRouteDiag& d = findOrAddPoleRouteDiagLocked(poleId);
        d.lastEpoch    = routeEpoch;
        d.lastHopCount = hopCount;
        std::snprintf(d.lastTrigger, sizeof(d.lastTrigger), "%s", routeAssignTriggerToString(trigger));
        xSemaphoreGive(cmdMutex_);
    } else if (routeEpoch == 0) {
        routeEpoch = 1;
    }

    const bool deferToQueue = (initialDelayMs > 0) || !radio_.isReady() || !txPacer_.canTransmitRadio(now);
    const uint8_t expectedReg = hasRec ? static_cast<uint8_t>(rec.state) : 0xFF;
    const uint64_t expectedParent = hasRec ? rec.parentId : 0;
    if (deferToQueue) {
        bool queued = false;
        if (cmdMutex_) {
            xSemaphoreTake(cmdMutex_, portMAX_DELAY);
            queued = pendingRouteAssigns_.enqueue(poleId,
                                                  now,
                                                  routeEpoch,
                                                  hopCount,
                                                  trackNotice,
                                                  initialDelayMs,
                                                  expectedReg,
                                                  expectedParent,
                                                  bootSession_.sessionNonce);
            GatewayPoleRouteDiag& d = findOrAddPoleRouteDiagLocked(poleId);
            std::snprintf(d.lastResult, sizeof(d.lastResult),
                          queued ? "QUEUED" : "QUEUE_FULL");
            xSemaphoreGive(cmdMutex_);
        }
        registry_.updateRouteAssignLifecycle(
            poleId,
            queued ? RouteAssignStatus::QUEUED : RouteAssignStatus::QUEUE_FULL_REJECTED,
            routeEpoch,
            now,
            0,
            queued ? "NONE" : "PENDING_ROUTE_QUEUE_FULL",
            true,
            trackNotice && !queued);
        if (!queued && hasRec && trackNotice) {
            registry_.setRouteAssignCooldown(
                poleId, now + PendingRouteAssignQueue::kUnresolvedCooldownMs, true);
            emitRouteAssignNotice(rec,
                                  RouteAssignStatus::QUEUE_FULL_REJECTED,
                                  static_cast<uint8_t>(rec.state),
                                  rec.parentId,
                                  hopCount,
                                  routeEpoch,
                                  "PendingRouteAssignQueue FULL");
        }
        if (outDetail) {
            *outDetail = queued
                ? "Queued for LoRa TX; awaiting destination ROUTE_ASSIGN_ACK"
                : "PendingRouteAssignQueue FULL; ROUTE_ASSIGN rejected";
        }
        return false;
    }

    mesh::MeshPacket pkt;
    if (!buildRouteAssignPacket(poleId, routeEpoch, pkt)) {
        if (cmdMutex_) {
            xSemaphoreTake(cmdMutex_, portMAX_DELAY);
            GatewayPoleRouteDiag& d = findOrAddPoleRouteDiagLocked(poleId);
            std::snprintf(d.lastResult, sizeof(d.lastResult), "BUILD_FAILED");
            xSemaphoreGive(cmdMutex_);
        }
        registry_.updateRouteAssignLifecycle(
            poleId, RouteAssignStatus::BUILD_FAILED, routeEpoch, now, 0, "BUILD_PACKET_FAILED", false, trackNotice);
        if (outDetail) *outDetail = "ROUTE_ASSIGN packet build failed (route/payload invalid)";
        return false;
    }

    const bool txOk = transmitPacket(pkt);
    const uint32_t txDoneMs = millis();
    if (txOk) {
        if (cmdMutex_) {
            xSemaphoreTake(cmdMutex_, portMAX_DELAY);
            GatewayPoleRouteDiag& d = findOrAddPoleRouteDiagLocked(poleId);
            ++d.routeAssignTxCount;
            ++routeAssignSentCount_;
            const uint32_t ackWaitMs = PendingRouteAssignQueue::calculateAckWaitMs(hopCount);
            pendingRouteAssigns_.remove(poleId);
            pendingRouteAssigns_.trackAwaitingAck(
                poleId,
                routeEpoch,
                txDoneMs,
                0,
                ackWaitMs,
                hopCount,
                trackNotice,
                expectedReg,
                expectedParent,
                bootSession_.sessionNonce);
            std::snprintf(d.lastResult, sizeof(d.lastResult), "LOCAL_TX_OK");
            xSemaphoreGive(cmdMutex_);
        }
        Serial.printf("[Mesh] ROUTE_ASSIGN tx: session=%s pole=%s ep=%lu hops=%u trigger=%s result=LOCAL_TX_OK\n",
                      bootSession_.sessionId,
                      mesh::formatNodeId(poleId).c_str(),
                      static_cast<unsigned long>(routeEpoch),
                      static_cast<unsigned>(hopCount),
                      routeAssignTriggerToString(trigger));
        registry_.updateRouteAssignLifecycle(
            poleId, RouteAssignStatus::LOCAL_TX_OK, routeEpoch, txDoneMs, 1, "NONE", true, false);
        if (outDetail) {
            *outDetail = "Local TX OK; awaiting destination Pole ROUTE_ASSIGN_ACK";
        }
        return true;
    }

    bool queued = false;
    if (cmdMutex_) {
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        GatewayPoleRouteDiag& d = findOrAddPoleRouteDiagLocked(poleId);
        ++d.routeAssignTxCount;
        queued = pendingRouteAssigns_.enqueue(
            poleId,
            txDoneMs,
            routeEpoch,
            hopCount,
            trackNotice,
            PendingRouteAssignQueue::kRetryGapMs,
            expectedReg,
            expectedParent,
            bootSession_.sessionNonce);
        std::snprintf(d.lastResult, sizeof(d.lastResult),
                      queued ? "LOCAL_TX_FAIL_REQUEUED" : "QUEUE_FULL");
        xSemaphoreGive(cmdMutex_);
    }
    registry_.updateRouteAssignLifecycle(
        poleId,
        queued ? RouteAssignStatus::LOCAL_TX_FAIL : RouteAssignStatus::QUEUE_FULL_REJECTED,
        routeEpoch,
        txDoneMs,
        1,
        queued ? "LORA_TX_FAILED" : "PENDING_ROUTE_QUEUE_FULL",
        true,
        trackNotice && !queued);
    if (!queued && hasRec && trackNotice) {
        registry_.setRouteAssignCooldown(
            poleId, txDoneMs + PendingRouteAssignQueue::kUnresolvedCooldownMs, true);
        emitRouteAssignNotice(rec,
                              RouteAssignStatus::QUEUE_FULL_REJECTED,
                              static_cast<uint8_t>(rec.state),
                              rec.parentId,
                              hopCount,
                              routeEpoch,
                              "Local LoRa TX failed and PendingRouteAssignQueue FULL");
    }
    if (outDetail) {
        *outDetail = queued
            ? "Local LoRa TX failed; re-queued for retry"
            : "Local LoRa TX failed and PendingRouteAssignQueue FULL";
    }
    return false;
}

void GatewayMesh::resetRouteNoticeTracking(uint64_t poleId) {
    if (cmdMutex_) {
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        routeNoticeTracker_.resetPole(poleId);
        xSemaphoreGive(cmdMutex_);
    } else {
        routeNoticeTracker_.resetPole(poleId);
    }
}

bool GatewayMesh::sendRouteAssign(uint64_t poleId, std::string* outDetail) {
    // Explicit/admin route assignment (REGISTER/DELETE/RESTORE/REREGISTER) initiates
    // a new logical epoch and tracks destination ACK through completion.
    return initiateRouteAssign(poleId,
                               0 /* allocate fresh epoch */,
                               true /* trackNotice */,
                               RouteAssignTrigger::STATE_TRANSITION,
                               0 /* immediate if pacer open */,
                               outDetail);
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
    std::vector<uint64_t> routeHops;
    const bool hasRoute = registry_.computeRouteTo(entry.poleId, routeHops) && !routeHops.empty();
    const uint8_t hopCount = hasRoute ? static_cast<uint8_t>(routeHops.size()) : entry.hopCount;
    entry.hopCount = hopCount;
    const bool trackNotice = entry.trackNotice || (hasRec && rec.pendingRouteAssignUnresolved);

    mesh::MeshPacket pkt;
    if (!buildRouteAssignPacket(entry.poleId, routeEpoch, pkt)) {
        xSemaphoreTake(cmdMutex_, portMAX_DELAY);
        pendingRouteAssigns_.reportBuildFailure(entry, now, true);
        const bool exhausted = (entry.attempts + 1 >= PendingRouteAssignQueue::kMaxAttempts);
        GatewayPoleRouteDiag& d = findOrAddPoleRouteDiagLocked(entry.poleId);
        std::snprintf(d.lastResult, sizeof(d.lastResult),
                      exhausted ? "BUILD_EXHAUSTED" : "BUILD_FAILED");
        xSemaphoreGive(cmdMutex_);
        if (exhausted) {
            registry_.setRouteAssignCooldown(
                entry.poleId, now + PendingRouteAssignQueue::kUnresolvedCooldownMs, true);
        }
        registry_.updateRouteAssignLifecycle(
            entry.poleId,
            RouteAssignStatus::BUILD_FAILED,
            routeEpoch,
            now,
            static_cast<uint8_t>(entry.attempts + 1),
            "BUILD_PACKET_FAILED",
            true,
            exhausted && trackNotice);
        if (exhausted && hasRec && trackNotice) {
            emitRouteAssignNotice(rec,
                                  RouteAssignStatus::BUILD_FAILED,
                                  static_cast<uint8_t>(rec.state),
                                  rec.parentId,
                                  hopCount,
                                  routeEpoch,
                                  "ROUTE_ASSIGN build failed after max retries");
        }
        return;
    }

    const bool ok = transmitPacket(pkt);
    const uint32_t txMs = millis();
    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
    GatewayPoleRouteDiag& d = findOrAddPoleRouteDiagLocked(entry.poleId);
    ++d.routeAssignTxCount;
    if (entry.attempts > 0 || entry.ackTimeouts > 0) {
        ++d.routeAssignRetryCount;
    }
    d.lastEpoch    = routeEpoch;
    d.lastHopCount = hopCount;
    std::snprintf(d.lastResult, sizeof(d.lastResult), ok ? "LOCAL_TX_OK" : "LOCAL_TX_FAIL");
    if (ok) {
        ++routeAssignSentCount_;
    }
    pendingRouteAssigns_.reportOutcome(entry, ok, txMs);
    if (ok) {
        const uint32_t ackWaitMs = PendingRouteAssignQueue::calculateAckWaitMs(hopCount);
        pendingRouteAssigns_.trackAwaitingAck(
            entry.poleId,
            routeEpoch,
            txMs,
            entry.ackTimeouts,
            ackWaitMs,
            hopCount,
            trackNotice,
            hasRec ? static_cast<uint8_t>(rec.state) : entry.expectedRegState,
            hasRec ? rec.parentId : entry.expectedParentId,
            bootSession_.sessionNonce);
    }
    xSemaphoreGive(cmdMutex_);
    Serial.printf("[Mesh] ROUTE_ASSIGN queued_tx: session=%s pole=%s ep=%lu attempt=%u ack_to=%u hops=%u result=%s\n",
                  bootSession_.sessionId,
                  mesh::formatNodeId(entry.poleId).c_str(),
                  static_cast<unsigned long>(routeEpoch),
                  static_cast<unsigned>(entry.attempts + 1),
                  static_cast<unsigned>(entry.ackTimeouts),
                  static_cast<unsigned>(hopCount),
                  ok ? "LOCAL_TX_OK" : "LOCAL_TX_FAIL");

    const bool exhausted = (!ok) && (entry.attempts + 1 >= PendingRouteAssignQueue::kMaxAttempts);
    if (exhausted) {
        registry_.setRouteAssignCooldown(
            entry.poleId, txMs + PendingRouteAssignQueue::kUnresolvedCooldownMs, true);
    }
    registry_.updateRouteAssignLifecycle(
        entry.poleId,
        ok ? RouteAssignStatus::LOCAL_TX_OK : RouteAssignStatus::LOCAL_TX_FAIL,
        routeEpoch,
        txMs,
        static_cast<uint8_t>(entry.attempts + 1),
        ok ? "NONE" : "LORA_TX_FAILED",
        true,
        exhausted && trackNotice);
    if (exhausted && hasRec && trackNotice) {
        emitRouteAssignNotice(rec,
                              RouteAssignStatus::LOCAL_TX_FAIL,
                              static_cast<uint8_t>(rec.state),
                              rec.parentId,
                              hopCount,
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
    const uint32_t retryBackoffMs = PendingRouteAssignQueue::calculateRetryBackoffMs(0, 1);
    pendingRouteAssigns_.pollAckTimeouts(nowMs, requeued, timedOut, retryBackoffMs);
    for (const auto& r : requeued) {
        GatewayPoleRouteDiag& d = findOrAddPoleRouteDiagLocked(r.poleId);
        ++d.routeAssignRetryCount;
        std::snprintf(d.lastResult, sizeof(d.lastResult), "ACK_TIMEOUT_REQUEUE");
    }
    for (const auto& t : timedOut) {
        GatewayPoleRouteDiag& d = findOrAddPoleRouteDiagLocked(t.poleId);
        ++d.timeoutCount;
        d.lastTimeoutMs = nowMs;
        std::snprintf(d.lastResult, sizeof(d.lastResult), "TIMED_OUT");
    }
    xSemaphoreGive(cmdMutex_);

    for (const auto& r : requeued) {
        registry_.updateRouteAssignLifecycle(
            r.poleId,
            RouteAssignStatus::QUEUED,
            r.routeEpoch,
            nowMs,
            r.ackTimeouts,
            "ROUTE_ASSIGN_ACK_RETRY",
            true,
            false);
    }
    for (const auto& t : timedOut) {
        PoleRecord rec;
        const bool hasRec = registry_.findCopy(t.poleId, rec);
        registry_.setRouteAssignCooldown(
            t.poleId, nowMs + PendingRouteAssignQueue::kUnresolvedCooldownMs, true);
        registry_.updateRouteAssignLifecycle(
            t.poleId,
            RouteAssignStatus::TIMED_OUT,
            t.routeEpoch,
            nowMs,
            static_cast<uint8_t>(t.ackTimeouts + 1),
            "DESTINATION_ROUTE_ASSIGN_ACK_TIMEOUT",
            true,
            true);
        if (hasRec && t.trackNotice) {
            emitRouteAssignNotice(rec,
                                  RouteAssignStatus::TIMED_OUT,
                                  static_cast<uint8_t>(rec.state),
                                  rec.parentId,
                                  t.hopCount,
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
        d.lastDestPoleId  = cmdRec.targetPoleId;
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
        if (countTxSuccess) {
            std::snprintf(d.lastFailureReason, sizeof(d.lastFailureReason), "NONE");
        } else {
            std::snprintf(d.lastFailureReason, sizeof(d.lastFailureReason), "%s", txResult);
        }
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
        Serial.printf("[Mesh] RELAY_CMD attempt: session=%s cmd=#%lu seq=%lu pole=%s attempt=%u/%u hops=%u pkt_id=%lu tx=OK timeout_ms=%lu retry_sched=WAIT_ACK\n",
                      bootSession_.sessionId,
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
    const uint32_t rxNowMs = millis();
    if (pkt.msgType == mesh::MeshMsgType::GATEWAY_BEACON ||
        pkt.msgType == mesh::MeshMsgType::POLE_BEACON) {
        return;
    }

    if (pkt.nextHopId != mesh::kGatewayNodeId && pkt.nextHopId != mesh::kBroadcastNodeId) {
        ++rxStats_.protocolRejectionCount;
        rxStats_.recordRejection("NEXT_HOP_NOT_GATEWAY", rxNowMs);
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::DISCOVERY_REPORT) {
        if (pkt.finalDestId != mesh::kGatewayNodeId) {
            ++rxStats_.protocolRejectionCount;
            ++rxStats_.discoveryRejectedCount;
            rxStats_.recordRejection("DISCOVERY_WRONG_DEST", rxNowMs);
            return;
        }
        mesh::DiscoveryReportPayload rpt;
        if (!mesh::decodeDiscoveryReport(pkt.payload, pkt.payloadLen, rpt)) {
            ++discoveryDecodeFailCount_;
            ++rxStats_.discoveryRejectedCount;
            rxStats_.recordRejection("DISCOVERY_PAYLOAD_DECODE_FAIL", rxNowMs);
            Serial.printf("[Mesh] Discovery decode failed from origin=%s len=%u (fail_cnt=%lu).\n",
                          mesh::formatNodeId(pkt.originId).c_str(),
                          static_cast<unsigned>(pkt.payloadLen),
                          static_cast<unsigned long>(discoveryDecodeFailCount_));
            return;
        }
        if (rpt.poleId != pkt.originId || rpt.poleId <= mesh::kGatewayNodeId) {
            ++discoveryDecodeFailCount_;
            ++rxStats_.protocolRejectionCount;
            ++rxStats_.discoveryRejectedCount;
            rxStats_.recordRejection("DISCOVERY_ORIGIN_MISMATCH", rxNowMs);
            Serial.printf("[Mesh] Discovery origin mismatch: pkt_origin=%s rpt_pole=%s (fail_cnt=%lu).\n",
                          mesh::formatNodeId(pkt.originId).c_str(),
                          mesh::formatNodeId(rpt.poleId).c_str(),
                          static_cast<unsigned long>(discoveryDecodeFailCount_));
            return;
        }
        ++rxStats_.discoveryRxCount;
        rxStats_.hasLastDiscovery    = true;
        rxStats_.lastDiscoveryPoleId = rpt.poleId;
        rxStats_.lastDiscoveryRssi   = static_cast<int16_t>(rxRssi);
        rxStats_.lastDiscoverySnrDb  = rxSnr;
        rxStats_.lastDiscoveryMs     = rxNowMs;
        if (rpt.hopCount == 1 && rpt.selectedParentId == mesh::kGatewayNodeId) {
            rpt.parentRssi = static_cast<int16_t>(rxRssi);
            long snrScaled = static_cast<long>(rxSnr * 4.0f);
            if (snrScaled < -128L) snrScaled = -128L;
            if (snrScaled > 127L) snrScaled = 127L;
            rpt.parentSnrX4 = static_cast<int8_t>(snrScaled);
        }

        PoleRecord beforeRec{};
        const bool existedBefore = registry_.findCopy(rpt.poleId, beforeRec);
        std::vector<uint64_t> routeBefore;
        const bool hadRouteBefore = existedBefore && registry_.computeRouteTo(rpt.poleId, routeBefore);

        const DiscoveryOutcome outcome = registry_.onDiscoveryReport(rpt, rxNowMs);
        if (outcome == DiscoveryOutcome::IGNORED_INVALID) {
            ++rxStats_.discoveryRejectedCount;
            ++rxStats_.registryUpdateFailCount;
            rxStats_.recordRejection("REGISTRY_IGNORED_INVALID", rxNowMs);
        } else {
            switch (outcome) {
                case DiscoveryOutcome::NEW_PENDING:
                    ++rxStats_.discoveryNewPendingCount;
                    ++registryNewPendingCount_;
                    break;
                case DiscoveryOutcome::UPDATED_PENDING:
                    ++rxStats_.discoveryUpdatedPendingCount;
                    break;
                case DiscoveryOutcome::UPDATED_ACTIVE:
                    ++rxStats_.discoveryUpdatedActiveCount;
                    break;
                case DiscoveryOutcome::REDETECTED_DELETED:
                    ++rxStats_.discoveryRedetectedDeletedCount;
                    break;
                default:
                    break;
            }
            ++rxStats_.discoveryAcceptedCount;
            if (registry_.lastPersistSucceeded()) {
                ++rxStats_.registryUpdateOkCount;
            } else {
                ++rxStats_.registryUpdateFailCount;
                rxStats_.recordRejection("REGISTRY_PERSIST_FAILED", rxNowMs);
            }
        }
        PoleRecord rec;
        const bool hasAfter = registry_.findCopy(rpt.poleId, rec);
        if (hasAfter) {
            if ((outcome == DiscoveryOutcome::NEW_PENDING ||
                 outcome == DiscoveryOutcome::UPDATED_PENDING) &&
                !rec.pendingNoticeDelivered && !rec.pendingNoticeQueued) {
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
        if (outcome != DiscoveryOutcome::IGNORED_INVALID && hasAfter) {
            std::vector<uint64_t> routeAfter;
            const bool hasRouteAfter = registry_.computeRouteTo(rpt.poleId, routeAfter);
            const uint32_t nowMs = millis();

            bool hasActiveTxn = false;
            if (cmdMutex_) {
                xSemaphoreTake(cmdMutex_, portMAX_DELAY);
                hasActiveTxn = pendingRouteAssigns_.hasActiveTransaction(rpt.poleId);
                xSemaphoreGive(cmdMutex_);
            }

            DiscoveryRouteAssignInput din{};
            din.outcome                    = outcome;
            din.existedBefore              = existedBefore;
            din.prevState                  = beforeRec.state;
            din.currState                  = rec.state;
            din.prevParentId               = beforeRec.parentId;
            din.currParentId               = rec.parentId;
            din.prevBackupParentId         = beforeRec.backupParentId;
            din.currBackupParentId         = rec.backupParentId;
            din.prevHopCount               = beforeRec.hopCount;
            din.currHopCount               = rec.hopCount;
            din.hadRouteBefore             = hadRouteBefore;
            din.routeBefore                = routeBefore;
            din.hasRouteAfter              = hasRouteAfter;
            din.routeAfter                 = routeAfter;
            din.routeInvalidOrLost         = !hasRouteAfter;
            din.prevRedetectedAfterDelete  = beforeRec.redetectedAfterDelete;
            din.currAssignStatus           = rec.routeAssignStatus;
            din.pendingRouteAssignUnresolved = rec.pendingRouteAssignUnresolved;
            din.savedRouteEpoch            = rec.routeEpoch;
            din.confirmedRegState          = rec.confirmedRegState;
            din.confirmedParentId          = rec.confirmedParentId;
            din.confirmedHopCount          = static_cast<uint8_t>(rec.confirmedRouteHops.size());
            din.confirmedRouteHops         = rec.confirmedRouteHops;
            din.hasActiveTxnInQueue        = hasActiveTxn;
            din.cooldownUntilMs            = rec.routeAssignRetryCooldownUntilMs;
            din.recoveryCycles             = rec.routeAssignRecoveryCycles;
            din.nowMs                      = nowMs;

            const DiscoveryRouteAssignDecision decision = evaluateDiscoveryRouteAssignDecision(din);
            if (decision.shouldInitiate) {
                if (decision.trigger == RouteAssignTrigger::UNRESOLVED_CONTROLLED_RETRY) {
                    ++routeAssignRecoveryCount_;
                }
                initiateRouteAssign(rpt.poleId,
                                    decision.allocateNewEpoch ? 0 : decision.reuseEpoch,
                                    decision.trackNotice,
                                    decision.trigger,
                                    220UL,
                                    nullptr);
            } else if (decision.enterRouteRecovery) {
                ++routeAssignRecoveryCount_;
                registry_.updateRouteAssignLifecycle(
                    rpt.poleId,
                    RouteAssignStatus::BUILD_FAILED,
                    rec.routeEpoch,
                    nowMs,
                    rec.routeAssignTxAttempts,
                    "ROUTE_LOST_OR_INVALID",
                    true,
                    false);
                if (cmdMutex_) {
                    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
                    pendingRouteAssigns_.remove(rpt.poleId);
                    GatewayPoleRouteDiag& d = findOrAddPoleRouteDiagLocked(rpt.poleId);
                    std::snprintf(d.lastTrigger, sizeof(d.lastTrigger), "%s",
                                  routeAssignTriggerToString(decision.trigger));
                    std::snprintf(d.lastResult, sizeof(d.lastResult), "RECOVERY_PENDING");
                    xSemaphoreGive(cmdMutex_);
                }
                Serial.printf("[Mesh] ROUTE_LOST_OR_INVALID: session=%s pole=%s state=%u (entering route recovery)\n",
                              bootSession_.sessionId,
                              mesh::formatNodeId(rpt.poleId).c_str(),
                              static_cast<unsigned>(rec.state));
            } else {
                ++routeAssignDuplicateSuppressedCount_;
                if (cmdMutex_) {
                    xSemaphoreTake(cmdMutex_, portMAX_DELAY);
                    GatewayPoleRouteDiag& d = findOrAddPoleRouteDiagLocked(rpt.poleId);
                    ++d.dupSuppressedCount;
                    std::snprintf(d.lastTrigger, sizeof(d.lastTrigger), "%s",
                                  routeAssignTriggerToString(decision.trigger));
                    xSemaphoreGive(cmdMutex_);
                }
            }
        }
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::ROUTE_ASSIGN_ACK &&
        pkt.finalDestId == mesh::kGatewayNodeId) {
        mesh::RouteAssignAckPayload ack;
        if (!mesh::decodeRouteAssignAck(pkt.payload, pkt.payloadLen, ack) ||
            ack.poleId != pkt.originId || ack.poleId <= mesh::kGatewayNodeId) {
            ++routeAssignAckMalformedCount_;
            ++rxStats_.protocolRejectionCount;
            rxStats_.recordRejection("ROUTE_ACK_MALFORMED", rxNowMs);
            Serial.printf("[Mesh] ROUTE_ASSIGN_ACK MALFORMED: session=%s origin=%s len=%u (rejected)\n",
                          bootSession_.sessionId,
                          mesh::formatNodeId(pkt.originId).c_str(),
                          static_cast<unsigned>(pkt.payloadLen));
            return;
        }
        ++routeAssignAckRxCount_;
        const uint32_t nowMs = millis();
        PoleRecord rec;
        const bool hasRec = registry_.findCopy(ack.poleId, rec);

        DeferredRouteAssignEntry confirmedEntry{};
        RouteAckConfirmResult confirmRes = RouteAckConfirmResult::NOT_FOUND;
        uint32_t expectedActiveEpoch = hasRec ? rec.routeEpoch : 0;
        if (cmdMutex_) {
            xSemaphoreTake(cmdMutex_, portMAX_DELAY);
            pendingRouteAssigns_.getActiveEpoch(ack.poleId, expectedActiveEpoch);
            confirmRes = pendingRouteAssigns_.confirmAckDetailed(ack.poleId, ack.routeEpoch, &confirmedEntry);
            GatewayPoleRouteDiag& d = findOrAddPoleRouteDiagLocked(ack.poleId);
            ++d.ackRxCount;
            d.lastAckEpoch = ack.routeEpoch;
            if (confirmRes == RouteAckConfirmResult::EPOCH_MISMATCH) {
                ++d.ackMismatchCount;
                std::snprintf(d.lastResult, sizeof(d.lastResult), "ACK_EPOCH_MISMATCH");
            }
            xSemaphoreGive(cmdMutex_);
        }

        if (confirmRes == RouteAckConfirmResult::EPOCH_MISMATCH) {
            if (ack.routeEpoch < expectedActiveEpoch) {
                ++routeAssignAckStaleCount_;
            }
            rxStats_.recordRejection("ROUTE_ACK_EPOCH_MISMATCH", rxNowMs);
            Serial.printf("[Mesh] ROUTE_ASSIGN_ACK EPOCH_MISMATCH: session=%s pole=%s rx_epoch=%lu expected=%lu (stale ACK ignored)\n",
                          bootSession_.sessionId,
                          mesh::formatNodeId(ack.poleId).c_str(),
                          static_cast<unsigned long>(ack.routeEpoch),
                          static_cast<unsigned long>(expectedActiveEpoch));
            return;
        }

        const bool applyOk = (ack.routeApplyOk != 0);
        if (confirmRes == RouteAckConfirmResult::NOT_FOUND) {
            const bool isBenignDuplicateConfirm =
                hasRec &&
                ack.routeEpoch != 0 &&
                ack.routeEpoch == rec.routeEpoch &&
                rec.routeAssignStatus == RouteAssignStatus::DESTINATION_CONFIRMED &&
                applyOk;

            if (isBenignDuplicateConfirm) {
                ++routeAssignAckDuplicateCount_;
                Serial.printf("[Mesh] ROUTE_ASSIGN_ACK duplicate confirm ignored: session=%s pole=%s epoch=%lu\n",
                              bootSession_.sessionId,
                              mesh::formatNodeId(ack.poleId).c_str(),
                              static_cast<unsigned long>(ack.routeEpoch));
                return;
            }
            const bool isStaleOrTimedOut =
                (ack.routeEpoch == 0) ||
                (hasRec && (ack.routeEpoch < rec.routeEpoch ||
                            rec.routeAssignStatus == RouteAssignStatus::TIMED_OUT));
            if (isStaleOrTimedOut) {
                ++routeAssignAckStaleCount_;
            } else {
                ++routeAssignAckMismatchExtraCount_;
            }
            if (cmdMutex_) {
                xSemaphoreTake(cmdMutex_, portMAX_DELAY);
                GatewayPoleRouteDiag& d = findOrAddPoleRouteDiagLocked(ack.poleId);
                ++d.ackMismatchCount;
                std::snprintf(d.lastResult, sizeof(d.lastResult),
                              isStaleOrTimedOut ? "ACK_STALE_OR_TIMEDOUT" : "ACK_MISMATCH");
                xSemaphoreGive(cmdMutex_);
            }
            Serial.printf("[Mesh] ROUTE_ASSIGN_ACK %s: session=%s pole=%s rx_epoch=%lu rec_epoch=%lu (no active txn; ignored)\n",
                          isStaleOrTimedOut ? "STALE_OR_TIMEDOUT" : "MISMATCH",
                          bootSession_.sessionId,
                          mesh::formatNodeId(ack.poleId).c_str(),
                          static_cast<unsigned long>(ack.routeEpoch),
                          static_cast<unsigned long>(hasRec ? rec.routeEpoch : 0));
            return;
        }

        if (applyOk &&
            confirmedEntry.expectedRegState != 0xFF &&
            ack.appliedRegState != confirmedEntry.expectedRegState) {
            ++routeAssignAckMismatchExtraCount_;
            ++rxStats_.protocolRejectionCount;
            rxStats_.recordRejection("ROUTE_ACK_STATE_MISMATCH", rxNowMs);
            if (cmdMutex_) {
                xSemaphoreTake(cmdMutex_, portMAX_DELAY);
                GatewayPoleRouteDiag& d = findOrAddPoleRouteDiagLocked(ack.poleId);
                ++d.ackMismatchCount;
                std::snprintf(d.lastResult, sizeof(d.lastResult), "ACK_STATE_MISMATCH");
                xSemaphoreGive(cmdMutex_);
            }
            Serial.printf("[Mesh] ROUTE_ASSIGN_ACK STATE_MISMATCH: session=%s pole=%s rx_state=%u expected_state=%u epoch=%lu (rejected)\n",
                          bootSession_.sessionId,
                          mesh::formatNodeId(ack.poleId).c_str(),
                          static_cast<unsigned>(ack.appliedRegState),
                          static_cast<unsigned>(confirmedEntry.expectedRegState),
                          static_cast<unsigned long>(ack.routeEpoch));
            return;
        }

        const bool isRereg = hasRec && (rec.routeAssignOrigin == PoleRouteOrigin::REREGISTER);
        const uint64_t confirmedParent =
            (hasRec && (rec.state == PoleRegState::DELETED || isRereg))
                ? rec.parentId
                : ack.appliedParentId;
        if (applyOk) {
            std::vector<uint64_t> routeHops;
            registry_.computeRouteTo(ack.poleId, routeHops);
            registry_.confirmRouteAssign(ack.poleId,
                                         ack.routeEpoch,
                                         nowMs,
                                         hasRec ? rec.routeAssignTxAttempts : 1,
                                         ack.appliedRegState,
                                         confirmedParent,
                                         routeHops,
                                         true);
            if (noticeMutex_) {
                xSemaphoreTake(noticeMutex_, portMAX_DELAY);
                noticeBuffer_.cancelRouteTimeoutsForPole(ack.poleId, ack.routeEpoch);
                xSemaphoreGive(noticeMutex_);
            }
            if (cmdMutex_) {
                xSemaphoreTake(cmdMutex_, portMAX_DELAY);
                GatewayPoleRouteDiag& d = findOrAddPoleRouteDiagLocked(ack.poleId);
                std::snprintf(d.lastResult, sizeof(d.lastResult), "CONFIRMED");
                xSemaphoreGive(cmdMutex_);
            }
        } else {
            registry_.setRouteAssignCooldown(
                ack.poleId, nowMs + PendingRouteAssignQueue::kUnresolvedCooldownMs, true);
            registry_.updateRouteAssignLifecycle(
                ack.poleId,
                RouteAssignStatus::BUILD_FAILED,
                ack.routeEpoch,
                nowMs,
                hasRec ? rec.routeAssignTxAttempts : 1,
                "POLE_REJECTED_ROUTE_ASSIGN",
                true,
                true);
            if (cmdMutex_) {
                xSemaphoreTake(cmdMutex_, portMAX_DELAY);
                GatewayPoleRouteDiag& d = findOrAddPoleRouteDiagLocked(ack.poleId);
                std::snprintf(d.lastResult, sizeof(d.lastResult), "REJECTED");
                xSemaphoreGive(cmdMutex_);
            }
        }

        Serial.printf("[Mesh] ROUTE_ASSIGN_ACK rx: session=%s pole=%s state=%u parent=%s hops=%u epoch=%lu apply=%s\n",
                      bootSession_.sessionId,
                      mesh::formatNodeId(ack.poleId).c_str(),
                      static_cast<unsigned>(ack.appliedRegState),
                      mesh::formatNodeId(ack.appliedParentId).c_str(),
                      static_cast<unsigned>(ack.hopCount),
                      static_cast<unsigned long>(ack.routeEpoch),
                      applyOk ? "CONFIRMED" : "REJECTED");
        const bool shouldNotify =
            hasRec && (confirmRes == RouteAckConfirmResult::CONFIRMED && confirmedEntry.trackNotice);
        if (shouldNotify) {
            PoleRecord noticeRec = rec;
            noticeRec.parentId = confirmedParent;
            if (isRereg) {
                noticeRec.routeAssignOrigin = PoleRouteOrigin::REREGISTER;
            }
            emitRouteAssignNotice(noticeRec,
                                  applyOk ? RouteAssignStatus::DESTINATION_CONFIRMED : RouteAssignStatus::BUILD_FAILED,
                                  ack.appliedRegState,
                                  confirmedParent,
                                  ack.hopCount,
                                  ack.routeEpoch,
                                  applyOk ? "CONFIRMED: Destination Pole acknowledged route/state assignment"
                                          : "REJECTED: Destination Pole rejected route/state payload");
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
            ++authFailCount_;
            ++rxStats_.protocolRejectionCount;
            rxStats_.recordRejection("RELAY_ACK_INVALID_ENVELOPE", rxNowMs);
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
            ++authFailCount_;
            rxStats_.recordRejection("RELAY_ACK_AUTH_FAILED", rxNowMs);
            const char* reason = codec_.isKeyConfigured()
                ? "AES_GCM_AUTH_FAILED"
                : (!configStore_.get().hasMeshKey()
                       ? (configStore_.get().hasCorruptMeshKey ? "CORRUPT_KEY_IN_NVS" : "KEY_MISSING")
                       : security::NonceManager::statusToString(codec_.nonceStatus()));
            xSemaphoreTake(cmdMutex_, portMAX_DELAY);
            GatewayPoleCmdDiag& d = findOrAddPoleDiagLocked(pkt.originId);
            d.lastDestPoleId = pkt.originId;
            ++d.ackAuthFailCount;
            std::snprintf(d.lastAckAuth, sizeof(d.lastAckAuth), "%s", reason);
            std::snprintf(d.lastAckMatch, sizeof(d.lastAckMatch), "N/A");
            std::snprintf(d.lastFinalResult, sizeof(d.lastFinalResult), "AUTH_REJECTED");
            std::snprintf(d.lastFailureReason, sizeof(d.lastFailureReason), "%s", reason);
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
            ++authFailCount_;
            ++rxStats_.protocolRejectionCount;
            rxStats_.recordRejection("RELAY_ACK_POLE_MISMATCH", rxNowMs);
            xSemaphoreTake(cmdMutex_, portMAX_DELAY);
            GatewayPoleCmdDiag& d = findOrAddPoleDiagLocked(pkt.originId);
            d.lastDestPoleId = pkt.originId;
            ++d.ackAuthFailCount;
            std::snprintf(d.lastAckAuth, sizeof(d.lastAckAuth), "OK");
            std::snprintf(d.lastAckMatch, sizeof(d.lastAckMatch), "POLE_ID_MISMATCH");
            std::snprintf(d.lastFinalResult, sizeof(d.lastFinalResult), "REJECTED_POLE_MISMATCH");
            std::snprintf(d.lastFailureReason, sizeof(d.lastFailureReason), "POLE_ID_MISMATCH");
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
        d.lastDestPoleId = ack.poleId;
        std::snprintf(d.lastAckAuth, sizeof(d.lastAckAuth), "OK");
        if (matched) {
            ++d.ackRxCount;
            d.lastRelayState   = ack.actualRelayState;
            d.lastGpioReadback = ack.gpioReadback;
            std::snprintf(d.lastAckMatch, sizeof(d.lastAckMatch), "MATCHED");
            const char* finalTag = (updated.status == CommandStatus::CONFIRMED_ON)
                ? "CONFIRMED_ON"
                : ((updated.status == CommandStatus::CONFIRMED_OFF)
                       ? "CONFIRMED_OFF"
                       : ((static_cast<security::AckExecStatus>(ack.execStatus) == security::AckExecStatus::OK)
                              ? "FAILED"
                              : execName));
            std::snprintf(d.lastFinalResult, sizeof(d.lastFinalResult), "%s", finalTag);
            std::snprintf(d.lastRetrySched, sizeof(d.lastRetrySched), "CANCELLED_ACKED");
            if (updated.status == CommandStatus::CONFIRMED_ON ||
                updated.status == CommandStatus::CONFIRMED_OFF) {
                std::snprintf(d.lastFailureReason, sizeof(d.lastFailureReason), "NONE");
            } else if (static_cast<security::AckExecStatus>(ack.execStatus) == security::AckExecStatus::OK) {
                const uint8_t expectedGpio = (updated.action != 0) ? 1U : 0U;
                std::snprintf(d.lastFailureReason,
                              sizeof(d.lastFailureReason),
                              "%s",
                              (ack.gpioReadback != expectedGpio) ? "GPIO26_READBACK_MISMATCH" : "RELAY_STATE_MISMATCH");
            } else {
                std::snprintf(d.lastFailureReason, sizeof(d.lastFailureReason), "%s", execName);
            }
        } else {
            ++d.ackUnmatchedCount;
        }
        xSemaphoreGive(cmdMutex_);

        if (matched) {
            const char* finalTag = (updated.status == CommandStatus::CONFIRMED_ON)
                ? "CONFIRMED_ON"
                : ((updated.status == CommandStatus::CONFIRMED_OFF)
                       ? "CONFIRMED_OFF"
                       : ((static_cast<security::AckExecStatus>(ack.execStatus) == security::AckExecStatus::OK)
                              ? "FAILED"
                              : execName));
            Serial.printf("[Mesh] RELAY_ACK rx=1 session=%s pole=%s origin=%s pkt_id=%lu cmd=#%lu seq=%lu hops=%u auth=OK pole_match=OK cmd_match=OK seq_match=OK exec=%s relay=%u readback=%u result=%s\n",
                          bootSession_.sessionId,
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
            // Any valid authenticated and matched RELAY_ACK proves the Pole is live and
            // communicating, even if the relay execution result itself was FAILED.
            uint32_t epochNow = 0;
            isGatewayTimeValid(epochNow);
            bool emitRecovery = false;
            HealthAlertEvent recEv{};
            registry_.onVerifiedCommunication(
                ack.poleId, millis(), epochNow, offlineMonitor_, emitRecovery, recEv);
            if (emitRecovery) {
                emitRecoveryAlertNotice(recEv);
            }

            if (updated.status == CommandStatus::CONFIRMED_ON ||
                updated.status == CommandStatus::CONFIRMED_OFF) {
                registry_.updateRelayFeedback(ack.poleId, ack.seq, ack.actualRelayState);
            } else if (static_cast<security::AckExecStatus>(ack.execStatus) ==
                           security::AckExecStatus::REJECTED_STALE_SEQ &&
                       ack.lastExecSeq > 0) {
                registry_.recordDispatchedCmdSeq(ack.poleId, ack.lastExecSeq);
            } else if (static_cast<security::AckExecStatus>(ack.execStatus) ==
                           security::AckExecStatus::RELAY_UNCONFIGURED ||
                       static_cast<security::AckExecStatus>(ack.execStatus) ==
                           security::AckExecStatus::GPIO_READBACK_MISMATCH ||
                       static_cast<security::AckExecStatus>(ack.execStatus) ==
                           security::AckExecStatus::INVALID_GPIO) {
                registry_.recordRelayExecutionFailure(ack.poleId, ack.seq, ack.execStatus);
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
            n.requestedAction  = (updated.action != 0) ? 1 : 0;
            n.execStatus       = ack.execStatus;
            std::snprintf(n.detail, sizeof(n.detail), "%s", updated.detail.c_str());
            if (!enqueueNotice(n)) {
                Serial.printf("[Mesh] ERROR: noticeBuffer FULL; dropped CMD_ACK_RESULT cmd=#%lu pole=%s\n",
                              static_cast<unsigned long>(n.commandId),
                              mesh::formatNodeId(n.poleId).c_str());
            }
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
            du.lastDestPoleId = ack.poleId;
            std::snprintf(du.lastAckMatch, sizeof(du.lastAckMatch), "%s", reasonStr);
            std::snprintf(du.lastFinalResult, sizeof(du.lastFinalResult), "UNMATCHED");
            std::snprintf(du.lastFailureReason, sizeof(du.lastFailureReason), "%s", reasonStr);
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
            emitRecoveryAlertNotice(recEv);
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
            ++authFailCount_;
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
            ++authFailCount_;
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
        return;
    }

    ++rxStats_.protocolRejectionCount;
    rxStats_.recordRejection("UNHANDLED_MSG_TYPE_OR_DEST", rxNowMs);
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
        d.lastDestPoleId   = t.targetPoleId;
        d.lastRelayState   = static_cast<uint8_t>(security::RelayOutputState::UNKNOWN);
        d.lastGpioReadback = 0xFF;
        ++d.cmdTimeoutCount;
        std::snprintf(d.lastRetrySched, sizeof(d.lastRetrySched), "EXHAUSTED_TIMEOUT");
        std::snprintf(d.lastFinalResult, sizeof(d.lastFinalResult), "TIMEOUT");
        std::snprintf(d.lastFailureReason, sizeof(d.lastFailureReason), "%s",
                      t.detail.empty() ? "ACK_TIMEOUT" : t.detail.c_str());
        xSemaphoreGive(cmdMutex_);
        Serial.printf("[Mesh] RELAY_CMD retry_sched=EXHAUSTED_TIMEOUT: session=%s cmd=#%lu seq=%lu pole=%s attempts=%u/%u hops=%u result=TIMEOUT\n",
                      bootSession_.sessionId,
                      static_cast<unsigned long>(t.commandId),
                      static_cast<unsigned long>(t.seq),
                      mesh::formatNodeId(t.targetPoleId).c_str(),
                      static_cast<unsigned>(t.attemptCount),
                      static_cast<unsigned>(t.maxAttempts),
                      static_cast<unsigned>(t.hopCount));
        registry_.recordRelayCommandTimeout(t.targetPoleId, t.seq);
        MeshAdminNotice n;
        n.type             = MeshNoticeType::CMD_TIMEOUT_RESULT;
        n.poleId           = t.targetPoleId;
        n.commandId        = t.commandId;
        n.seq              = t.seq;
        n.cmdStatus        = t.status;
        n.actualRelayState = static_cast<uint8_t>(security::RelayOutputState::UNKNOWN);
        n.gpioReadback     = 0xFF;
        n.requestedAction  = (t.action != 0) ? 1 : 0;
        n.execStatus       = 0xFF;
        std::snprintf(n.detail, sizeof(n.detail), "%s", t.detail.c_str());
        if (!enqueueNotice(n)) {
            Serial.printf("[Mesh] ERROR: noticeBuffer FULL; dropped CMD_TIMEOUT_RESULT cmd=#%lu pole=%s\n",
                          static_cast<unsigned long>(n.commandId),
                          mesh::formatNodeId(n.poleId).c_str());
        }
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
    for (size_t rxIter = 0; rxIter < kMaxRxFramesPerPoll; ++rxIter) {
        if (!radio_.receiveFrame(frame)) {
            const auto outcome = radio_.lastPollOutcome();
            if (outcome == lora::Sx1278PollOutcome::CRC_ERROR_IRQ ||
                outcome == lora::Sx1278PollOutcome::TRUNCATED_FIFO_READ ||
                outcome == lora::Sx1278PollOutcome::ZERO_BYTE_PACKET ||
                outcome == lora::Sx1278PollOutcome::SPI_VERSION_MISMATCH) {
                rxStats_.recordRejection(lora::sx1278PollOutcomeToString(outcome), millis());
                if (outcome == lora::Sx1278PollOutcome::SPI_VERSION_MISMATCH) {
                    break;
                }
                continue;
            }
            break;
        }
        hasLastRxPacket_ = true;
        mesh::MeshPacket pkt;
        const GatewayRawDecodeOutcome decOut =
            decodeAndValidateGatewayFrame(frame.data, frame.len, frame.rssi, frame.snr, millis(), dedup_, rxStats_, pkt);
        if (decOut == GatewayRawDecodeOutcome::DECODE_OK) {
            ++rxCount_;
            handleIncomingPacket(pkt, frame.rssi, frame.snr);
        } else if (decOut == GatewayRawDecodeOutcome::DECODE_FAILED) {
            const uint32_t decFailMs = millis();
            if (lastRxDecodeFailLogMs_ == 0 || (decFailMs - lastRxDecodeFailLogMs_ >= 5000UL)) {
                lastRxDecodeFailLogMs_ = decFailMs;
                Serial.printf("[Mesh] WARNING: RX frame decode failed reason=%s bytes=%lu rssi=%d snr=%.2f total_fail=%lu.\n",
                              rxStats_.lastRejectionReason,
                              static_cast<unsigned long>(frame.len),
                              frame.rssi,
                              static_cast<double>(frame.snr),
                              static_cast<unsigned long>(rxStats_.packetDecodeFailCount));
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
