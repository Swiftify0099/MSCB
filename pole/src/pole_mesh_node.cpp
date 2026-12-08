#include "pole_mesh_node.h"

#include <cmath>
#include <cstdio>

namespace mscb {
namespace pole {

#if __cplusplus < 201703L
constexpr size_t  PoleMeshNode::kMaxTrackedChildren;
constexpr size_t  PoleMeshNode::kMaxTxQueueSize;
constexpr size_t  PoleMeshNode::kMaxPendingRelayAckQueue;
constexpr uint8_t PoleMeshNode::kMaxPendingRelayAckRetries;
constexpr size_t   PoleMeshNode::kMaxPendingRouteAckQueue;
constexpr uint8_t  PoleMeshNode::kMaxPendingRouteAckRetries;
constexpr uint8_t  PoleMeshNode::kMaxConsecutiveHighPrioTx;
constexpr uint8_t  PoleMeshNode::kMaxHeartbeatTxRetries;
constexpr uint32_t PoleMeshNode::kHeartbeatTxRetryBaseMs;
#endif

PoleMeshNode::PoleMeshNode(uint64_t selfId, PoleMeshConfig cfg)
    : selfId_(selfId), cfg_(cfg) {}

void PoleMeshNode::setBootEpoch(uint32_t bootEpoch) {
    // Keep packetId namespace disjoint across Pole reboots so live Parents do
    // not drop post-reboot packets as duplicates in PacketDeduplicator.
    nextPacketId_ = mesh::seedPacketIdForBootEpoch(bootEpoch);
}

void PoleMeshNode::setNonceStore(security::INonceStore* store) {
    codec_.setNonceStore(store);
}

bool PoleMeshNode::provisionNewMeshKeyHex(const std::string& hexKey,
                                          uint32_t bootEpoch,
                                          const std::string& previousHexKey) {
    const std::string fp = security::computeKeyFingerprintFromHex(hexKey);
    if (fp != "NONE") {
        keySupplied_            = true;
        suppliedKeyFingerprint_ = fp;
    }
    if (!codec_.provisionNewKeyHex(hexKey, selfId_, previousHexKey)) {
        if (codec_.hasRawKey()) {
            keySupplied_            = true;
            suppliedKeyFingerprint_ = codec_.keyFingerprint();
        }
        return false;
    }
    keySupplied_            = true;
    suppliedKeyFingerprint_ = codec_.keyFingerprint();
    setBootEpoch(bootEpoch);
    return true;
}

bool PoleMeshNode::setSecurityKeyHex(const std::string& hexKey, uint32_t bootEpoch) {
    const std::string fp = security::computeKeyFingerprintFromHex(hexKey);
    if (fp != "NONE") {
        keySupplied_            = true;
        suppliedKeyFingerprint_ = fp;
    } else {
        keySupplied_            = false;
        suppliedKeyFingerprint_ = "NONE";
    }
    if (!codec_.activateExistingKeyHex(hexKey, selfId_)) {
        return false;
    }
    setBootEpoch(bootEpoch);
    return true;
}

void PoleMeshNode::clearSecurityState() {
    codec_.clearKey();
    keySupplied_            = false;
    suppliedKeyFingerprint_ = "NONE";
}

std::string PoleMeshNode::meshKeyFingerprint() const {
    if (codec_.hasRawKey()) {
        return codec_.keyFingerprint();
    }
    return keySupplied_ ? suppliedKeyFingerprint_ : "NONE";
}

void PoleMeshNode::restorePersistedState(mesh::RegStateWire regState,
                                         uint32_t lastSeq,
                                         int8_t persistedDesiredRelayOn,
                                         const PoleSchedule& sched,
                                         uint32_t persistedHighestProcessedSeq) {
    bootRelayRestoreAttempted_ = false;
    bootRelayRestoreFailed_    = false;
    bootRelayRestoreReason_    = "NONE";
    regState_            = regState;
    lastExecutedSeq_     = lastSeq;
    highestProcessedSeq_ = (persistedHighestProcessedSeq > lastSeq) ? persistedHighestProcessedSeq : lastSeq;
    scheduler_.setSchedule(sched);

    if (persistedDesiredRelayOn == 0 || persistedDesiredRelayOn == 1) {
        bootRelayRestoreAttempted_ = true;
        const RelayApplyResult res = relay_.applyCommand(persistedDesiredRelayOn == 1);
        if (res.execStatus == security::AckExecStatus::OK) {
            desiredRelayOn_ = persistedDesiredRelayOn;
        } else {
            desiredRelayOn_         = -1;
            bootRelayRestoreFailed_ = true;
            if (res.execStatus == security::AckExecStatus::GPIO_READBACK_MISMATCH) {
                bootRelayRestoreReason_ = "GPIO_READBACK_MISMATCH";
            } else if (res.execStatus == security::AckExecStatus::RELAY_UNCONFIGURED) {
                bootRelayRestoreReason_ = "RELAY_UNCONFIGURED";
            } else {
                bootRelayRestoreReason_ = "INVALID_GPIO";
            }
        }
    } else {
        desiredRelayOn_ = persistedDesiredRelayOn;
    }
}

void PoleMeshNode::setOtaSessionStore(IPoleOtaSessionStore* store) {
    otaSessionStore_ = store;
}

void PoleMeshNode::setOtaBootValidator(ota::OtaBootValidator* validator) {
    bootValidator_ = validator;
}

void PoleMeshNode::setPendingOtaTargetPartition(uint32_t targetPartitionAddr) {
    otaPendingTargetPartition_ = targetPartitionAddr;
}

void PoleMeshNode::setPendingOtaVerifySession(uint32_t sessionId) {
    otaPendingVerifySession_   = sessionId;
    otaVerifyTxAttempted_      = false;
    otaLastVerifyTxMs_         = 0;
    otaVerifyConfirmed_        = false;
    otaNeedsNvsClear_          = false;
    otaNvsClearRetryAttempted_ = false;
    otaLastNvsClearAttemptMs_  = 0;
}

void PoleMeshNode::setRolledBackOtaSession(uint32_t sessionId) {
    otaRolledBackSession_   = sessionId;
    otaRollbackNoticeCount_ = 0;
    otaLastRollbackTxMs_    = 0;
    if (sessionId != 0) {
        otaPendingVerifySession_ = 0;
    }
}

bool PoleMeshNode::isOtaBootAllowedToVerify() const {
    if (!bootValidator_) {
        return true;
    }
    if (bootValidator_->isRolledBackRecovery()) {
        return false;
    }
    return bootValidator_->canSendInstalledVerified();
}

bool PoleMeshNode::consumeOtaPersistFailure() {
    const bool failed = otaVerifyPersistFailed_;
    otaVerifyPersistFailed_ = false;
    return failed;
}

void PoleMeshNode::cancelPendingOtaReboot() {
    otaRebootPending_ = false;
}

void PoleMeshNode::clearPendingOtaVerify() {
    otaPendingVerifySession_   = 0;
    otaVerifyTxAttempted_      = false;
    otaLastVerifyTxMs_         = 0;
    otaVerifyConfirmed_        = false;
    otaNeedsNvsClear_          = false;
    otaNvsClearRetryAttempted_ = false;
    otaLastNvsClearAttemptMs_  = 0;
}

uint32_t PoleMeshNode::currentLocalEpochSec(uint32_t nowMs) const {
    if (!timeValid_) {
        return 0;
    }
    const uint32_t elapsedSec = (nowMs >= syncedAtMs_) ? ((nowMs - syncedAtMs_) / 1000UL) : 0;
    return syncedEpochSec_ + elapsedSec;
}

bool PoleMeshNode::popTxPacket(mesh::MeshPacket& outPkt) {
    if (txQueue_.empty()) {
        return false;
    }

    size_t highIdx = txQueue_.size();
    size_t lowIdx  = txQueue_.size();
    for (size_t i = 0; i < txQueue_.size(); ++i) {
        if (txQueue_[i].highPriority) {
            if (highIdx == txQueue_.size()) {
                highIdx = i;
            }
        } else if (lowIdx == txQueue_.size()) {
            lowIdx = i;
        }
        if (highIdx < txQueue_.size() && lowIdx < txQueue_.size()) {
            break;
        }
    }

    size_t chosenIdx = 0;
    if (highIdx < txQueue_.size() &&
        (lowIdx == txQueue_.size() || consecutiveHighPrioPops_ < kMaxConsecutiveHighPrioTx)) {
        chosenIdx = highIdx;
        ++consecutiveHighPrioPops_;
    } else if (lowIdx < txQueue_.size()) {
        chosenIdx = lowIdx;
        consecutiveHighPrioPops_ = 0;
    } else {
        chosenIdx = 0;
        consecutiveHighPrioPops_ = 0;
    }

    const TxQueueItem item = txQueue_[chosenIdx];
    txQueue_.erase(txQueue_.begin() + static_cast<ptrdiff_t>(chosenIdx));
    outPkt = item.pkt;
    if (outPkt.msgType == mesh::MeshMsgType::RELAY_ACK) {
        recordPoppedAckRetryCount(outPkt.originId, outPkt.packetId, item.ackRetryCount);
    } else if (outPkt.msgType == mesh::MeshMsgType::ROUTE_ASSIGN_ACK) {
        recordPoppedRouteAckRetryCount(outPkt.originId, outPkt.packetId, item.ackRetryCount);
    }
    return true;
}

void PoleMeshNode::recordPoppedAckRetryCount(uint64_t originId, uint32_t packetId, uint8_t retryCount) {
    recentPoppedAckRetries_[poppedAckWriteIdx_] = PoppedAckRetryEntry{originId, packetId, retryCount, true};
    poppedAckWriteIdx_ = (poppedAckWriteIdx_ + 1) % (sizeof(recentPoppedAckRetries_) / sizeof(recentPoppedAckRetries_[0]));
}

uint8_t PoleMeshNode::consumePoppedAckRetryCount(uint64_t originId, uint32_t packetId) {
    constexpr size_t kSlots = sizeof(recentPoppedAckRetries_) / sizeof(recentPoppedAckRetries_[0]);
    for (size_t i = 0; i < kSlots; ++i) {
        if (recentPoppedAckRetries_[i].valid &&
            recentPoppedAckRetries_[i].originId == originId &&
            recentPoppedAckRetries_[i].packetId == packetId) {
            const uint8_t rc = recentPoppedAckRetries_[i].retryCount;
            recentPoppedAckRetries_[i].valid = false;
            return rc;
        }
    }
    return 0;
}

void PoleMeshNode::recordPoppedRouteAckRetryCount(uint64_t originId, uint32_t packetId, uint8_t retryCount) {
    recentPoppedRouteAckRetries_[poppedRouteAckWriteIdx_] =
        PoppedAckRetryEntry{originId, packetId, retryCount, true};
    poppedRouteAckWriteIdx_ =
        (poppedRouteAckWriteIdx_ + 1) %
        (sizeof(recentPoppedRouteAckRetries_) / sizeof(recentPoppedRouteAckRetries_[0]));
}

uint8_t PoleMeshNode::consumePoppedRouteAckRetryCount(uint64_t originId, uint32_t packetId) {
    constexpr size_t kSlots =
        sizeof(recentPoppedRouteAckRetries_) / sizeof(recentPoppedRouteAckRetries_[0]);
    for (size_t i = 0; i < kSlots; ++i) {
        if (recentPoppedRouteAckRetries_[i].valid &&
            recentPoppedRouteAckRetries_[i].originId == originId &&
            recentPoppedRouteAckRetries_[i].packetId == packetId) {
            const uint8_t rc = recentPoppedRouteAckRetries_[i].retryCount;
            recentPoppedRouteAckRetries_[i].valid = false;
            return rc;
        }
    }
    return 0;
}

void PoleMeshNode::emitDiag(PoleDiagEvent ev,
                            uint64_t primaryParentId,
                            uint64_t backupParentId,
                            uint8_t hopCount,
                            int16_t rssi,
                            uint8_t regState) {
    if (diagCb_) {
        diagCb_(ev, primaryParentId, backupParentId, hopCount, rssi, regState, diagCtx_);
    }
}

void PoleMeshNode::emitRelayDiag() {
    if (relayDiagCb_) {
        relayDiagCb_(lastRelayCmdDiag_, relayDiagCtx_);
    }
}

void PoleMeshNode::evaluateParents(uint32_t nowMs) {
    const bool prevHasParent = selection_.hasParent;
    const uint64_t prevParent = selection_.primaryParentId;
    const uint8_t prevHopCount = selection_.hopCount;
    const auto nextSel = neighbors_.selectParents(prevParent, nowMs, cfg_.neighborTimeoutMs);
    const bool parentChanged = (nextSel.hasParent != prevHasParent) ||
                               (nextSel.primaryParentId != prevParent);
    selection_ = nextSel;
    const uint32_t effectiveStaggerMs =
        (cfg_.txStaggerMs > 2500UL) ? 2500UL : cfg_.txStaggerMs;
    if (!prevHasParent && selection_.hasParent) {
        discoveryPending_       = true;
        discoveryRetryPending_  = false;
        discoveryRetryAttempts_ = 0;
        discoveryNextRetryAtMs_ = 0;
        if (effectiveStaggerMs > 0) {
            if (!hasDiscoveryWindowGate_) {
                hasDiscoveryWindowGate_ = true;
                discoveryNotBeforeMs_   = nowMs + effectiveStaggerMs;
            }
            // Keep initial POLE_BEACON, HEARTBEAT, and TIME_SYNC_REQ cleanly after the
            // DISCOVERY_REPORT + Gateway ROUTE_ASSIGN response window (~1.2-2.4s) so
            // half-duplex Pole transmissions do not collide with initial ROUTE_ASSIGN.
            if (lastBeaconMs_ == 0 && !hasBeaconWindowGate_) {
                hasBeaconWindowGate_ = true;
                beaconNotBeforeMs_   = nowMs + effectiveStaggerMs + 1200UL;
            }
            if (lastHeartbeatMs_ == 0 && !hasHeartbeatWindowGate_) {
                hasHeartbeatWindowGate_ = true;
                heartbeatNotBeforeMs_   = nowMs + effectiveStaggerMs + 1800UL;
            }
            if (lastTimeSyncReqMs_ == 0 && !hasTimeSyncWindowGate_) {
                hasTimeSyncWindowGate_ = true;
                timeSyncNotBeforeMs_   = nowMs + effectiveStaggerMs + 2400UL;
            }
        }
        emitDiag(PoleDiagEvent::PARENT_SELECTED,
                 selection_.primaryParentId,
                 selection_.backupParentId,
                 selection_.hopCount,
                 selection_.primaryRssi,
                 static_cast<uint8_t>(regState_));
    } else if (prevHasParent && !selection_.hasParent) {
        ++parentLossCount_;
        emitDiag(PoleDiagEvent::PARENT_LOST,
                 prevParent,
                 0,
                 0xFF,
                 -127,
                 static_cast<uint8_t>(regState_));
    } else if (prevHasParent && selection_.hasParent && selection_.primaryParentId != prevParent) {
        ++parentChangeCount_;
        discoveryPending_       = true;
        discoveryRetryAttempts_ = 0;
        discoveryNextRetryAtMs_ = 0;
        if (effectiveStaggerMs > 0 && !hasDiscoveryWindowGate_) {
            hasDiscoveryWindowGate_ = true;
            discoveryNotBeforeMs_   = nowMs + effectiveStaggerMs;
        }
        emitDiag(PoleDiagEvent::PARENT_CHANGED,
                 selection_.primaryParentId,
                 selection_.backupParentId,
                 selection_.hopCount,
                 selection_.primaryRssi,
                 static_cast<uint8_t>(regState_));
    } else if ((parentChanged || selection_.hopCount != prevHopCount) && selection_.hasParent) {
        discoveryPending_ = true;
        if (effectiveStaggerMs > 0 && !hasDiscoveryWindowGate_) {
            hasDiscoveryWindowGate_ = true;
            discoveryNotBeforeMs_   = nowMs + effectiveStaggerMs;
        }
    }
}

void PoleMeshNode::enqueueBeacon() {
    if (regState_ != mesh::RegStateWire::ACTIVE ||
        !selection_.hasParent ||
        selection_.hopCount >= mesh::kMaxMeshHops) {
        return;
    }
    mesh::PoleBeaconPayload bp;
    bp.parentId  = selection_.primaryParentId;
    bp.hopCount  = selection_.hopCount;
    bp.pathScore = selection_.primaryPathScore;
    bp.regState  = static_cast<uint8_t>(regState_);

    mesh::MeshPacket pkt;
    pkt.msgType     = mesh::MeshMsgType::POLE_BEACON;
    pkt.originId    = selfId_;
    pkt.finalDestId = mesh::kBroadcastNodeId;
    pkt.prevHopId   = selfId_;
    pkt.nextHopId   = mesh::kBroadcastNodeId;
    pkt.packetId    = nextPacketId_++;
    pkt.hopCount    = 0;
    pkt.maxHops     = 1;

    if (mesh::encodePoleBeacon(bp, pkt.payload, sizeof(pkt.payload), pkt.payloadLen)) {
        enqueueTx(pkt, false);
    }
}

void PoleMeshNode::enqueueDiscoveryReport(uint32_t nowMs) {
    if (!selection_.hasParent || selection_.primaryParentId == 0) {
        return;
    }
    mesh::DiscoveryReportPayload rpt;
    rpt.poleId           = selfId_;
    rpt.selectedParentId = selection_.primaryParentId;
    rpt.backupParentId   = selection_.backupParentId;
    rpt.hopCount         = selection_.hopCount;
    rpt.parentRssi       = selection_.primaryRssi;
    rpt.parentSnrX4      = selection_.primarySnrX4;
    rpt.parentLinkScore  = selection_.primaryLinkScore;
    rpt.pathScore        = selection_.primaryPathScore;

    const auto* gw = neighbors_.find(mesh::kGatewayNodeId);
    if (gw && (nowMs - gw->lastHeardMs) <= cfg_.neighborTimeoutMs) {
        rpt.directGwRssi  = gw->rssi;
        rpt.directGwSnrX4 = gw->snrX4;
        rpt.directGwScore = gw->linkScore;
    } else {
        rpt.directGwRssi  = -32768;
        rpt.directGwSnrX4 = 0;
        rpt.directGwScore = 0;
    }

    rpt.candidateCount = static_cast<uint8_t>(
        neighbors_.copySortedCandidates(rpt.candidates,
                                        mesh::kMaxCandidatesInRpt,
                                        nowMs,
                                        cfg_.neighborTimeoutMs));

    mesh::MeshPacket pkt;
    pkt.msgType     = mesh::MeshMsgType::DISCOVERY_REPORT;
    pkt.originId    = selfId_;
    pkt.finalDestId = mesh::kGatewayNodeId;
    pkt.prevHopId   = selfId_;
    pkt.nextHopId   = selection_.primaryParentId;
    pkt.packetId    = nextPacketId_++;
    pkt.hopCount    = 0;
    pkt.maxHops     = mesh::kMaxMeshHops;

    if (mesh::encodeDiscoveryReport(rpt, pkt.payload, sizeof(pkt.payload), pkt.payloadLen)) {
        const bool wasRetry = discoveryRetryPending_ || !lastDiscoveryTxOk_;
        if (enqueueTx(pkt, discoveryPending_)) {
            discoveryPending_       = false;
            discoveryRetryPending_  = false;
            discoveryNextRetryAtMs_ = 0;
            lastDiscoveryMs_ = nowMs;
            ++discoveryQueuedCount_;
            if (wasRetry) {
                ++discoveryRetryCount_;
                emitDiag(PoleDiagEvent::DISCOVERY_RETRY_QUEUED,
                         selection_.primaryParentId,
                         selection_.backupParentId,
                         selection_.hopCount,
                         selection_.primaryRssi,
                         static_cast<uint8_t>(regState_));
            } else {
                emitDiag(PoleDiagEvent::DISCOVERY_QUEUED,
                         selection_.primaryParentId,
                         selection_.backupParentId,
                         selection_.hopCount,
                         selection_.primaryRssi,
                         static_cast<uint8_t>(regState_));
            }
        } else {
            discoveryRetryPending_  = true;
            discoveryNextRetryAtMs_ = nowMs + 50UL;
            emitDiag(PoleDiagEvent::DISCOVERY_TX_DEFERRED,
                     selection_.primaryParentId,
                     selection_.backupParentId,
                     selection_.hopCount,
                     selection_.primaryRssi,
                     static_cast<uint8_t>(regState_));
        }
    } else {
        ++discoveryEncodeFailCount_;
        std::snprintf(lastDiscoveryTxResult_, sizeof(lastDiscoveryTxResult_), "PAYLOAD_ENCODE_FAIL");
        discoveryRetryPending_  = true;
        discoveryNextRetryAtMs_ = nowMs + 500UL;
    }
}

void PoleMeshNode::enqueueHeartbeat(uint32_t nowMs) {
    if (!selection_.hasParent || selection_.primaryParentId == 0) {
        return;
    }
    const auto& rChan = zmptSampler_.phaseR();
    const auto& yChan = zmptSampler_.phaseY();
    const auto& bChan = zmptSampler_.phaseB();
    const auto& rMeas = rChan.latest();
    const auto& yMeas = yChan.latest();
    const auto& bMeas = bChan.latest();

    mesh::HeartbeatPayload hb;
    hb.poleId              = selfId_;
    hb.parentId            = selection_.primaryParentId;
    hb.hopCount            = selection_.hopCount;
    hb.parentRssi          = selection_.primaryRssi;
    hb.parentSnrX4         = selection_.primarySnrX4;
    hb.linkScore           = selection_.primaryLinkScore;
    hb.relayState          = static_cast<uint8_t>(relay_.currentState());
    // Legacy R Phase slots (wire bytes 22..28)
    hb.voltageStatus       = static_cast<uint8_t>(rMeas.status);
    hb.voltageDeciV        = rMeas.valid ? rMeas.voltageDeciV : 0;
    hb.lastValidVoltAgeSec = rChan.lastValidAgeSec(nowMs);
    hb.lastExecutedSeq     = lastExecutedSeq_;
    hb.timeValid           = timeValid_ ? 1 : 0;
    hb.schedEnabled        = scheduler_.schedule().enabled ? 1 : 0;

    // Version-1 Three-Phase Extension (wire bytes 34..48)
    hb.hasThreePhaseExt     = true;
    hb.extVersion           = mesh::kHeartbeatExtV1Version;
    hb.yVoltageStatus       = static_cast<uint8_t>(yMeas.status);
    hb.yVoltageDeciV        = yMeas.valid ? yMeas.voltageDeciV : 0;
    hb.yLastValidVoltAgeSec = yChan.lastValidAgeSec(nowMs);
    hb.bVoltageStatus       = static_cast<uint8_t>(bMeas.status);
    hb.bVoltageDeciV        = bMeas.valid ? bMeas.voltageDeciV : 0;
    hb.bLastValidVoltAgeSec = bChan.lastValidAgeSec(nowMs);

    mesh::MeshPacket pkt;
    pkt.msgType     = mesh::MeshMsgType::HEARTBEAT;
    pkt.originId    = selfId_;
    pkt.finalDestId = mesh::kGatewayNodeId;
    pkt.prevHopId   = selfId_;
    pkt.nextHopId   = selection_.primaryParentId;
    pkt.packetId    = nextPacketId_++;
    pkt.hopCount    = 0;
    pkt.maxHops     = mesh::kMaxMeshHops;

    if (mesh::encodeHeartbeat(hb, pkt.payload, sizeof(pkt.payload), pkt.payloadLen)) {
        if (enqueueTx(pkt, false)) {
            ++heartbeatQueuedCount_;
            lastHeartbeatMs_ = nowMs;
            std::snprintf(lastHeartbeatTxResult_, sizeof(lastHeartbeatTxResult_), "QUEUED_LOCAL_TX");
        } else {
            ++heartbeatTxFailCount_;
            lastHeartbeatTxOk_ = false;
            std::snprintf(lastHeartbeatTxResult_, sizeof(lastHeartbeatTxResult_), "QUEUE_FULL");
            if (heartbeatRetryAttempts_ < kMaxHeartbeatTxRetries) {
                ++heartbeatRetryAttempts_;
                ++heartbeatRetryCount_;
                heartbeatRetryPending_  = true;
                heartbeatNextRetryAtMs_ = nowMs + calculateHeartbeatRetryBackoffMs(heartbeatRetryAttempts_);
            } else {
                heartbeatRetryPending_ = false;
            }
        }
    }
}

uint32_t PoleMeshNode::calculateHeartbeatRetryBackoffMs(uint8_t retryCount) {
    const uint8_t shift = (retryCount > 1) ? 1U : 0U;
    return kHeartbeatTxRetryBaseMs << shift;
}

void PoleMeshNode::enqueueTimeSyncReq(uint32_t nowMs) {
    if (!selection_.hasParent || selection_.primaryParentId == 0) {
        return;
    }
    mesh::TimeSyncReqPayload req;
    req.poleId   = selfId_;
    req.reqNonce = nextTimeNonce_++;

    mesh::MeshPacket pkt;
    pkt.msgType     = mesh::MeshMsgType::TIME_SYNC_REQ;
    pkt.originId    = selfId_;
    pkt.finalDestId = mesh::kGatewayNodeId;
    pkt.prevHopId   = selfId_;
    pkt.nextHopId   = selection_.primaryParentId;
    pkt.packetId    = nextPacketId_++;
    pkt.hopCount    = 0;
    pkt.maxHops     = mesh::kMaxMeshHops;

    if (mesh::encodeTimeSyncReq(req, pkt.payload, sizeof(pkt.payload), pkt.payloadLen)) {
        if (enqueueTx(pkt, false)) {
            lastTimeSyncReqMs_ = nowMs;
        }
    }
}

void PoleMeshNode::noteDirectChildHeard(uint64_t childId, uint32_t nowMs) {
    if (childId <= mesh::kGatewayNodeId || childId == selfId_) {
        return;
    }
    ChildHealthEntry* slot = nullptr;
    ChildHealthEntry* oldest = &children_[0];
    for (size_t i = 0; i < kMaxTrackedChildren; ++i) {
        if (children_[i].active && children_[i].childId == childId) {
            slot = &children_[i];
            break;
        }
        if (!children_[i].active && !slot) {
            slot = &children_[i];
        }
        if (children_[i].lastHeardMs < oldest->lastHeardMs) {
            oldest = &children_[i];
        }
    }
    if (!slot) slot = oldest;

    const bool wasOffline = slot->active && (slot->childId == childId) && slot->offlineReported;
    slot->active          = true;
    slot->childId         = childId;
    slot->lastHeardMs     = nowMs;
    slot->offlineReported = false;

    if (wasOffline && selection_.hasParent && selection_.primaryParentId != 0) {
        mesh::ChildStatusPayload ev;
        ev.childPoleId      = childId;
        ev.parentPoleId     = selfId_;
        ev.eventCode        = static_cast<uint8_t>(mesh::ChildEventCode::RECOVERED);
        ev.msSinceLastHeard = 0;

        mesh::MeshPacket pkt;
        pkt.msgType     = mesh::MeshMsgType::CHILD_STATUS;
        pkt.originId    = selfId_;
        pkt.finalDestId = mesh::kGatewayNodeId;
        pkt.prevHopId   = selfId_;
        pkt.nextHopId   = selection_.primaryParentId;
        pkt.packetId    = nextPacketId_++;
        pkt.hopCount    = 0;
        pkt.maxHops     = mesh::kMaxMeshHops;
        if (mesh::encodeChildStatus(ev, pkt.payload, sizeof(pkt.payload), pkt.payloadLen)) {
            enqueueTx(pkt, true);
        }
    }
}

void PoleMeshNode::evaluateChildHealth(uint32_t nowMs) {
    if (!selection_.hasParent || selection_.primaryParentId == 0) {
        return;
    }
    for (size_t i = 0; i < kMaxTrackedChildren; ++i) {
        auto& c = children_[i];
        if (!c.active || c.offlineReported) {
            continue;
        }
        if ((nowMs - c.lastHeardMs) >= cfg_.childOfflineTimeoutMs) {
            c.offlineReported = true;
            mesh::ChildStatusPayload ev;
            ev.childPoleId      = c.childId;
            ev.parentPoleId     = selfId_;
            ev.eventCode        = static_cast<uint8_t>(mesh::ChildEventCode::HEARTBEAT_LOST);
            ev.msSinceLastHeard = nowMs - c.lastHeardMs;

            mesh::MeshPacket pkt;
            pkt.msgType     = mesh::MeshMsgType::CHILD_STATUS;
            pkt.originId    = selfId_;
            pkt.finalDestId = mesh::kGatewayNodeId;
            pkt.prevHopId   = selfId_;
            pkt.nextHopId   = selection_.primaryParentId;
            pkt.packetId    = nextPacketId_++;
            pkt.hopCount    = 0;
            pkt.maxHops     = mesh::kMaxMeshHops;
            if (mesh::encodeChildStatus(ev, pkt.payload, sizeof(pkt.payload), pkt.payloadLen)) {
                enqueueTx(pkt, true);
            }
        }
    }
}

void PoleMeshNode::evaluateSchedule(uint32_t nowMs) {
    if (!timeValid_) {
        return;
    }
    const auto tr = scheduler_.evaluate(true, currentLocalEpochSec(nowMs), tzOffsetSec_);
    if (tr.triggered) {
        const RelayApplyResult res = relay_.applyCommand(tr.turnOn);
        if (res.execStatus == security::AckExecStatus::OK) {
            desiredRelayOn_ = tr.turnOn ? 1 : 0;
        }
    }
}

void PoleMeshNode::tick(uint32_t nowMs) {
    if (lastSelectionMs_ == 0 || (nowMs - lastSelectionMs_ >= 1000)) {
        lastSelectionMs_ = nowMs;
        evaluateParents(nowMs);
    }

    flushPendingRelayAcks(nowMs);
    flushPendingRouteAcks(nowMs);

    if (selection_.hasParent) {
        const bool discStaggerOk = (cfg_.txStaggerMs == 0) || !hasDiscoveryWindowGate_ ||
                                   (static_cast<int32_t>(nowMs - discoveryNotBeforeMs_) >= 0);
        const bool discBackoffOk = !discoveryRetryPending_ ||
                                   (discoveryNextRetryAtMs_ == 0) ||
                                   (static_cast<int32_t>(nowMs - discoveryNextRetryAtMs_) >= 0);
        const uint32_t effectiveDiscIntervalMs =
            (regState_ == mesh::RegStateWire::UNREGISTERED_OR_PENDING && cfg_.discoveryIntervalMs > 5000UL)
                ? 5000UL
                : cfg_.discoveryIntervalMs;
        const bool discPeriodicDue =
            (lastDiscoveryMs_ == 0) || ((nowMs - lastDiscoveryMs_) >= effectiveDiscIntervalMs);
        if (discStaggerOk && discBackoffOk && (discoveryPending_ || discoveryRetryPending_ || discPeriodicDue)) {
            hasDiscoveryWindowGate_ = false;
            enqueueDiscoveryReport(nowMs);
        }
        const bool beaconStaggerOk = (cfg_.txStaggerMs == 0) || !hasBeaconWindowGate_ ||
                                     (static_cast<int32_t>(nowMs - beaconNotBeforeMs_) >= 0);
        if (regState_ == mesh::RegStateWire::ACTIVE &&
            beaconStaggerOk &&
            (lastBeaconMs_ == 0 || (nowMs - lastBeaconMs_ >= cfg_.beaconIntervalMs))) {
            hasBeaconWindowGate_ = false;
            lastBeaconMs_ = nowMs;
            enqueueBeacon();
        }
        const bool hbStaggerOk = (cfg_.txStaggerMs == 0) || !hasHeartbeatWindowGate_ ||
                                 (static_cast<int32_t>(nowMs - heartbeatNotBeforeMs_) >= 0);
        const bool hbPeriodicDue =
            (lastHeartbeatMs_ == 0 || (nowMs - lastHeartbeatMs_ >= cfg_.heartbeatIntervalMs));
        const bool hbRetryDue =
            heartbeatRetryPending_ &&
            (static_cast<int32_t>(nowMs - heartbeatNextRetryAtMs_) >= 0);
        if (hbStaggerOk && regState_ == mesh::RegStateWire::ACTIVE &&
            (hbPeriodicDue || hbRetryDue)) {
            hasHeartbeatWindowGate_ = false;
            if (hbPeriodicDue) {
                heartbeatRetryAttempts_ = 0;
            }
            heartbeatRetryPending_ = false;
            enqueueHeartbeat(nowMs);
        }
        const uint32_t syncPeriod = timeValid_ ? cfg_.timeSyncIntervalMs : cfg_.timeSyncRetryMs;
        const bool timeSyncStaggerOk = (cfg_.txStaggerMs == 0) || !hasTimeSyncWindowGate_ ||
                                       (static_cast<int32_t>(nowMs - timeSyncNotBeforeMs_) >= 0);
        if (timeSyncStaggerOk && (lastTimeSyncReqMs_ == 0 || (nowMs - lastTimeSyncReqMs_ >= syncPeriod))) {
            hasTimeSyncWindowGate_ = false;
            enqueueTimeSyncReq(nowMs);
        }
        evaluateChildHealth(nowMs);

        if (hasPendingOtaStatusRetry_ && codec_.isKeyConfigured()) {
            if (sendOtaStatus(pendingOtaStatusRetry_)) {
                hasPendingOtaStatusRetry_ = false;
            }
        }

        if (otaRolledBackSession_ != 0 && codec_.isKeyConfigured()) {
            constexpr uint32_t kMaxRollbackNoticeAttempts = 3;
            if (otaRollbackNoticeCount_ == 0 ||
                (otaRollbackNoticeCount_ < kMaxRollbackNoticeAttempts &&
                 (nowMs - otaLastRollbackTxMs_ >= cfg_.otaVerifyRetryIntervalMs))) {
                ota::OtaStatusPlain rbSt{};
                rbSt.poleId     = selfId_;
                rbSt.sessionId  = otaRolledBackSession_;
                rbSt.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::ROLLBACK_DETECTED);
                rbSt.hopCount   = selection_.hopCount;
                if (sendOtaStatus(rbSt)) {
                    otaLastRollbackTxMs_ = nowMs;
                    ++otaRollbackNoticeCount_;
                    if (otaRollbackNoticeCount_ >= kMaxRollbackNoticeAttempts) {
                        otaRolledBackSession_ = 0;
                        if (otaSessionStore_) {
                            otaSessionStore_->clearRolledBackSession();
                        }
                        if (bootValidator_) {
                            bootValidator_->clearRolledBackSession();
                        }
                    }
                }
            }
        }

        if (otaPendingVerifySession_ != 0 && !otaVerifyConfirmed_ &&
            codec_.isKeyConfigured() && isOtaBootAllowedToVerify()) {
            if (!otaVerifyTxAttempted_ || (nowMs - otaLastVerifyTxMs_ >= cfg_.otaVerifyRetryIntervalMs)) {
                ota::OtaStatusPlain st{};
                st.poleId     = selfId_;
                st.sessionId  = otaPendingVerifySession_;
                st.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::INSTALLED_VERIFIED);
                st.hopCount   = selection_.hopCount;
                if (sendOtaStatus(st)) {
                    otaVerifyTxAttempted_ = true;
                    otaLastVerifyTxMs_    = nowMs;
                    ++otaVerifyAttemptCount_;
                }
            }
        }
    }

    if (otaNeedsNvsClear_ && otaSessionStore_ &&
        (!otaNvsClearRetryAttempted_ || (nowMs - otaLastNvsClearAttemptMs_ >= cfg_.otaVerifyRetryIntervalMs))) {
        otaNvsClearRetryAttempted_ = true;
        otaLastNvsClearAttemptMs_  = nowMs;
        if (otaSessionStore_->clearPendingSession()) {
            otaSessionStore_->clearPendingTargetPartition();
            otaPendingVerifySession_ = 0;
            otaNeedsNvsClear_        = false;
            otaVerifyTxAttempted_    = false;
        } else {
            ++otaNvsClearFailCount_;
        }
    }

    evaluateSchedule(nowMs);
}

void PoleMeshNode::reportParentTxFailure(uint32_t nowMs) {
    if (!selection_.hasParent) return;
    const bool prevHasParent = selection_.hasParent;
    const uint64_t prevParent = selection_.primaryParentId;
    neighbors_.reportTxFailure(selection_.primaryParentId);
    evaluateParents(nowMs);
    if (selection_.hasParent && (!prevHasParent || selection_.primaryParentId != prevParent)) {
        enqueueDiscoveryReport(nowMs);
    }
}

void PoleMeshNode::reportTxPacketStarted(const mesh::MeshPacket& pkt, uint32_t nowMs) {
    (void)nowMs;
    if (pkt.msgType == mesh::MeshMsgType::DISCOVERY_REPORT && pkt.originId == selfId_) {
        ++discoveryTxStartedCount_;
        std::snprintf(lastDiscoveryTxResult_, sizeof(lastDiscoveryTxResult_), "TX_STARTED");
    } else if (pkt.msgType == mesh::MeshMsgType::ROUTE_ASSIGN_ACK && pkt.originId == selfId_) {
        ++routeAssignAckTxStartedCount_;
        std::snprintf(lastRouteAssignAckTxResult_, sizeof(lastRouteAssignAckTxResult_), "TX_STARTED");
    } else if (pkt.msgType == mesh::MeshMsgType::HEARTBEAT && pkt.originId == selfId_) {
        std::snprintf(lastHeartbeatTxResult_, sizeof(lastHeartbeatTxResult_), "TX_STARTED");
    }
}

void PoleMeshNode::reportTxPacketEncodeFailed(const mesh::MeshPacket& pkt, uint32_t nowMs) {
    ++packetEncodeFailCount_;
    ++txFailCount_;
    if (pkt.msgType == mesh::MeshMsgType::DISCOVERY_REPORT && pkt.originId == selfId_) {
        ++discoveryEncodeFailCount_;
        ++discoveryTxFailCount_;
        lastDiscoveryTxOk_ = false;
        std::snprintf(lastDiscoveryTxResult_, sizeof(lastDiscoveryTxResult_), "ENCODE_FAIL");
        discoveryPending_      = true;
        discoveryRetryPending_ = true;
        if (discoveryRetryAttempts_ < 16) {
            ++discoveryRetryAttempts_;
        }
        const uint32_t backoffMs = (discoveryRetryAttempts_ <= 1)
            ? 0UL
            : std::min<uint32_t>(250UL << (discoveryRetryAttempts_ - 2), 1000UL);
        discoveryNextRetryAtMs_ = nowMs + backoffMs;
    }
}

void PoleMeshNode::reportTxPacketCompleted(const mesh::MeshPacket& pkt, bool ok, uint32_t nowMs) {
    if (ok) {
        ++txCompletedCount_;
    } else {
        ++txFailCount_;
    }
    if (pkt.msgType == mesh::MeshMsgType::RELAY_ACK) {
        const bool matchesLatestCmdAck = (pkt.originId == selfId_ && pkt.packetId == lastRelayCmdDiag_.ackPacketId);
        if (ok) {
            consumePoppedAckRetryCount(pkt.originId, pkt.packetId);
            if (pkt.originId == selfId_) {
                ++relayAckTxCompleteCount_;
                if (matchesLatestCmdAck) {
                    std::snprintf(lastRelayCmdDiag_.ackTxResult, sizeof(lastRelayCmdDiag_.ackTxResult), "TX_DONE");
                }
                emitDiag(PoleDiagEvent::RELAY_ACK_TX_DONE,
                         pkt.nextHopId,
                         0,
                         pkt.hopCount,
                         static_cast<int16_t>(relayAckTxCompleteCount_),
                         static_cast<uint8_t>(regState_));
            }
        } else {
            ++relayAckTxFailCount_;
            const uint8_t prevRetries = consumePoppedAckRetryCount(pkt.originId, pkt.packetId);
            const uint8_t nextRetryCount = static_cast<uint8_t>(prevRetries + 1);
            if (nextRetryCount >= kMaxPendingRelayAckRetries) {
                if (matchesLatestCmdAck) {
                    std::snprintf(lastRelayCmdDiag_.ackTxResult, sizeof(lastRelayCmdDiag_.ackTxResult), "TX_FAILED");
                    std::snprintf(lastRelayCmdDiag_.ackRetryStatus, sizeof(lastRelayCmdDiag_.ackRetryStatus), "DROPPED_MAX_RETRIES");
                }
                emitDiag(PoleDiagEvent::RELAY_ACK_DROPPED_MAX_RETRIES,
                         pkt.originId,
                         0,
                         pkt.hopCount,
                         static_cast<int16_t>(nextRetryCount),
                         static_cast<uint8_t>(regState_));
            } else {
                retainRelayAckForRetry(pkt, true /* needsFreshPacketId */, true /* wasAlreadyCounted */, nowMs, nextRetryCount);
                if (matchesLatestCmdAck) {
                    std::snprintf(lastRelayCmdDiag_.ackTxResult, sizeof(lastRelayCmdDiag_.ackTxResult), "TX_FAILED");
                    std::snprintf(lastRelayCmdDiag_.ackRetryStatus, sizeof(lastRelayCmdDiag_.ackRetryStatus),
                                  "RETAINED_TX_FAIL(%u)", static_cast<unsigned>(nextRetryCount));
                }
                emitDiag(PoleDiagEvent::RELAY_ACK_TX_FAIL_RETAINED,
                         pkt.originId,
                         0,
                         pkt.hopCount,
                         static_cast<int16_t>(pendingRelayAcks_.size()),
                         static_cast<uint8_t>(regState_));
            }
        }
    }
    if (pkt.msgType == mesh::MeshMsgType::ROUTE_ASSIGN_ACK) {
        mesh::RouteAssignAckPayload ackPayload{};
        const uint32_t ackEpoch = mesh::decodeRouteAssignAck(pkt.payload, pkt.payloadLen, ackPayload)
            ? ackPayload.routeEpoch
            : lastRouteAssignEpoch_;
        if (ok) {
            consumePoppedRouteAckRetryCount(pkt.originId, pkt.packetId);
            if (pkt.originId == selfId_) {
                ++routeAssignAckTxOkCount_;
                ++routeAssignAckSentCount_;
                std::snprintf(lastRouteAssignAckTxResult_, sizeof(lastRouteAssignAckTxResult_), "TX_OK");
                emitDiag(PoleDiagEvent::ROUTE_ASSIGN_ACK_TX_DONE,
                         pkt.nextHopId,
                         0,
                         pkt.hopCount,
                         static_cast<int16_t>(routeAssignAckTxOkCount_),
                         static_cast<uint8_t>(regState_));
            }
        } else {
            if (pkt.originId == selfId_) {
                ++routeAssignAckTxFailCount_;
            }
            const uint8_t prevRetries = consumePoppedRouteAckRetryCount(pkt.originId, pkt.packetId);
            const uint8_t nextRetryCount = static_cast<uint8_t>(prevRetries + 1);
            if (nextRetryCount >= kMaxPendingRouteAckRetries) {
                if (pkt.originId == selfId_) {
                    ++routeAssignAckDroppedCount_;
                    std::snprintf(lastRouteAssignAckTxResult_, sizeof(lastRouteAssignAckTxResult_), "DROPPED");
                    std::snprintf(lastRouteAssignAckDropReason_, sizeof(lastRouteAssignAckDropReason_),
                                  "MAX_TX_RETRIES_EXHAUSTED");
                }
                emitDiag(PoleDiagEvent::ROUTE_ASSIGN_ACK_DROPPED,
                         pkt.originId,
                         0,
                         pkt.hopCount,
                         static_cast<int16_t>(nextRetryCount),
                         static_cast<uint8_t>(regState_));
            } else {
                const uint32_t backoffMs = calculateRouteAckRetryBackoffMs(nextRetryCount);
                retainRouteAckForRetry(pkt,
                                       ackEpoch,
                                       true /* needsFreshPacketId */,
                                       true /* wasAlreadyCounted */,
                                       nowMs,
                                       nextRetryCount,
                                       nowMs + backoffMs);
                if (pkt.originId == selfId_) {
                    std::snprintf(lastRouteAssignAckTxResult_, sizeof(lastRouteAssignAckTxResult_), "TX_FAIL_RETRY");
                }
                emitDiag(PoleDiagEvent::ROUTE_ASSIGN_ACK_TX_FAIL_RETAINED,
                         pkt.originId,
                         0,
                         pkt.hopCount,
                         static_cast<int16_t>(pendingRouteAcks_.size()),
                         static_cast<uint8_t>(regState_));
            }
        }
    }
    if (pkt.msgType == mesh::MeshMsgType::DISCOVERY_REPORT &&
        pkt.originId == selfId_) {
        lastDiscoveryTxOk_ = ok;
        if (ok) {
            ++discoveryTxOkCount_;
            discoveryRetryAttempts_       = 0;
            discoveryRetryPending_        = false;
            discoveryNextRetryAtMs_       = 0;
            hasLastDiscoveryTxCompleted_  = true;
            lastDiscoveryTxCompletedMs_   = nowMs;
            std::snprintf(lastDiscoveryTxResult_, sizeof(lastDiscoveryTxResult_), "TX_OK");
            if (cfg_.txStaggerMs > 0 &&
                !timeValid_ &&
                regState_ == mesh::RegStateWire::UNREGISTERED_OR_PENDING) {
                const uint32_t guardUntil = nowMs + 1200UL;
                if (!hasTimeSyncWindowGate_ ||
                    static_cast<int32_t>(guardUntil - timeSyncNotBeforeMs_) > 0) {
                    hasTimeSyncWindowGate_ = true;
                    timeSyncNotBeforeMs_   = guardUntil;
                }
            }
        } else {
            ++discoveryTxFailCount_;
            std::snprintf(lastDiscoveryTxResult_, sizeof(lastDiscoveryTxResult_), "TX_FAIL");
            discoveryPending_      = true;
            discoveryRetryPending_ = true;
            if (discoveryRetryAttempts_ < 16) {
                ++discoveryRetryAttempts_;
            }
            const uint32_t backoffMs = (discoveryRetryAttempts_ <= 1)
                ? 0UL
                : std::min<uint32_t>(250UL << (discoveryRetryAttempts_ - 2), 1000UL);
            discoveryNextRetryAtMs_ = nowMs + backoffMs;
        }
    }
    if (pkt.msgType == mesh::MeshMsgType::HEARTBEAT &&
        pkt.originId == selfId_) {
        lastHeartbeatTxOk_ = ok;
        if (ok) {
            ++heartbeatTxCompletedCount_;
            heartbeatRetryPending_  = false;
            heartbeatRetryAttempts_ = 0;
            std::snprintf(lastHeartbeatTxResult_, sizeof(lastHeartbeatTxResult_), "TX_DONE_GW_UNCONFIRMED");
        } else {
            ++heartbeatTxFailCount_;
            std::snprintf(lastHeartbeatTxResult_, sizeof(lastHeartbeatTxResult_), "TX_FAIL");
            if (heartbeatRetryAttempts_ < kMaxHeartbeatTxRetries) {
                ++heartbeatRetryAttempts_;
                ++heartbeatRetryCount_;
                heartbeatRetryPending_  = true;
                heartbeatNextRetryAtMs_ = nowMs + calculateHeartbeatRetryBackoffMs(heartbeatRetryAttempts_);
            } else {
                heartbeatRetryPending_ = false;
            }
        }
    }
    if (!ok && selection_.hasParent && pkt.nextHopId == selection_.primaryParentId) {
        reportParentTxFailure(nowMs);
    }
}

bool PoleMeshNode::retainRelayAckForRetry(const mesh::MeshPacket& pkt,
                                          bool needsFreshPacketId,
                                          bool wasAlreadyCounted,
                                          uint32_t nowMs,
                                          uint8_t initialRetryCount) {
    if (pendingRelayAcks_.size() >= kMaxPendingRelayAckQueue) {
        pendingRelayAcks_.erase(pendingRelayAcks_.begin());
        emitDiag(PoleDiagEvent::RELAY_ACK_DROPPED_MAX_RETRIES,
                 pkt.originId,
                 0,
                 pkt.hopCount,
                 0,
                 static_cast<uint8_t>(regState_));
    }
    PendingRelayAckEntry entry;
    entry.pkt                = pkt; // Exact encrypted MeshPacket retained (never re-encrypted)
    entry.retryCount         = initialRetryCount;
    entry.lastAttemptMs      = nowMs;
    entry.needsFreshPacketId = needsFreshPacketId;
    entry.wasAlreadyCounted  = wasAlreadyCounted;
    pendingRelayAcks_.push_back(entry);
    return true;
}

RelayAckResult PoleMeshNode::sendRelayAck(uint32_t commandId,
                                          uint32_t seq,
                                          security::AckExecStatus execStatus,
                                          security::RelayOutputState relayState,
                                          uint8_t gpioReadback,
                                          uint32_t nowMs,
                                          uint32_t* outAckPacketId) {
    if (outAckPacketId) {
        *outAckPacketId = 0;
    }
    const bool hasParentNow = (selection_.hasParent && selection_.primaryParentId != 0);
    if (!hasParentNow) {
        ++relayParentUnavailableCount_;
        emitDiag(PoleDiagEvent::RELAY_ACK_NO_PARENT,
                 0,
                 0,
                 selection_.hopCount,
                 static_cast<int16_t>(execStatus),
                 static_cast<uint8_t>(relayState));
    }
    if (!codec_.isKeyConfigured()) {
        if (!hasParentNow) {
            return RelayAckResult::NO_PARENT;
        }
        ++relayAckSealFailCount_;
        emitDiag(PoleDiagEvent::RELAY_ACK_SEAL_FAILED,
                 selection_.primaryParentId,
                 0,
                 selection_.hopCount,
                 static_cast<int16_t>(codec_.nonceStatus()),
                 static_cast<uint8_t>(execStatus));
        return RelayAckResult::SECURITY_UNAVAILABLE;
    }

    security::RelayAckPlain ack;
    ack.poleId           = selfId_;
    ack.commandId        = commandId;
    ack.seq              = seq;
    ack.execStatus       = static_cast<uint8_t>(execStatus);
    ack.actualRelayState = static_cast<uint8_t>(relayState);
    ack.gpioReadback     = gpioReadback;
    ack.hopCount         = hasParentNow ? selection_.hopCount : 0xFF;
    ack.lastExecSeq      = highestProcessedSeq_;

    mesh::MeshPacket reply;
    reply.msgType     = mesh::MeshMsgType::RELAY_ACK;
    reply.originId    = selfId_;
    reply.finalDestId = mesh::kGatewayNodeId;
    reply.prevHopId   = selfId_;
    reply.nextHopId   = hasParentNow ? selection_.primaryParentId : 0;
    reply.packetId    = nextPacketId_++;
    reply.hopCount    = 0;
    reply.maxHops     = mesh::kMaxMeshHops;

    if (!codec_.sealRelayAck(ack,
                             selfId_,
                             mesh::kGatewayNodeId,
                             reply.payload,
                             sizeof(reply.payload),
                             reply.payloadLen)) {
        if (!hasParentNow) {
            return RelayAckResult::NO_PARENT;
        }
        ++relayAckSealFailCount_;
        emitDiag(PoleDiagEvent::RELAY_ACK_SEAL_FAILED,
                 selection_.primaryParentId,
                 0,
                 selection_.hopCount,
                 static_cast<int16_t>(codec_.nonceStatus()),
                 static_cast<uint8_t>(execStatus));
        return RelayAckResult::SEAL_FAILED;
    }

    if (outAckPacketId) {
        *outAckPacketId = reply.packetId;
    }

    if (!hasParentNow) {
        // Retain encrypted ACK/NACK until parent selection succeeds so flappy links
        // do not lose execution ACKs or STALE_SEQ resync NACKs.
        retainRelayAckForRetry(reply, false /* needsFreshPacketId */, false /* wasAlreadyCounted */, nowMs, 0);
        return RelayAckResult::NO_PARENT;
    }

    if (enqueueTx(reply, true, 0)) {
        ++ackSentCount_;
        ++relayAckQueueSuccessCount_;
        return RelayAckResult::QUEUED;
    }

    ++relayAckQueueFullCount_;
    retainRelayAckForRetry(reply, false /* needsFreshPacketId */, false /* wasAlreadyCounted */, nowMs, 0);
    emitDiag(PoleDiagEvent::RELAY_ACK_QUEUE_FULL_RETAINED,
             selection_.primaryParentId,
             0,
             selection_.hopCount,
             static_cast<int16_t>(pendingRelayAcks_.size()),
             static_cast<uint8_t>(execStatus));
    return RelayAckResult::DEFERRED_QUEUE_FULL;
}

void PoleMeshNode::flushPendingRelayAcks(uint32_t nowMs) {
    if (pendingRelayAcks_.empty()) {
        return;
    }
    if (!selection_.hasParent || selection_.primaryParentId == 0) {
        return;
    }
    while (!pendingRelayAcks_.empty()) {
        PendingRelayAckEntry& front = pendingRelayAcks_.front();
        if (front.pkt.originId != selfId_ && selection_.primaryParentId == front.pkt.originId) {
            break; // Never route a child Pole's ACK back to the child itself
        }
        const bool isLatestSelfAck = (front.pkt.originId == selfId_ && front.pkt.packetId == lastRelayCmdDiag_.ackPacketId);
        // Update routing next-hop only if parent changed; encrypted payload & IV remain untouched
        front.pkt.nextHopId = selection_.primaryParentId;
        if (front.needsFreshPacketId) {
            if (front.pkt.originId == selfId_) {
                front.pkt.packetId = nextPacketId_++;
                if (isLatestSelfAck) {
                    lastRelayCmdDiag_.ackPacketId = front.pkt.packetId;
                }
            } else {
                // Keep outer packetId distinct from previous failed TX without touching inner ciphertext
                front.pkt.packetId = (front.pkt.packetId ^ 0x80000000UL) + 1UL;
            }
            front.needsFreshPacketId = false;
        }
        if (enqueueTx(front.pkt, true, front.retryCount)) {
            ++relayAckRetryCount_;
            if (front.pkt.originId == selfId_) {
                ++relayAckQueueSuccessCount_;
                if (!front.wasAlreadyCounted) {
                    ++ackSentCount_;
                }
                if (isLatestSelfAck) {
                    std::snprintf(lastRelayCmdDiag_.ackQueueResult, sizeof(lastRelayCmdDiag_.ackQueueResult), "QUEUED_ON_RETRY");
                    std::snprintf(lastRelayCmdDiag_.ackTxResult, sizeof(lastRelayCmdDiag_.ackTxResult), "PENDING");
                    std::snprintf(lastRelayCmdDiag_.ackRetryStatus, sizeof(lastRelayCmdDiag_.ackRetryStatus),
                                  "RETRY_QUEUED(%u)", static_cast<unsigned>(front.retryCount));
                }
            } else if (!front.wasAlreadyCounted) {
                ++forwardedCount_;
            }
            emitDiag(PoleDiagEvent::RELAY_ACK_RETRY_QUEUED,
                     selection_.primaryParentId,
                     0,
                     selection_.hopCount,
                     static_cast<int16_t>(front.retryCount),
                     static_cast<uint8_t>(regState_));
            pendingRelayAcks_.erase(pendingRelayAcks_.begin());
            continue;
        }
        if (front.lastAttemptMs == 0 || (nowMs - front.lastAttemptMs >= 50UL)) {
            front.lastAttemptMs = nowMs;
            ++front.retryCount;
        }
        if (front.retryCount >= kMaxPendingRelayAckRetries) {
            if (isLatestSelfAck) {
                std::snprintf(lastRelayCmdDiag_.ackRetryStatus, sizeof(lastRelayCmdDiag_.ackRetryStatus), "DROPPED_MAX_RETRIES");
            }
            emitDiag(PoleDiagEvent::RELAY_ACK_DROPPED_MAX_RETRIES,
                     selection_.primaryParentId,
                     0,
                     selection_.hopCount,
                     static_cast<int16_t>(front.retryCount),
                     static_cast<uint8_t>(regState_));
            pendingRelayAcks_.erase(pendingRelayAcks_.begin());
        } else {
            break;
        }
    }
}

uint32_t PoleMeshNode::calculateRouteAckRetryBackoffMs(uint8_t retryCount) {
    const uint8_t shift = (retryCount > 3) ? 3 : retryCount;
    const uint32_t ms = 150UL << shift; // 150ms, 300ms, 600ms, 1200ms
    return (ms > 1500UL) ? 1500UL : ms;
}

bool PoleMeshNode::retainRouteAckForRetry(const mesh::MeshPacket& pkt,
                                          uint32_t routeEpoch,
                                          bool needsFreshPacketId,
                                          bool wasAlreadyCounted,
                                          uint32_t nowMs,
                                          uint8_t initialRetryCount,
                                          uint32_t nextRetryMs) {
    // Coalesce pending route ACKs for same (originId, routeEpoch) so duplicate ROUTE_ASSIGNs
    // or repeated failures never stack competing pending ACK entries.
    for (auto& existing : pendingRouteAcks_) {
        if (existing.pkt.originId == pkt.originId && existing.routeEpoch == routeEpoch) {
            existing.pkt                = pkt;
            existing.needsFreshPacketId = needsFreshPacketId;
            existing.wasAlreadyCounted  = existing.wasAlreadyCounted || wasAlreadyCounted;
            existing.lastAttemptMs      = nowMs;
            existing.nextRetryMs        = nextRetryMs;
            if (initialRetryCount > existing.retryCount) {
                existing.retryCount = initialRetryCount;
            }
            return true;
        }
    }
    if (pendingRouteAcks_.size() >= kMaxPendingRouteAckQueue) {
        if (pkt.originId == selfId_) {
            ++routeAssignAckDroppedCount_;
            std::snprintf(lastRouteAssignAckDropReason_, sizeof(lastRouteAssignAckDropReason_),
                          "PENDING_ROUTE_ACK_FULL");
        }
        pendingRouteAcks_.erase(pendingRouteAcks_.begin());
        emitDiag(PoleDiagEvent::ROUTE_ASSIGN_ACK_DROPPED,
                 pkt.originId,
                 0,
                 pkt.hopCount,
                 0,
                 static_cast<uint8_t>(regState_));
    }
    PendingRouteAckEntry entry{};
    entry.pkt                = pkt;
    entry.routeEpoch         = routeEpoch;
    entry.retryCount         = initialRetryCount;
    entry.lastAttemptMs      = nowMs;
    entry.nextRetryMs        = nextRetryMs;
    entry.needsFreshPacketId = needsFreshPacketId;
    entry.wasAlreadyCounted  = wasAlreadyCounted;
    pendingRouteAcks_.push_back(entry);
    return true;
}

void PoleMeshNode::flushPendingRouteAcks(uint32_t nowMs) {
    if (pendingRouteAcks_.empty()) {
        return;
    }
    for (size_t i = 0; i < pendingRouteAcks_.size();) {
        PendingRouteAckEntry& entry = pendingRouteAcks_[i];
        if (entry.nextRetryMs != 0 && static_cast<int32_t>(nowMs - entry.nextRetryMs) < 0) {
            ++i;
            continue;
        }
        if (selection_.hasParent && selection_.primaryParentId != 0) {
            if (entry.pkt.originId != selfId_ && selection_.primaryParentId == entry.pkt.originId) {
                ++i;
                continue; // Never route a child Pole's ACK back to the child itself
            }
            entry.pkt.nextHopId = selection_.primaryParentId;
        } else if (entry.pkt.nextHopId == 0) {
            ++i;
            continue;
        }

        if (entry.needsFreshPacketId) {
            if (entry.pkt.originId == selfId_) {
                entry.pkt.packetId = nextPacketId_++;
                lastRouteAssignAckPacketId_ = entry.pkt.packetId;
            } else {
                entry.pkt.packetId = (entry.pkt.packetId ^ 0x80000000UL) + 1UL;
            }
            entry.needsFreshPacketId = false;
        }

        if (enqueueTx(entry.pkt, true, entry.retryCount)) {
            if (entry.pkt.originId == selfId_) {
                ++routeAssignAckRetryCount_;
                ++routeAssignAckEnqueuedCount_;
                lastRouteAssignAckPacketId_ = entry.pkt.packetId;
                std::snprintf(lastRouteAssignAckQueueResult_, sizeof(lastRouteAssignAckQueueResult_), "ENQUEUED_RETRY");
                std::snprintf(lastRouteAssignAckTxResult_, sizeof(lastRouteAssignAckTxResult_), "PENDING");
            } else if (!entry.wasAlreadyCounted) {
                ++forwardedCount_;
            }
            emitDiag(PoleDiagEvent::ROUTE_ASSIGN_ACK_RETRY_QUEUED,
                     entry.pkt.nextHopId,
                     0,
                     selection_.hopCount,
                     static_cast<int16_t>(entry.retryCount),
                     static_cast<uint8_t>(regState_));
            pendingRouteAcks_.erase(pendingRouteAcks_.begin() + static_cast<ptrdiff_t>(i));
            continue;
        }

        if (entry.pkt.originId == selfId_) {
            ++routeAssignAckQueueFullCount_;
            std::snprintf(lastRouteAssignAckQueueResult_, sizeof(lastRouteAssignAckQueueResult_), "QUEUE_FULL");
        }
        if (entry.lastAttemptMs == 0 || (nowMs - entry.lastAttemptMs >= 50UL)) {
            entry.lastAttemptMs = nowMs;
            ++entry.retryCount;
        }
        entry.nextRetryMs = nowMs + calculateRouteAckRetryBackoffMs(entry.retryCount);
        if (entry.retryCount >= kMaxPendingRouteAckRetries) {
            if (entry.pkt.originId == selfId_) {
                ++routeAssignAckDroppedCount_;
                std::snprintf(lastRouteAssignAckQueueResult_, sizeof(lastRouteAssignAckQueueResult_), "DROPPED");
                std::snprintf(lastRouteAssignAckTxResult_, sizeof(lastRouteAssignAckTxResult_), "DROPPED");
                std::snprintf(lastRouteAssignAckDropReason_, sizeof(lastRouteAssignAckDropReason_),
                              "TX_QUEUE_FULL_MAX_RETRIES");
            }
            emitDiag(PoleDiagEvent::ROUTE_ASSIGN_ACK_DROPPED,
                     entry.pkt.nextHopId,
                     0,
                     selection_.hopCount,
                     static_cast<int16_t>(entry.retryCount),
                     static_cast<uint8_t>(regState_));
            pendingRouteAcks_.erase(pendingRouteAcks_.begin() + static_cast<ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
}

bool PoleMeshNode::hasQueuedOrPendingSelfRouteAck(uint32_t routeEpoch, uint32_t nowMs) {
    for (const auto& q : txQueue_) {
        if (q.pkt.msgType == mesh::MeshMsgType::ROUTE_ASSIGN_ACK && q.pkt.originId == selfId_) {
            mesh::RouteAssignAckPayload payload{};
            if (mesh::decodeRouteAssignAck(q.pkt.payload, q.pkt.payloadLen, payload) &&
                payload.routeEpoch == routeEpoch) {
                return true;
            }
        }
    }
    for (auto& p : pendingRouteAcks_) {
        if (p.pkt.originId == selfId_ && p.routeEpoch == routeEpoch) {
            p.nextRetryMs = nowMs; // Make immediately eligible on duplicate ROUTE_ASSIGN
            return true;
        }
    }
    return false;
}

void PoleMeshNode::sendScheduleAck(const security::ScheduleAckPlain& ack) {
    if (!selection_.hasParent || selection_.primaryParentId == 0 || !codec_.isKeyConfigured()) {
        return;
    }
    mesh::MeshPacket reply;
    reply.msgType     = mesh::MeshMsgType::SCHEDULE_ACK;
    reply.originId    = selfId_;
    reply.finalDestId = mesh::kGatewayNodeId;
    reply.prevHopId   = selfId_;
    reply.nextHopId   = selection_.primaryParentId;
    reply.packetId    = nextPacketId_++;
    reply.hopCount    = 0;
    reply.maxHops     = mesh::kMaxMeshHops;
    if (codec_.sealScheduleAck(ack,
                                selfId_,
                                mesh::kGatewayNodeId,
                                reply.payload,
                                sizeof(reply.payload),
                                reply.payloadLen)) {
        enqueueTx(reply, true);
    }
}

bool PoleMeshNode::enqueueTx(const mesh::MeshPacket& pkt, bool highPriority, uint8_t ackRetryCount) {
    constexpr size_t kReservedHighPrioritySlots = 4;
    const size_t limit = highPriority ? kMaxTxQueueSize : (kMaxTxQueueSize - kReservedHighPrioritySlots);
    if (txQueue_.size() >= limit) {
        ++txQueueDropCount_;
        if (pkt.msgType == mesh::MeshMsgType::OTA_CHUNK ||
            pkt.msgType == mesh::MeshMsgType::OTA_META ||
            pkt.msgType == mesh::MeshMsgType::OTA_STATUS ||
            pkt.msgType == mesh::MeshMsgType::OTA_VERIFY_ACK) {
            ++otaTxDropCount_;
        }
        return false;
    }
    txQueue_.push_back(TxQueueItem{pkt, ackRetryCount, highPriority});
    return true;
}

void PoleMeshNode::queueOrScheduleOtaStatus(const ota::OtaStatusPlain& st) {
    if (sendOtaStatus(st)) {
        if (hasPendingOtaStatusRetry_ && pendingOtaStatusRetry_.sessionId == st.sessionId &&
            pendingOtaStatusRetry_.statusCode == st.statusCode) {
            hasPendingOtaStatusRetry_ = false;
        }
        return;
    }
    const uint8_t readyCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::READY_TO_REBOOT);
    if (!hasPendingOtaStatusRetry_ ||
        pendingOtaStatusRetry_.statusCode != readyCode ||
        st.statusCode == readyCode) {
        pendingOtaStatusRetry_    = st;
        hasPendingOtaStatusRetry_ = true;
    }
}

bool PoleMeshNode::sendOtaStatus(const ota::OtaStatusPlain& st) {
    if (!selection_.hasParent || selection_.primaryParentId == 0 || !codec_.isKeyConfigured()) {
        return false;
    }
    if (txQueue_.size() >= kMaxTxQueueSize) {
        ++txQueueDropCount_;
        ++otaTxDropCount_;
        return false;
    }
    ota::OtaStatusPlain copy = st;
    copy.poleId   = selfId_;
    copy.hopCount = selection_.hopCount;

    mesh::MeshPacket reply;
    reply.msgType     = mesh::MeshMsgType::OTA_STATUS;
    reply.originId    = selfId_;
    reply.finalDestId = mesh::kGatewayNodeId;
    reply.prevHopId   = selfId_;
    reply.nextHopId   = selection_.primaryParentId;
    reply.packetId    = nextPacketId_++;
    reply.hopCount    = 0;
    reply.maxHops     = mesh::kMaxMeshHops;
    if (!ota::sealOtaStatus(codec_, copy, selfId_, mesh::kGatewayNodeId,
                            reply.payload, sizeof(reply.payload), reply.payloadLen)) {
        return false;
    }
    txQueue_.push_back(TxQueueItem{reply, 0, true});
    return true;
}

void PoleMeshNode::handleOtaMeta(const mesh::MeshPacket& pkt) {
    if (!codec_.isKeyConfigured()) {
        ++securityRejectCount_;
        ++authFailCount_;
        return;
    }
    mesh::RouteEnvelope env;
    const uint8_t* sealed = pkt.payload;
    uint8_t sealedLen     = pkt.payloadLen;
    if (mesh::unwrapRouteEnvelope(pkt.payload, pkt.payloadLen, env)) {
        sealed    = env.innerPayload;
        sealedLen = env.innerLen;
    }
    ota::OtaMetaPlain meta;
    if (!ota::openOtaMeta(codec_, sealed, sealedLen, pkt.originId, pkt.finalDestId, meta)) {
        ++securityRejectCount_;
        ++authFailCount_;
        return;
    }
    if (pkt.originId != mesh::kGatewayNodeId || meta.targetPoleId != selfId_) {
        ++securityRejectCount_;
        ota::OtaStatusPlain rej{};
        rej.poleId     = selfId_;
        rej.sessionId  = meta.sessionId;
        rej.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::REJECTED_TARGET);
        queueOrScheduleOtaStatus(rej);
        return;
    }

    lastMissingReqSentOk_ = false;
    const auto res = otaReceiver_.onMeta(selfId_, meta);
    if (res.sendStatus) {
        queueOrScheduleOtaStatus(res.status);
    }
}

void PoleMeshNode::handleOtaChunk(const mesh::MeshPacket& pkt, uint32_t nowMs) {
    if (pkt.originId != mesh::kGatewayNodeId || pkt.finalDestId != selfId_) {
        ++securityRejectCount_;
        return;
    }
    mesh::RouteEnvelope env;
    const uint8_t* inner = pkt.payload;
    uint8_t innerLen     = pkt.payloadLen;
    if (mesh::unwrapRouteEnvelope(pkt.payload, pkt.payloadLen, env)) {
        inner    = env.innerPayload;
        innerLen = env.innerLen;
    }
    ota::OtaChunkWire chunk;
    if (!ota::decodeOtaChunk(inner, innerLen, chunk)) {
        return; // Drop corrupted CRC chunk -> next chunk or timeout triggers recovery
    }
    const auto res = otaReceiver_.onChunk(selfId_, chunk);
    if (res.rebootReady) {
        bool persistOk = true;
        if (otaSessionStore_) {
            persistOk = otaSessionStore_->savePendingSession(chunk.sessionId);
            if (persistOk && otaPendingTargetPartition_ != 0) {
                persistOk = otaSessionStore_->savePendingTargetPartition(otaPendingTargetPartition_);
            }
            if (persistOk) {
                otaSessionStore_->clearRolledBackSession();
            }
        }
        if (!persistOk) {
            if (otaSessionStore_) {
                otaSessionStore_->clearPendingSession();
                otaSessionStore_->clearPendingTargetPartition();
            }
            ota::OtaStatusPlain failSt = res.status;
            failSt.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::FAILED_FLASH_WRITE);
            queueOrScheduleOtaStatus(failSt);
            otaRebootPending_        = false;
            otaPendingVerifySession_ = 0;
            otaVerifyPersistFailed_  = true;
            return;
        }
        otaPendingVerifySession_   = chunk.sessionId;
        otaRolledBackSession_      = 0;
        otaVerifyConfirmed_        = false;
        otaNeedsNvsClear_          = false;
        otaVerifyTxAttempted_      = false;
        otaLastVerifyTxMs_         = 0;
        otaNvsClearRetryAttempted_ = false;
        otaLastNvsClearAttemptMs_  = 0;
        otaRebootPending_          = true;
    }
    if (res.sendStatus) {
        if (res.status.statusCode == static_cast<uint8_t>(ota::OtaPoleStatusCode::MISSING_CHUNK_REQ)) {
            const bool throttled = lastMissingReqSentOk_ &&
                                   lastMissingReqSession_ == res.status.sessionId &&
                                   lastMissingReqChunk_ == res.status.nextMissingChunk &&
                                   ((nowMs - lastMissingReqSentMs_) < cfg_.otaMissingReqCooldownMs);
            if (!throttled) {
                if (sendOtaStatus(res.status)) {
                    lastMissingReqSentOk_  = true;
                    lastMissingReqSentMs_  = nowMs;
                    lastMissingReqSession_ = res.status.sessionId;
                    lastMissingReqChunk_   = res.status.nextMissingChunk;
                } else {
                    lastMissingReqSentOk_ = false;
                    queueOrScheduleOtaStatus(res.status);
                }
            }
        } else {
            lastMissingReqSentOk_ = false;
            queueOrScheduleOtaStatus(res.status);
        }
    }
}

void PoleMeshNode::handleOtaVerifyAck(const mesh::MeshPacket& pkt, uint32_t nowMs) {
    if (!codec_.isKeyConfigured()) {
        ++securityRejectCount_;
        ++authFailCount_;
        return;
    }
    mesh::RouteEnvelope env;
    const uint8_t* sealed = pkt.payload;
    uint8_t sealedLen     = pkt.payloadLen;
    if (mesh::unwrapRouteEnvelope(pkt.payload, pkt.payloadLen, env)) {
        sealed    = env.innerPayload;
        sealedLen = env.innerLen;
    }
    ota::OtaVerifyAckPlain ack;
    if (!ota::openOtaVerifyAck(codec_, sealed, sealedLen, pkt.originId, pkt.finalDestId, ack)) {
        ++securityRejectCount_;
        ++authFailCount_;
        return;
    }
    if (pkt.originId != mesh::kGatewayNodeId ||
        pkt.finalDestId != selfId_ ||
        ack.targetPoleId != selfId_ ||
        ack.ackStatus != static_cast<uint8_t>(ota::OtaVerifyAckStatus::CONFIRMED)) {
        ++securityRejectCount_;
        return;
    }

    if (otaPendingVerifySession_ == 0) {
        if (otaLastConfirmedSession_ != 0 && ack.sessionId == otaLastConfirmedSession_) {
            return; // Benign duplicate ACK for already-confirmed and cleaned session
        }
        ++securityRejectCount_;
        return;
    }

    if (ack.sessionId != otaPendingVerifySession_) {
        ++securityRejectCount_;
        return;
    }

    otaVerifyConfirmed_      = true;
    otaLastConfirmedSession_ = ack.sessionId;
    if (bootValidator_) {
        bootValidator_->onGatewayVerifyAcked(ack.sessionId);
    }

    if (otaSessionStore_) {
        if (otaSessionStore_->clearPendingSession()) {
            otaSessionStore_->clearPendingTargetPartition();
            otaPendingVerifySession_   = 0;
            otaNeedsNvsClear_          = false;
            otaVerifyTxAttempted_      = false;
            otaNvsClearRetryAttempted_ = false;
        } else {
            ++otaNvsClearFailCount_;
            otaNeedsNvsClear_          = true;
            otaNvsClearRetryAttempted_ = true;
            otaLastNvsClearAttemptMs_  = nowMs;
        }
    } else {
        otaPendingVerifySession_ = 0;
        otaNeedsNvsClear_        = false;
        otaVerifyTxAttempted_    = false;
    }
}

void PoleMeshNode::handleRelayCommand(const mesh::MeshPacket& pkt, uint32_t nowMs) {
    RelayCmdDiagTrace trace{};
    trace.packetId    = pkt.packetId;
    trace.keyPresent  = hasSuppliedMeshKey();
    trace.nonceStatus = codec_.nonceStatus();
    std::snprintf(trace.originResult, sizeof(trace.originResult), "SKIPPED");
    std::snprintf(trace.destResult, sizeof(trace.destResult), "SKIPPED");
    std::snprintf(trace.routeResult, sizeof(trace.routeResult), "SKIPPED");
    std::snprintf(trace.authResult, sizeof(trace.authResult), "SKIPPED");
    std::snprintf(trace.decision, sizeof(trace.decision), "SKIPPED");
    std::snprintf(trace.execStatus, sizeof(trace.execStatus), "SKIPPED");
    std::snprintf(trace.ackSealResult, sizeof(trace.ackSealResult), "NOT_ATTEMPTED");
    std::snprintf(trace.ackQueueResult, sizeof(trace.ackQueueResult), "NOT_QUEUED");
    std::snprintf(trace.ackTxResult, sizeof(trace.ackTxResult), "N/A");
    std::snprintf(trace.ackRetryStatus, sizeof(trace.ackRetryStatus), "NONE");

    auto finalizeTrace = [&]() {
        lastRelayCmdDiag_ = trace;
        emitRelayDiag();
    };

    auto applyAckResultToTrace = [&](RelayAckResult ackRes, uint32_t ackPktId) {
        trace.ackPacketId = ackPktId;
        switch (ackRes) {
            case RelayAckResult::QUEUED:
                std::snprintf(trace.ackSealResult, sizeof(trace.ackSealResult), "SEAL_OK");
                std::snprintf(trace.ackQueueResult, sizeof(trace.ackQueueResult), "QUEUED");
                std::snprintf(trace.ackTxResult, sizeof(trace.ackTxResult), "PENDING");
                std::snprintf(trace.ackRetryStatus, sizeof(trace.ackRetryStatus), "NONE");
                break;
            case RelayAckResult::DEFERRED_QUEUE_FULL:
                std::snprintf(trace.ackSealResult, sizeof(trace.ackSealResult), "SEAL_OK");
                std::snprintf(trace.ackQueueResult, sizeof(trace.ackQueueResult), "DEFERRED_Q_FULL");
                std::snprintf(trace.ackTxResult, sizeof(trace.ackTxResult), "PENDING");
                std::snprintf(trace.ackRetryStatus, sizeof(trace.ackRetryStatus), "RETAINED_Q_FULL");
                break;
            case RelayAckResult::NO_PARENT:
                std::snprintf(trace.ackSealResult, sizeof(trace.ackSealResult),
                              (ackPktId != 0) ? "SEAL_OK" : "NO_PARENT");
                std::snprintf(trace.ackQueueResult, sizeof(trace.ackQueueResult),
                              (ackPktId != 0) ? "DEFERRED_NO_PARENT" : "NOT_QUEUED");
                std::snprintf(trace.ackTxResult, sizeof(trace.ackTxResult),
                              (ackPktId != 0) ? "PENDING" : "N/A");
                std::snprintf(trace.ackRetryStatus, sizeof(trace.ackRetryStatus),
                              (ackPktId != 0) ? "RETAINED_NO_PARENT" : "NO_PARENT");
                break;
            case RelayAckResult::SECURITY_UNAVAILABLE:
                std::snprintf(trace.ackSealResult, sizeof(trace.ackSealResult), "SECURITY_UNAVAIL");
                std::snprintf(trace.ackQueueResult, sizeof(trace.ackQueueResult), "NOT_QUEUED");
                std::snprintf(trace.ackTxResult, sizeof(trace.ackTxResult), "N/A");
                break;
            case RelayAckResult::SEAL_FAILED:
                std::snprintf(trace.ackSealResult, sizeof(trace.ackSealResult), "SEAL_FAILED");
                std::snprintf(trace.ackQueueResult, sizeof(trace.ackQueueResult), "NOT_QUEUED");
                std::snprintf(trace.ackTxResult, sizeof(trace.ackTxResult), "N/A");
                break;
        }
    };

    // 1. Validate packet message type
    if (pkt.msgType != mesh::MeshMsgType::RELAY_CMD) {
        ++securityRejectCount_;
        lastSecurityRejectReason_ = "INVALID_MSG_TYPE";
        trace.cmdRxSeqNumber = relayCmdRxCount_;
        std::snprintf(trace.originResult, sizeof(trace.originResult), "INVALID_MSG_TYPE");
        emitDiag(PoleDiagEvent::RELAY_CMD_REJECTED_ROUTE, pkt.originId, 0, pkt.hopCount, 0, static_cast<uint8_t>(regState_));
        finalizeTrace();
        return;
    }
    ++relayCmdRxCount_;
    trace.cmdRxSeqNumber = relayCmdRxCount_;

    // 2. Verify packet origin is Gateway
    if (pkt.originId != mesh::kGatewayNodeId) {
        ++securityRejectCount_;
        lastSecurityRejectReason_ = "INVALID_ORIGIN";
        std::snprintf(trace.originResult, sizeof(trace.originResult), "INVALID_ORIGIN");
        emitDiag(PoleDiagEvent::RELAY_CMD_REJECTED_TARGET, pkt.originId, 0, pkt.hopCount, 0, static_cast<uint8_t>(regState_));
        finalizeTrace();
        return;
    }
    std::snprintf(trace.originResult, sizeof(trace.originResult), "OK");

    // 3. Verify final destination is this exact Pole
    if (pkt.finalDestId != selfId_) {
        ++securityRejectCount_;
        lastSecurityRejectReason_ = "FINAL_DEST_MISMATCH";
        std::snprintf(trace.destResult, sizeof(trace.destResult), "FINAL_DEST_MISMATCH");
        emitDiag(PoleDiagEvent::RELAY_CMD_REJECTED_TARGET, pkt.finalDestId, 0, pkt.hopCount, 0, static_cast<uint8_t>(regState_));
        finalizeTrace();
        return;
    }
    std::snprintf(trace.destResult, sizeof(trace.destResult), "OK");

    // 4. Unwrap and validate the route envelope
    mesh::RouteEnvelope env;
    if (!mesh::unwrapRouteEnvelope(pkt.payload, pkt.payloadLen, env) ||
        env.routeCursor >= env.routeLen ||
        static_cast<uint8_t>(env.routeCursor + 1) != env.routeLen ||
        env.hops[env.routeCursor] != selfId_) {
        ++securityRejectCount_;
        lastSecurityRejectReason_ = "INVALID_ROUTE_ENVELOPE";
        std::snprintf(trace.routeResult, sizeof(trace.routeResult), "INVALID_ROUTE");
        emitDiag(PoleDiagEvent::RELAY_CMD_REJECTED_ROUTE, pkt.originId, 0, pkt.hopCount, 0, static_cast<uint8_t>(regState_));
        finalizeTrace();
        return;
    }
    std::snprintf(trace.routeResult, sizeof(trace.routeResult), "OK");

    // 5. Verify AES-GCM authentication (reject missing key / non-ready NonceManager / bad tag)
    if (!codec_.isKeyConfigured()) {
        ++securityRejectCount_;
        ++relayCmdAuthFailCount_;
        ++authFailCount_;
        lastSecurityRejectReason_ = hasSuppliedMeshKey() ? "NONCE_MANAGER_NOT_READY" : "KEY_MISSING";
        std::snprintf(trace.authResult, sizeof(trace.authResult), "%s",
                      hasSuppliedMeshKey() ? "NONCE_NOT_READY" : "KEY_MISSING");
        emitDiag(PoleDiagEvent::RELAY_CMD_REJECTED_NO_KEY,
                 pkt.originId,
                 0,
                 pkt.hopCount,
                 static_cast<int16_t>(codec_.nonceStatus()),
                 static_cast<uint8_t>(regState_));
        finalizeTrace();
        return;
    }

    security::RelayCommandPlain cmd;
    if (!codec_.openRelayCommand(env.innerPayload, env.innerLen, pkt.originId, pkt.finalDestId, cmd)) {
        ++securityRejectCount_;
        ++relayCmdAuthFailCount_;
        ++authFailCount_;
        lastSecurityRejectReason_ = "AES_GCM_AUTH_FAILED";
        std::snprintf(trace.authResult, sizeof(trace.authResult), "AES_GCM_AUTH_FAILED");
        emitDiag(PoleDiagEvent::RELAY_CMD_REJECTED_AUTH_FAIL,
                 pkt.originId,
                 0,
                 pkt.hopCount,
                 static_cast<int16_t>(codec_.nonceStatus()),
                 static_cast<uint8_t>(regState_));
        finalizeTrace();
        return;
    }
    std::snprintf(trace.authResult, sizeof(trace.authResult), "OK");
    trace.authenticatedTargetId = cmd.targetPoleId;
    trace.commandId             = cmd.commandId;
    trace.seq                   = cmd.seq;

    // 6. Verify authenticated targetPoleId equals this Pole ID
    if (cmd.targetPoleId != selfId_) {
        ++securityRejectCount_;
        lastSecurityRejectReason_ = "TARGET_POLE_MISMATCH";
        std::snprintf(trace.decision, sizeof(trace.decision), "TARGET_MISMATCH");
        std::snprintf(trace.execStatus, sizeof(trace.execStatus), "REJECTED_TARGET");
        emitDiag(PoleDiagEvent::RELAY_CMD_REJECTED_TARGET,
                 cmd.targetPoleId,
                 0,
                 pkt.hopCount,
                 0,
                 static_cast<uint8_t>(regState_));
        uint32_t ackPktId = 0;
        const RelayAckResult ackRes = sendRelayAck(cmd.commandId,
                                                   cmd.seq,
                                                   security::AckExecStatus::REJECTED_TARGET,
                                                   relay_.currentState(),
                                                   relay_.readbackLevel(),
                                                   nowMs,
                                                   &ackPktId);
        applyAckResultToTrace(ackRes, ackPktId);
        finalizeTrace();
        return;
    }

    // 7. Validate command ID, SEQ, and action
    if (cmd.commandId == 0 || cmd.seq == 0 || cmd.action > 1) {
        ++securityRejectCount_;
        lastSecurityRejectReason_ = "INVALID_CMD_FIELDS";
        std::snprintf(trace.decision, sizeof(trace.decision), "INVALID_FIELDS");
        std::snprintf(trace.execStatus, sizeof(trace.execStatus), "REJECTED_TARGET");
        emitDiag(PoleDiagEvent::RELAY_CMD_REJECTED_TARGET,
                 cmd.targetPoleId,
                 0,
                 pkt.hopCount,
                 0,
                 static_cast<uint8_t>(regState_));
        if (cmd.commandId != 0 && cmd.seq != 0) {
            uint32_t ackPktId = 0;
            const RelayAckResult ackRes = sendRelayAck(cmd.commandId,
                                                       cmd.seq,
                                                       security::AckExecStatus::REJECTED_TARGET,
                                                       relay_.currentState(),
                                                       relay_.readbackLevel(),
                                                       nowMs,
                                                       &ackPktId);
            applyAckResultToTrace(ackRes, ackPktId);
        }
        finalizeTrace();
        return;
    }

    // 8. Check duplicate / conflicting / stale command
    if (hasLastRelayCmd_ && cmd.commandId == lastRelayCommandId_ && cmd.seq == lastRelayCmdSeq_) {
        if (cmd.action == lastRelayCmdAction_) {
            // Identical retransmission: resend previously stored result without re-executing GPIO
            std::snprintf(trace.decision, sizeof(trace.decision), "DUPLICATE_RESEND");
            std::snprintf(trace.execStatus, sizeof(trace.execStatus),
                          lastRelayExecStatus_ == security::AckExecStatus::OK
                              ? "CACHED_OK"
                              : (lastRelayExecStatus_ == security::AckExecStatus::RELAY_UNCONFIGURED
                                     ? "RELAY_UNCONFIGURED"
                                     : "CACHED_FAIL"));
            emitDiag(PoleDiagEvent::RELAY_CMD_DUPLICATE_RESEND,
                     selfId_,
                     0,
                     selection_.hopCount,
                     static_cast<int16_t>(lastRelayGpioReadback_),
                     static_cast<uint8_t>(lastRelayExecStatus_));
            uint32_t ackPktId = 0;
            const RelayAckResult ackRes = sendRelayAck(cmd.commandId,
                                                       cmd.seq,
                                                       lastRelayExecStatus_,
                                                       lastRelayAckState_,
                                                       lastRelayGpioReadback_,
                                                       nowMs,
                                                       &ackPktId);
            applyAckResultToTrace(ackRes, ackPktId);
            finalizeTrace();
            return;
        }
        // Conflicting duplicate (same commandId & seq, different action)
        ++staleSeqRejectCount_;
        std::snprintf(trace.decision, sizeof(trace.decision), "CONFLICT_STALE");
        std::snprintf(trace.execStatus, sizeof(trace.execStatus), "REJECTED_STALE_SEQ");
        emitDiag(PoleDiagEvent::RELAY_CMD_REJECTED_STALE_SEQ,
                 selfId_,
                 0,
                 selection_.hopCount,
                 0,
                 static_cast<uint8_t>(regState_));
        uint32_t ackPktId = 0;
        const RelayAckResult ackRes = sendRelayAck(cmd.commandId,
                                                   cmd.seq,
                                                   security::AckExecStatus::REJECTED_STALE_SEQ,
                                                   relay_.currentState(),
                                                   relay_.readbackLevel(),
                                                   nowMs,
                                                   &ackPktId);
        applyAckResultToTrace(ackRes, ackPktId);
        finalizeTrace();
        return;
    }

    if (hasLastRelayCmd_ &&
        ((cmd.commandId == lastRelayCommandId_ && cmd.seq != lastRelayCmdSeq_) ||
         (cmd.seq == lastRelayCmdSeq_ && cmd.commandId != lastRelayCommandId_))) {
        // Conflicting duplicate command ID or SEQ reuse
        ++staleSeqRejectCount_;
        std::snprintf(trace.decision, sizeof(trace.decision), "CONFLICT_STALE");
        std::snprintf(trace.execStatus, sizeof(trace.execStatus), "REJECTED_STALE_SEQ");
        emitDiag(PoleDiagEvent::RELAY_CMD_REJECTED_STALE_SEQ,
                 selfId_,
                 0,
                 selection_.hopCount,
                 0,
                 static_cast<uint8_t>(regState_));
        uint32_t ackPktId = 0;
        const RelayAckResult ackRes = sendRelayAck(cmd.commandId,
                                                   cmd.seq,
                                                   security::AckExecStatus::REJECTED_STALE_SEQ,
                                                   relay_.currentState(),
                                                   relay_.readbackLevel(),
                                                   nowMs,
                                                   &ackPktId);
        applyAckResultToTrace(ackRes, ackPktId);
        finalizeTrace();
        return;
    }

    if (cmd.seq <= highestProcessedSeq_) {
        ++staleSeqRejectCount_;
        std::snprintf(trace.decision, sizeof(trace.decision), "STALE_SEQ");
        std::snprintf(trace.execStatus, sizeof(trace.execStatus), "REJECTED_STALE_SEQ");
        emitDiag(PoleDiagEvent::RELAY_CMD_REJECTED_STALE_SEQ,
                 selfId_,
                 0,
                 selection_.hopCount,
                 0,
                 static_cast<uint8_t>(regState_));
        uint32_t ackPktId = 0;
        const RelayAckResult ackRes = sendRelayAck(cmd.commandId,
                                                   cmd.seq,
                                                   security::AckExecStatus::REJECTED_STALE_SEQ,
                                                   relay_.currentState(),
                                                   relay_.readbackLevel(),
                                                   nowMs,
                                                   &ackPktId);
        applyAckResultToTrace(ackRes, ackPktId);
        finalizeTrace();
        return;
    }

    std::snprintf(trace.decision, sizeof(trace.decision), "NEW");

    // 9-11. Check Relay GPIO & explicit polarity configuration, execute only if valid, and read actual GPIO level
    const RelayApplyResult applied = relay_.applyCommand(cmd.action != 0);

    // Preserve monotonic SEQ & duplicate protection even when hardware execution is rejected
    highestProcessedSeq_   = cmd.seq;
    hasLastRelayCmd_       = true;
    lastRelayCommandId_    = cmd.commandId;
    lastRelayCmdSeq_       = cmd.seq;
    lastRelayCmdAction_    = cmd.action;
    lastRelayExecStatus_   = applied.execStatus;
    lastRelayAckState_     = applied.relayState;
    lastRelayGpioReadback_ = applied.gpioReadback;

    if (applied.execStatus == security::AckExecStatus::OK) {
        lastExecutedSeq_ = cmd.seq;
        desiredRelayOn_  = cmd.action ? 1 : 0;
        ++relayExecSuccessCount_;
        std::snprintf(trace.execStatus, sizeof(trace.execStatus), "OK(%s)", cmd.action ? "ON" : "OFF");
        emitDiag(PoleDiagEvent::RELAY_CMD_EXEC_OK,
                 selfId_,
                 0,
                 selection_.hopCount,
                 static_cast<int16_t>(applied.gpioReadback),
                 static_cast<uint8_t>(applied.relayState));
    } else {
        ++relayExecFailCount_;
        if (!relay_.isPolarityConfirmed()) {
            desiredRelayOn_ = -1;
        }
        const char* errName = "EXEC_FAILED";
        if (applied.execStatus == security::AckExecStatus::RELAY_UNCONFIGURED) {
            errName = "RELAY_UNCONFIGURED";
        } else if (applied.execStatus == security::AckExecStatus::INVALID_GPIO) {
            errName = "INVALID_GPIO";
        } else if (applied.execStatus == security::AckExecStatus::GPIO_READBACK_MISMATCH) {
            errName = "GPIO_READBACK_MISMATCH";
        }
        std::snprintf(trace.execStatus, sizeof(trace.execStatus), "%s", errName);
        emitDiag(applied.execStatus == security::AckExecStatus::RELAY_UNCONFIGURED
                     ? PoleDiagEvent::RELAY_CMD_UNCONFIGURED
                     : PoleDiagEvent::RELAY_CMD_EXEC_FAILED,
                 selfId_,
                 0,
                 selection_.hopCount,
                 static_cast<int16_t>(applied.gpioReadback),
                 static_cast<uint8_t>(applied.execStatus));
    }

    // 12. Generate authenticated destination RELAY_ACK
    uint32_t ackPktId = 0;
    const RelayAckResult ackRes = sendRelayAck(cmd.commandId,
                                               cmd.seq,
                                               applied.execStatus,
                                               applied.relayState,
                                               applied.gpioReadback,
                                               nowMs,
                                               &ackPktId);
    applyAckResultToTrace(ackRes, ackPktId);
    finalizeTrace();
}

void PoleMeshNode::handleScheduleSet(const mesh::MeshPacket& pkt, uint32_t nowMs) {
    if (!codec_.isKeyConfigured()) {
        ++securityRejectCount_;
        ++authFailCount_;
        return;
    }
    mesh::RouteEnvelope env;
    const uint8_t* sealed = pkt.payload;
    uint8_t sealedLen     = pkt.payloadLen;
    if (mesh::unwrapRouteEnvelope(pkt.payload, pkt.payloadLen, env)) {
        sealed    = env.innerPayload;
        sealedLen = env.innerLen;
    }
    security::ScheduleSetPlain sp;
    if (!codec_.openScheduleSet(sealed, sealedLen, pkt.originId, pkt.finalDestId, sp)) {
        ++securityRejectCount_;
        ++authFailCount_;
        return;
    }
    security::ScheduleAckPlain ack{};
    ack.poleId      = selfId_;
    ack.scheduleSeq = sp.scheduleSeq;
    if (pkt.originId != mesh::kGatewayNodeId || sp.targetPoleId != selfId_) {
        ++securityRejectCount_;
        ack.status = 2;
        sendScheduleAck(ack);
        return;
    }
    if (sp.scheduleSeq <= scheduler_.schedule().scheduleSeq) {
        ++staleSeqRejectCount_;
        ack.status = 1;
        sendScheduleAck(ack);
        return;
    }

    PoleSchedule nextSched;
    nextSched.enabled     = (sp.enabled != 0);
    nextSched.onHour      = sp.onHour;
    nextSched.onMinute    = sp.onMinute;
    nextSched.offHour     = sp.offHour;
    nextSched.offMinute   = sp.offMinute;
    nextSched.scheduleSeq = sp.scheduleSeq;

    std::string err;
    if (!validatePoleSchedule(nextSched, err)) {
        ack.status = 3;
        sendScheduleAck(ack);
        return;
    }

    scheduler_.setSchedule(nextSched);
    evaluateSchedule(nowMs);

    ack.status    = 0;
    ack.enabled   = nextSched.enabled ? 1 : 0;
    ack.onHour    = nextSched.onHour;
    ack.onMinute  = nextSched.onMinute;
    ack.offHour   = nextSched.offHour;
    ack.offMinute = nextSched.offMinute;
    sendScheduleAck(ack);
}

void PoleMeshNode::handleLocalDestination(const mesh::MeshPacket& pkt,
                                          int16_t rxRssi,
                                          float rxSnrDb,
                                          uint32_t nowMs) {
    if (pkt.msgType == mesh::MeshMsgType::ROUTE_ASSIGN) {
        if (pkt.originId != mesh::kGatewayNodeId) {
            ++securityRejectCount_;
            ++authFailCount_;
            ++routeAssignRejectedCount_;
            lastSecurityRejectReason_ = "ROUTE_ASSIGN_BAD_ORIGIN";
            std::snprintf(lastRouteAssignStateStr_, sizeof(lastRouteAssignStateStr_), "REJECTED");
            return;
        }
        mesh::RouteEnvelope env;
        const uint8_t* inner = pkt.payload;
        uint8_t innerLen     = pkt.payloadLen;
        if (mesh::unwrapRouteEnvelope(pkt.payload, pkt.payloadLen, env)) {
            if (env.routeLen == 0 ||
                env.routeCursor >= env.routeLen ||
                env.hops[env.routeLen - 1] != selfId_) {
                ++securityRejectCount_;
                ++routeAssignRejectedCount_;
                lastSecurityRejectReason_ = "ROUTE_ASSIGN_INVALID_ENV";
                std::snprintf(lastRouteAssignStateStr_, sizeof(lastRouteAssignStateStr_), "REJECTED");
                return;
            }
            inner    = env.innerPayload;
            innerLen = env.innerLen;
        }
        mesh::RouteAssignPayload assign;
        if (mesh::decodeRouteAssign(inner, innerLen, assign)) {
            const bool validState =
                (assign.regState <= static_cast<uint8_t>(mesh::RegStateWire::DELETED)) &&
                (assign.assignedParentId != selfId_);

            if (validState &&
                assign.epoch != 0 &&
                hasLastRouteAssign_ &&
                lastRouteAssignEpoch_ != 0 &&
                assign.epoch < lastRouteAssignEpoch_) {
                ++routeAssignStaleRejectedCount_;
                ++routeAssignRejectedCount_;
                std::snprintf(lastRouteAssignStateStr_, sizeof(lastRouteAssignStateStr_), "STALE_REJECTED");
                return;
            }

            const bool isDuplicateSameEpoch =
                validState &&
                hasLastRouteAssign_ &&
                assign.epoch != 0 &&
                assign.epoch == lastRouteAssignEpoch_ &&
                assign.regState == static_cast<uint8_t>(regState_) &&
                assign.assignedParentId == lastRouteAssignParentId_;

            ++routeAssignRxCount_;
            if (validState && assign.epoch != 0) {
                lastRouteAssignEpoch_ = assign.epoch;
            }

            if (validState) {
                ++routeAssignAcceptedCount_;
                if (!isDuplicateSameEpoch) {
                    const auto prevState = regState_;
                    regState_ = static_cast<mesh::RegStateWire>(assign.regState);
                    hasLastRouteAssign_      = true;
                    lastRouteAssignRegState_ = assign.regState;
                    lastRouteAssignParentId_ = assign.assignedParentId;
                    if (prevState != mesh::RegStateWire::ACTIVE &&
                        regState_ == mesh::RegStateWire::ACTIVE) {
                        lastBeaconMs_           = 0; // Allow immediate POLE_BEACON after activation
                        lastHeartbeatMs_        = 0; // Promptly report live Online + Relay Output state
                        heartbeatRetryPending_  = false;
                        heartbeatRetryAttempts_ = 0;
                        if (cfg_.txStaggerMs > 0) {
                            hasHeartbeatWindowGate_ = true;
                            heartbeatNotBeforeMs_   = nowMs + 250UL + std::min<uint32_t>(cfg_.txStaggerMs, 1200UL);
                        }
                    }
                    const char* stateLabel =
                        (regState_ == mesh::RegStateWire::ACTIVE)
                            ? "ACTIVE"
                            : ((regState_ == mesh::RegStateWire::DELETED) ? "DELETED" : "PENDING");
                    std::snprintf(lastRouteAssignStateStr_, sizeof(lastRouteAssignStateStr_), "%s", stateLabel);
                    emitDiag(PoleDiagEvent::ROUTE_ASSIGN_RX,
                             assign.assignedParentId,
                             selection_.backupParentId,
                             selection_.hopCount,
                             selection_.primaryRssi,
                             assign.regState);
                }
            } else {
                ++routeAssignRejectedCount_;
                std::snprintf(lastRouteAssignStateStr_, sizeof(lastRouteAssignStateStr_), "REJECTED");
            }

            const uint64_t replyNextHop = selection_.hasParent ? selection_.primaryParentId : pkt.prevHopId;
            if (!isDuplicateSameEpoch || !hasQueuedOrPendingSelfRouteAck(assign.epoch, nowMs)) {
                mesh::RouteAssignAckPayload ack{};
                ack.poleId          = selfId_;
                ack.appliedParentId = selection_.hasParent ? selection_.primaryParentId : assign.assignedParentId;
                ack.routeEpoch      = assign.epoch;
                ack.appliedRegState = static_cast<uint8_t>(regState_);
                ack.hopCount        = selection_.hopCount;
                ack.routeApplyOk    = validState ? 1 : 0;

                mesh::MeshPacket ackPkt{};
                ackPkt.msgType     = mesh::MeshMsgType::ROUTE_ASSIGN_ACK;
                ackPkt.originId    = selfId_;
                ackPkt.finalDestId = mesh::kGatewayNodeId;
                ackPkt.prevHopId   = selfId_;
                ackPkt.nextHopId   = replyNextHop;
                ackPkt.packetId    = nextPacketId_++;
                ackPkt.hopCount    = 0;
                ackPkt.maxHops     = mesh::kMaxMeshHops;
                if (mesh::encodeRouteAssignAck(ack, ackPkt.payload, sizeof(ackPkt.payload), ackPkt.payloadLen)) {
                    lastRouteAssignAckPacketId_ = ackPkt.packetId;
                    if (replyNextHop == 0) {
                        retainRouteAckForRetry(ackPkt,
                                               assign.epoch,
                                               false /* needsFreshPacketId */,
                                               false /* wasAlreadyCounted */,
                                               nowMs,
                                               0,
                                               nowMs + 100UL);
                        std::snprintf(lastRouteAssignAckQueueResult_, sizeof(lastRouteAssignAckQueueResult_),
                                      "DEFERRED_NO_PARENT");
                        std::snprintf(lastRouteAssignAckTxResult_, sizeof(lastRouteAssignAckTxResult_),
                                      "PENDING_NO_PARENT");
                    } else if (enqueueTx(ackPkt, true, 0)) {
                        ++routeAssignAckEnqueuedCount_;
                        std::snprintf(lastRouteAssignAckQueueResult_, sizeof(lastRouteAssignAckQueueResult_),
                                      "ENQUEUED");
                        std::snprintf(lastRouteAssignAckTxResult_, sizeof(lastRouteAssignAckTxResult_),
                                      "PENDING");
                    } else {
                        ++routeAssignAckQueueFullCount_;
                        retainRouteAckForRetry(ackPkt,
                                               assign.epoch,
                                               false /* needsFreshPacketId */,
                                               false /* wasAlreadyCounted */,
                                               nowMs,
                                               0,
                                               nowMs + 100UL);
                        std::snprintf(lastRouteAssignAckQueueResult_, sizeof(lastRouteAssignAckQueueResult_),
                                      "QUEUE_FULL");
                        std::snprintf(lastRouteAssignAckTxResult_, sizeof(lastRouteAssignAckTxResult_),
                                      "PENDING_RETRY");
                        emitDiag(PoleDiagEvent::ROUTE_ASSIGN_ACK_QUEUE_FULL_RETAINED,
                                 replyNextHop,
                                 0,
                                 selection_.hopCount,
                                 static_cast<int16_t>(pendingRouteAcks_.size()),
                                 static_cast<uint8_t>(regState_));
                    }
                }
            }
        }
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::RELAY_CMD) {
        handleRelayCommand(pkt, nowMs);
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::SCHEDULE_SET) {
        handleScheduleSet(pkt, nowMs);
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::OTA_META) {
        handleOtaMeta(pkt);
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::OTA_CHUNK) {
        handleOtaChunk(pkt, nowMs);
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::OTA_VERIFY_ACK) {
        handleOtaVerifyAck(pkt, nowMs);
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::TIME_SYNC_RESP) {
        mesh::RouteEnvelope env;
        const uint8_t* inner = pkt.payload;
        uint8_t innerLen     = pkt.payloadLen;
        if (mesh::unwrapRouteEnvelope(pkt.payload, pkt.payloadLen, env)) {
            inner    = env.innerPayload;
            innerLen = env.innerLen;
        }
        mesh::TimeSyncRespPayload resp;
        if (mesh::decodeTimeSyncResp(inner, innerLen, resp) &&
            resp.timeValid == 1 &&
            resp.unixEpochSec >= 1700000000UL) {
            syncedEpochSec_ = resp.unixEpochSec;
            tzOffsetSec_    = resp.tzOffsetSec;
            syncedAtMs_     = nowMs;
            timeValid_      = true;
            evaluateSchedule(nowMs);
        }
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::MESH_PING) {
        mesh::RouteEnvelope env;
        const uint8_t* inner = pkt.payload;
        uint8_t innerLen     = pkt.payloadLen;
        if (mesh::unwrapRouteEnvelope(pkt.payload, pkt.payloadLen, env)) {
            inner    = env.innerPayload;
            innerLen = env.innerLen;
        }
        mesh::MeshPingPayload ping;
        if (!mesh::decodeMeshPing(inner, innerLen, ping) || !selection_.hasParent) {
            return;
        }

        mesh::MeshPongPayload pong;
        pong.nonce      = ping.nonce;
        pong.echoTimeMs = ping.timestampMs;
        pong.parentId   = selection_.primaryParentId;
        pong.hopCount   = selection_.hopCount;
        pong.rssi       = rxRssi;
        pong.snrX4      = static_cast<int8_t>(std::lround(rxSnrDb * 4.0f));
        pong.linkScore  = selection_.primaryLinkScore;

        mesh::MeshPacket reply;
        reply.msgType     = mesh::MeshMsgType::MESH_PONG;
        reply.originId    = selfId_;
        reply.finalDestId = mesh::kGatewayNodeId;
        reply.prevHopId   = selfId_;
        reply.nextHopId   = selection_.primaryParentId;
        reply.packetId    = nextPacketId_++;
        reply.hopCount    = 0;
        reply.maxHops     = mesh::kMaxMeshHops;
        if (mesh::encodeMeshPong(pong, reply.payload, sizeof(reply.payload), reply.payloadLen)) {
            if (enqueueTx(reply, true)) {
                ++pongSentCount_;
            }
        }
    }
}

void PoleMeshNode::forwardUpstream(const mesh::MeshPacket& pkt, uint32_t nowMs) {
    if (regState_ != mesh::RegStateWire::ACTIVE) {
        ++forwardedBlockedNonActiveCount_;
        return;
    }
    if (pkt.hopCount + 1 >= pkt.maxHops) {
        return;
    }
    const bool isRelayAck = (pkt.msgType == mesh::MeshMsgType::RELAY_ACK);
    const bool highPrio = (pkt.msgType == mesh::MeshMsgType::OTA_STATUS ||
                           pkt.msgType == mesh::MeshMsgType::RELAY_ACK ||
                           pkt.msgType == mesh::MeshMsgType::ROUTE_ASSIGN_ACK ||
                           pkt.msgType == mesh::MeshMsgType::SCHEDULE_ACK);
    const bool isRouteAssignAck = (pkt.msgType == mesh::MeshMsgType::ROUTE_ASSIGN_ACK);
    if (!selection_.hasParent || selection_.primaryParentId == 0) {
        if (isRelayAck) {
            ++relayParentUnavailableCount_;
            mesh::MeshPacket deferred = pkt;
            deferred.prevHopId = selfId_;
            deferred.nextHopId = 0;
            deferred.hopCount  = static_cast<uint8_t>(pkt.hopCount + 1);
            retainRelayAckForRetry(deferred, false, false, nowMs);
            emitDiag(PoleDiagEvent::RELAY_ACK_FWD_QUEUE_FULL_RETAINED,
                     pkt.originId,
                     0,
                     deferred.hopCount,
                     static_cast<int16_t>(pendingRelayAcks_.size()),
                     static_cast<uint8_t>(regState_));
        } else if (isRouteAssignAck) {
            mesh::RouteAssignAckPayload ackPayload{};
            const uint32_t ep = mesh::decodeRouteAssignAck(pkt.payload, pkt.payloadLen, ackPayload)
                ? ackPayload.routeEpoch : 0;
            mesh::MeshPacket deferred = pkt;
            deferred.prevHopId = selfId_;
            deferred.nextHopId = 0;
            deferred.hopCount  = static_cast<uint8_t>(pkt.hopCount + 1);
            retainRouteAckForRetry(deferred, ep, false, false, nowMs, 0, nowMs + 100UL);
        }
        return;
    }
    if (selection_.primaryParentId == pkt.prevHopId) {
        return;
    }
    mesh::MeshPacket fwd = pkt;
    fwd.prevHopId = selfId_;
    fwd.nextHopId = selection_.primaryParentId;
    fwd.hopCount  = static_cast<uint8_t>(pkt.hopCount + 1);
    if (enqueueTx(fwd, highPrio)) {
        ++forwardedCount_;
    } else if (isRelayAck) {
        ++relayAckForwardQueueFullCount_;
        retainRelayAckForRetry(fwd, false, false, nowMs);
        emitDiag(PoleDiagEvent::RELAY_ACK_FWD_QUEUE_FULL_RETAINED,
                 pkt.originId,
                 0,
                 fwd.hopCount,
                 static_cast<int16_t>(pendingRelayAcks_.size()),
                 static_cast<uint8_t>(regState_));
    } else if (isRouteAssignAck) {
        mesh::RouteAssignAckPayload ackPayload{};
        const uint32_t ep = mesh::decodeRouteAssignAck(pkt.payload, pkt.payloadLen, ackPayload)
            ? ackPayload.routeEpoch : 0;
        retainRouteAckForRetry(fwd, ep, false, false, nowMs, 0, nowMs + 100UL);
    }
}

void PoleMeshNode::forwardDownstream(const mesh::MeshPacket& pkt) {
    if (regState_ != mesh::RegStateWire::ACTIVE) {
        ++forwardedBlockedNonActiveCount_;
        return;
    }
    if (pkt.hopCount + 1 >= pkt.maxHops) {
        return;
    }
    mesh::RouteEnvelope env;
    if (!mesh::unwrapRouteEnvelope(pkt.payload, pkt.payloadLen, env)) {
        return;
    }
    if (env.hops[env.routeCursor] != selfId_) {
        return;
    }
    uint64_t nextHop = 0;
    if (!mesh::advanceRouteEnvelope(env, nextHop) || nextHop == 0 || nextHop == pkt.prevHopId) {
        return;
    }

    mesh::MeshPacket fwd = pkt;
    fwd.prevHopId = selfId_;
    fwd.nextHopId = nextHop;
    fwd.hopCount  = static_cast<uint8_t>(pkt.hopCount + 1);
    fwd.payload[1] = env.routeCursor;
    const bool highPrio = (pkt.msgType == mesh::MeshMsgType::RELAY_CMD ||
                           pkt.msgType == mesh::MeshMsgType::ROUTE_ASSIGN ||
                           pkt.msgType == mesh::MeshMsgType::SCHEDULE_SET ||
                           pkt.msgType == mesh::MeshMsgType::OTA_VERIFY_ACK);
    if (enqueueTx(fwd, highPrio)) {
        ++forwardedCount_;
    }
}

void PoleMeshNode::onReceivePacket(const mesh::MeshPacket& pkt,
                                   int16_t rxRssi,
                                   float rxSnrDb,
                                   uint32_t nowMs) {
    hasLastRxPacket_    = true;
    lastRxRssi_         = rxRssi;
    lastRxSnrDb_        = rxSnrDb;
    lastRxMs_           = nowMs;
    hasLastDecodedMsg_  = true;
    lastDecodedMsgType_ = static_cast<uint8_t>(pkt.msgType);

    if (pkt.originId == selfId_) {
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::GATEWAY_BEACON) {
        ++decodedGatewayBeaconCount_;
        if (pkt.originId != mesh::kGatewayNodeId) {
            ++gatewayBeaconRejectOriginCount_;
            return;
        }
        if (pkt.nextHopId != mesh::kBroadcastNodeId && pkt.nextHopId != selfId_) {
            ++gatewayBeaconRejectNextHopCount_;
            return;
        }
        mesh::GatewayBeaconPayload bp;
        if (!mesh::decodeGatewayBeacon(pkt.payload, pkt.payloadLen, bp)) {
            ++gatewayBeaconPayloadDecodeFailCount_;
            return;
        }
        ++gatewayBeaconValidCount_;
        ++gatewayBeaconRxCount_;
        lastGatewayBeaconMs_ = nowMs;
        emitDiag(PoleDiagEvent::GATEWAY_BEACON_RX,
                 mesh::kGatewayNodeId,
                 selection_.backupParentId,
                 0,
                 rxRssi,
                 static_cast<uint8_t>(regState_));
        neighbors_.observeBeacon(selfId_,
                                 mesh::kGatewayNodeId,
                                 0,
                                 0,
                                 100,
                                 rxRssi,
                                 rxSnrDb,
                                 nowMs);
        evaluateParents(nowMs);
        if (!selection_.hasParent) {
            ++validBeaconNoParentCount_;
        }
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::POLE_BEACON) {
        mesh::PoleBeaconPayload bp;
        if (mesh::decodePoleBeacon(pkt.payload, pkt.payloadLen, bp)) {
            if (bp.regState != static_cast<uint8_t>(mesh::RegStateWire::ACTIVE)) {
                ++ineligibleParentRejectCount_;
                if (neighbors_.removeNeighbor(pkt.originId)) {
                    evaluateParents(nowMs);
                }
                return;
            }
            neighbors_.observeBeacon(selfId_,
                                     pkt.originId,
                                     bp.parentId,
                                     bp.hopCount,
                                     bp.pathScore,
                                     rxRssi,
                                     rxSnrDb,
                                     nowMs);
            evaluateParents(nowMs);
            if (!selection_.hasParent) {
                ++validBeaconNoParentCount_;
            }
        }
        return;
    }

    if (pkt.nextHopId != selfId_) {
        return;
    }

    if (dedup_.seenAndRecord(pkt.originId, pkt.packetId)) {
        ++duplicatePacketCount_;
        return;
    }

    neighbors_.reportTxSuccess(pkt.prevHopId, nowMs);

    // Track direct child heartbeats/reports forwarded through this Parent
    if (pkt.prevHopId == pkt.originId && pkt.originId > mesh::kGatewayNodeId) {
        noteDirectChildHeard(pkt.originId, nowMs);
    }

    if (pkt.finalDestId == selfId_) {
        handleLocalDestination(pkt, rxRssi, rxSnrDb, nowMs);
        return;
    }

    if (pkt.finalDestId == mesh::kGatewayNodeId) {
        forwardUpstream(pkt, nowMs);
    } else {
        forwardDownstream(pkt);
    }
}

bool PoleMeshNode::ingestRawFrame(const uint8_t* frame,
                                  size_t len,
                                  int16_t rxRssi,
                                  float rxSnrDb,
                                  uint32_t nowMs) {
    ++rawRxPacketCount_;
    rawRxByteCount_ += static_cast<uint32_t>(len);
    hasLastRxPacket_ = true;
    lastRxRssi_      = rxRssi;
    lastRxSnrDb_     = rxSnrDb;
    lastRxMs_        = nowMs;

    mesh::MeshPacket pkt;
    mesh::PacketDecodeDetail detail{};
    if (!mesh::decodePacketDetailed(frame, len, pkt, &detail)) {
        ++packetDecodeFailCount_;
        lastDecodeStatus_          = detail.status;
        lastDecodeObservedVersion_ = detail.observedVersion;
        lastDecodeObservedMagic_   = detail.observedMagic;
        switch (detail.status) {
            case mesh::PacketDecodeStatus::NULL_OR_ZERO_LEN:
                ++decodeNullOrZeroCount_;
                break;
            case mesh::PacketDecodeStatus::TOO_SHORT:
                ++decodeTooShortCount_;
                break;
            case mesh::PacketDecodeStatus::TOO_LONG:
                ++decodeTooLongCount_;
                break;
            case mesh::PacketDecodeStatus::INVALID_MAGIC:
                ++decodeInvalidMagicCount_;
                break;
            case mesh::PacketDecodeStatus::WRONG_PROTOCOL_VERSION:
                ++wrongProtocolVersionCount_;
                break;
            case mesh::PacketDecodeStatus::WRONG_PAYLOAD_LEN:
                ++decodeWrongPayloadLenCount_;
                break;
            case mesh::PacketDecodeStatus::CRC16_FAIL:
                ++decodeCrc16FailCount_;
                break;
            default:
                break;
        }
        return false;
    }
    lastDecodeStatus_          = mesh::PacketDecodeStatus::OK;
    lastDecodeObservedVersion_ = pkt.version;
    lastDecodeObservedMagic_   = pkt.magic;
    ++packetDecodeOkCount_;
    onReceivePacket(pkt, rxRssi, rxSnrDb, nowMs);
    return true;
}

bool PoleMeshNode::parentAgeMs(uint32_t nowMs, uint32_t& outAgeMs) const {
    if (!selection_.hasParent || selection_.primaryParentId == 0) {
        outAgeMs = 0;
        return false;
    }
    const auto* entry = neighbors_.find(selection_.primaryParentId);
    if (!entry) {
        outAgeMs = 0;
        return false;
    }
    outAgeMs = (nowMs >= entry->lastHeardMs) ? (nowMs - entry->lastHeardMs) : 0;
    return true;
}

bool PoleMeshNode::lastDiscoveryAgeMs(uint32_t nowMs, uint32_t& outAgeMs) const {
    if (!hasLastDiscoveryTxCompleted_) {
        outAgeMs = 0;
        return false;
    }
    outAgeMs = (nowMs >= lastDiscoveryTxCompletedMs_) ? (nowMs - lastDiscoveryTxCompletedMs_) : 0;
    return true;
}

const char* PoleMeshNode::parentTimeoutStatus(uint32_t nowMs) const {
    uint32_t ageMs = 0;
    if (!selection_.hasParent) {
        if (parentLossCount_ > 0) {
            return "TIMED_OUT";
        }
        const auto* gw = neighbors_.find(mesh::kGatewayNodeId);
        if (gw && (nowMs - gw->lastHeardMs) > cfg_.neighborTimeoutMs) {
            return "TIMED_OUT";
        }
        return "NO_PARENT";
    }
    if (parentAgeMs(nowMs, ageMs) && ageMs > cfg_.neighborTimeoutMs) {
        return "TIMED_OUT";
    }
    return "ACTIVE";
}

const char* meshMsgTypeToString(uint8_t msgType) {
    switch (static_cast<mesh::MeshMsgType>(msgType)) {
        case mesh::MeshMsgType::GATEWAY_BEACON:   return "GATEWAY_BEACON";
        case mesh::MeshMsgType::POLE_BEACON:      return "POLE_BEACON";
        case mesh::MeshMsgType::DISCOVERY_REPORT: return "DISCOVERY_REPORT";
        case mesh::MeshMsgType::ROUTE_ASSIGN:     return "ROUTE_ASSIGN";
        case mesh::MeshMsgType::MESH_PING:        return "MESH_PING";
        case mesh::MeshMsgType::MESH_PONG:        return "MESH_PONG";
        case mesh::MeshMsgType::RELAY_CMD:        return "RELAY_CMD";
        case mesh::MeshMsgType::RELAY_ACK:        return "RELAY_ACK";
        case mesh::MeshMsgType::HEARTBEAT:        return "HEARTBEAT";
        case mesh::MeshMsgType::CHILD_STATUS:     return "CHILD_STATUS";
        case mesh::MeshMsgType::TIME_SYNC_REQ:    return "TIME_SYNC_REQ";
        case mesh::MeshMsgType::TIME_SYNC_RESP:   return "TIME_SYNC_RESP";
        case mesh::MeshMsgType::SCHEDULE_SET:     return "SCHEDULE_SET";
        case mesh::MeshMsgType::SCHEDULE_ACK:     return "SCHEDULE_ACK";
        case mesh::MeshMsgType::OTA_META:         return "OTA_META";
        case mesh::MeshMsgType::OTA_CHUNK:        return "OTA_CHUNK";
        case mesh::MeshMsgType::OTA_STATUS:       return "OTA_STATUS";
        case mesh::MeshMsgType::OTA_VERIFY_ACK:   return "OTA_VERIFY_ACK";
        case mesh::MeshMsgType::ROUTE_ASSIGN_ACK: return "ROUTE_ASSIGN_ACK";
        default:                                  return "UNKNOWN";
    }
}

std::string formatPoleLoraDiagLine(const PoleMeshNode& node, const PoleLoraDiagContext& ctx) {
    char ageBuf[24];
    uint32_t ageMs = 0;
    if (node.parentAgeMs(ctx.nowMs, ageMs)) {
        std::snprintf(ageBuf, sizeof(ageBuf), "%lu", static_cast<unsigned long>(ageMs));
    } else {
        std::snprintf(ageBuf, sizeof(ageBuf), "NONE");
    }

    const std::string protoCompat = mesh::formatProtocolCompatSummary();
    char buf[4096];
    std::snprintf(buf,
                  sizeof(buf),
                  "[PoleLoraDiag] pole_id=%s fw_version=%s protocol_version=%u protocol_compat=%s lora_init=%s "
                  "pole_pins=NSS:%d,RST:%d,DIO0:%d,SCK:%d,MISO:%d,MOSI:%d "
                  "freq_hz=%ld sf=%u bw_hz=%ld cr=4/%u preamble=%u crc=%s tx_dbm=%u sync_word=0x%02X header=%s "
                  "raw_rx_packet_count=%lu raw_rx_byte_count=%lu packet_decode_ok=%lu packet_decode_fail=%lu "
                  "wrong_protocol_version_count=%lu invalid_magic_count=%lu wrong_payload_len_count=%lu crc16_fail_count=%lu "
                  "too_short_count=%lu too_long_count=%lu zero_len_decode_count=%lu last_decode_status=%s "
                  "packet_size_from_parsePacket=%d available_before_read=%d available_after_read=%d "
                  "bytes_actually_read=%u bounded_expected_bytes=%u negative_read_count=%lu fifo_drain_count=%lu "
                  "raw_rssi_register=0x%02X raw_snr_register=%d calculated_rssi=%d calculated_snr=%.2f rssi_zero_flag=%s "
                  "REG_VERSION=0x%02X REG_OP_MODE=0x%02X REG_IRQ_FLAGS=0x%02X REG_RX_NB_BYTES=%u REG_FIFO_RX_CURRENT_ADDR=0x%02X "
                  "rx_done_irq_count=%lu no_rx_done_count=%lu crc_error_irq_count=%lu zero_byte_packet_count=%lu "
                  "truncated_spi_fifo_read_count=%lu spi_version_mismatch_count=%lu mode_drift_recovery_count=%lu "
                  "invalid_packet_len_count=%lu duplicate_packet_count=%lu auth_fail_count=%lu tx_completed_count=%lu tx_fail_count=%lu "
                  "decoded_gateway_beacon_count=%lu gateway_beacon_valid_count=%lu "
                  "gateway_beacon_reject_origin=%lu gateway_beacon_reject_next_hop=%lu "
                  "gateway_beacon_payload_decode_fail=%lu gateway_beacon_rx_count=%lu valid_beacon_no_parent=%lu "
                  "last_rx_rssi=%d last_rx_snr=%.2f last_decoded_msg_type=%s last_rx_ms=%lu "
                  "parent=%s backup_parent=%s parent_rssi=%d parent_snr=%.2f "
                  "parent_age_ms=%s parent_timeout_status=%s "
                  "discovery_queued_count=%lu discovery_tx_started_count=%lu discovery_tx_ok_count=%lu discovery_tx_fail_count=%lu "
                  "discovery_encode_fail_count=%lu packet_encode_fail=%lu tx_begin_fail=%lu tx_write_fail=%lu tx_end_fail=%lu last_discovery_tx_result=%s "
                  "route_assign_rx_count=%lu route_assign_accepted_count=%lu route_assign_rejected_count=%lu route_assign_ack_sent_count=%lu "
                  "route_assign_ack_enqueued=%lu route_assign_ack_tx_started=%lu route_assign_ack_tx_ok=%lu route_assign_ack_tx_fail=%lu "
                  "route_assign_ack_retry=%lu route_assign_ack_queue_full=%lu route_assign_ack_dropped=%lu route_assign_stale_rejected=%lu "
                  "last_route_assign_epoch=%lu last_route_assign_ack_packet_id=%lu "
                  "route_assign_state=%s route_assign_ack_q_result=%s route_assign_ack_tx_result=%s "
                  "route_assign_ack_drop_reason=%s pending_route_ack_q=%u/%u "
                  "ineligible_parent_reject_count=%lu non_active_forward_blocked=%lu",
                  mesh::formatNodeId(node.selfId()).c_str(),
                  (ctx.fwVersion && ctx.fwVersion[0] != '\0') ? ctx.fwVersion : "UNKNOWN",
                  static_cast<unsigned>(ctx.protocolVersion),
                  protoCompat.c_str(),
                  ctx.loraInitialized ? "READY" : "FAILED",
                  static_cast<int>(ctx.pinNss),
                  static_cast<int>(ctx.pinRst),
                  static_cast<int>(ctx.pinDio0),
                  static_cast<int>(ctx.pinSck),
                  static_cast<int>(ctx.pinMiso),
                  static_cast<int>(ctx.pinMosi),
                  ctx.frequencyHz,
                  static_cast<unsigned>(ctx.spreadingFactor),
                  ctx.signalBandwidthHz,
                  static_cast<unsigned>(ctx.codingRateDenom),
                  static_cast<unsigned>(ctx.preambleSymbols),
                  ctx.crcEnabled ? "ON" : "OFF",
                  static_cast<unsigned>(ctx.txPowerDbm),
                  static_cast<unsigned>(ctx.syncWord),
                  ctx.implicitHeader ? "IMPLICIT" : "EXPLICIT",
                  static_cast<unsigned long>(node.rawRxPacketCount()),
                  static_cast<unsigned long>(node.rawRxByteCount()),
                  static_cast<unsigned long>(node.packetDecodeOkCount()),
                  static_cast<unsigned long>(node.packetDecodeFailCount()),
                  static_cast<unsigned long>(node.wrongProtocolVersionCount()),
                  static_cast<unsigned long>(node.decodeInvalidMagicCount()),
                  static_cast<unsigned long>(node.decodeWrongPayloadLenCount()),
                  static_cast<unsigned long>(node.decodeCrc16FailCount()),
                  static_cast<unsigned long>(node.decodeTooShortCount()),
                  static_cast<unsigned long>(node.decodeTooLongCount()),
                  static_cast<unsigned long>(node.decodeNullOrZeroCount()),
                  mesh::packetDecodeStatusToString(node.lastDecodeStatus()),
                  ctx.sx1278.packetSizeFromParsePacket,
                  ctx.sx1278.availableBeforeRead,
                  ctx.sx1278.availableAfterRead,
                  static_cast<unsigned>(ctx.sx1278.bytesActuallyRead),
                  static_cast<unsigned>(ctx.sx1278.boundedExpectedBytes),
                  static_cast<unsigned long>(ctx.sx1278.negativeReadCount),
                  static_cast<unsigned long>(ctx.sx1278.fifoDrainCount),
                  static_cast<unsigned>(ctx.sx1278.rawRssiRegister),
                  static_cast<int>(ctx.sx1278.rawSnrRegister),
                  static_cast<int>(ctx.sx1278.calculatedRssi),
                  static_cast<double>(ctx.sx1278.calculatedSnr),
                  ctx.sx1278.suspiciousRssiZero ? "SUSPICIOUS_ZERO" : "OK",
                  static_cast<unsigned>(ctx.sx1278.liveRegVersion),
                  static_cast<unsigned>(ctx.sx1278.liveRegOpMode),
                  static_cast<unsigned>(ctx.sx1278.liveRegIrqFlags),
                  static_cast<unsigned>(ctx.sx1278.regRxNbBytes),
                  static_cast<unsigned>(ctx.sx1278.regFifoRxCurrentAddr),
                  static_cast<unsigned long>(ctx.sx1278.rxDoneIrqCount),
                  static_cast<unsigned long>(ctx.sx1278.noRxDoneCount),
                  static_cast<unsigned long>(ctx.sx1278.crcErrorIrqCount),
                  static_cast<unsigned long>(ctx.sx1278.zeroBytePacketCount),
                  static_cast<unsigned long>(ctx.sx1278.truncatedSpiFifoReadCount),
                  static_cast<unsigned long>(ctx.sx1278.spiVersionMismatchCount),
                  static_cast<unsigned long>(ctx.sx1278.modeDriftRecoveryCount),
                  static_cast<unsigned long>(node.invalidPacketLenCount()),
                  static_cast<unsigned long>(node.duplicatePacketCount()),
                  static_cast<unsigned long>(node.authFailCount()),
                  static_cast<unsigned long>(node.txCompletedCount()),
                  static_cast<unsigned long>(node.txFailCount()),
                  static_cast<unsigned long>(node.decodedGatewayBeaconCount()),
                  static_cast<unsigned long>(node.gatewayBeaconValidCount()),
                  static_cast<unsigned long>(node.gatewayBeaconRejectOriginCount()),
                  static_cast<unsigned long>(node.gatewayBeaconRejectNextHopCount()),
                  static_cast<unsigned long>(node.gatewayBeaconPayloadDecodeFailCount()),
                  static_cast<unsigned long>(node.gatewayBeaconRxCount()),
                  static_cast<unsigned long>(node.validBeaconNoParentCount()),
                  static_cast<int>(node.lastRxRssi()),
                  static_cast<double>(node.lastRxSnrDb()),
                  node.hasLastDecodedMsg() ? meshMsgTypeToString(node.lastDecodedMsgType()) : "NONE",
                  static_cast<unsigned long>(node.lastRxMs()),
                  node.hasParent() ? mesh::formatNodeId(node.primaryParentId()).c_str() : "NONE",
                  node.backupParentId() ? mesh::formatNodeId(node.backupParentId()).c_str() : "NONE",
                  static_cast<int>(node.primaryParentRssi()),
                  static_cast<double>(node.primaryParentSnrDb()),
                  ageBuf,
                  node.parentTimeoutStatus(ctx.nowMs),
                  static_cast<unsigned long>(node.discoveryQueuedCount()),
                  static_cast<unsigned long>(node.discoveryTxStartedCount()),
                  static_cast<unsigned long>(node.discoveryTxOkCount()),
                  static_cast<unsigned long>(node.discoveryTxFailCount()),
                  static_cast<unsigned long>(node.discoveryEncodeFailCount()),
                  static_cast<unsigned long>(node.packetEncodeFailCount()),
                  static_cast<unsigned long>(ctx.txBeginPacketFailCount),
                  static_cast<unsigned long>(ctx.txWriteFailCount),
                  static_cast<unsigned long>(ctx.txEndPacketFailCount),
                  node.lastDiscoveryTxResult(),
                  static_cast<unsigned long>(node.routeAssignRxCount()),
                  static_cast<unsigned long>(node.routeAssignAcceptedCount()),
                  static_cast<unsigned long>(node.routeAssignRejectedCount()),
                  static_cast<unsigned long>(node.routeAssignAckSentCount()),
                  static_cast<unsigned long>(node.routeAssignAckEnqueuedCount()),
                  static_cast<unsigned long>(node.routeAssignAckTxStartedCount()),
                  static_cast<unsigned long>(node.routeAssignAckTxOkCount()),
                  static_cast<unsigned long>(node.routeAssignAckTxFailCount()),
                  static_cast<unsigned long>(node.routeAssignAckRetryCount()),
                  static_cast<unsigned long>(node.routeAssignAckQueueFullCount()),
                  static_cast<unsigned long>(node.routeAssignAckDroppedCount()),
                  static_cast<unsigned long>(node.routeAssignStaleRejectedCount()),
                  static_cast<unsigned long>(node.lastRouteAssignEpoch()),
                  static_cast<unsigned long>(node.lastRouteAssignAckPacketId()),
                  node.lastRouteAssignStateStr(),
                  node.lastRouteAssignAckQueueResult(),
                  node.lastRouteAssignAckTxResult(),
                  node.lastRouteAssignAckDropReason(),
                  static_cast<unsigned>(node.pendingRouteAckCount()),
                  static_cast<unsigned>(PoleMeshNode::kMaxPendingRouteAckQueue),
                  static_cast<unsigned long>(node.ineligibleParentRejectCount()),
                  static_cast<unsigned long>(node.forwardedBlockedNonActiveCount()));
    return std::string(buf);
}

std::string formatPoleDiscoveryDiagLine(const PoleMeshNode& node, const PoleLoraDiagContext& ctx) {
    char parentAgeBuf[24];
    uint32_t parentAge = 0;
    if (node.parentAgeMs(ctx.nowMs, parentAge)) {
        std::snprintf(parentAgeBuf, sizeof(parentAgeBuf), "%lu", static_cast<unsigned long>(parentAge));
    } else {
        std::snprintf(parentAgeBuf, sizeof(parentAgeBuf), "NONE");
    }

    char discAgeBuf[24];
    uint32_t discAge = 0;
    if (node.lastDiscoveryAgeMs(ctx.nowMs, discAge)) {
        std::snprintf(discAgeBuf, sizeof(discAgeBuf), "%lu", static_cast<unsigned long>(discAge));
    } else {
        std::snprintf(discAgeBuf, sizeof(discAgeBuf), "NONE");
    }

    const char* regStr = "UNREGISTERED_OR_PENDING";
    if (node.regState() == mesh::RegStateWire::ACTIVE) {
        regStr = "ACTIVE";
    } else if (node.regState() == mesh::RegStateWire::DELETED) {
        regStr = "DELETED";
    }

    char buf[512];
    std::snprintf(buf,
                  sizeof(buf),
                  "[PoleDiscovery]\n"
                  "pole_id=%s\n"
                  "reg_state=%s\n"
                  "radio_ready=%s\n"
                  "gateway_beacon_rx=%lu\n"
                  "parent=%s\n"
                  "parent_age_ms=%s\n"
                  "discovery_pending=%s\n"
                  "discovery_queued=%lu\n"
                  "discovery_tx_started=%lu\n"
                  "discovery_tx_ok=%lu\n"
                  "discovery_tx_fail=%lu\n"
                  "discovery_retry=%lu\n"
                  "tx_queue_depth=%u\n"
                  "last_discovery_tx_result=%s\n"
                  "last_discovery_age_ms=%s",
                  mesh::formatNodeId(node.selfId()).c_str(),
                  regStr,
                  ctx.loraInitialized ? "YES" : "NO",
                  static_cast<unsigned long>(node.gatewayBeaconRxCount()),
                  node.hasParent() ? mesh::formatNodeId(node.primaryParentId()).c_str() : "NONE",
                  parentAgeBuf,
                  node.discoveryPending() ? "YES" : "NO",
                  static_cast<unsigned long>(node.discoveryQueuedCount()),
                  static_cast<unsigned long>(node.discoveryTxStartedCount()),
                  static_cast<unsigned long>(node.discoveryTxOkCount()),
                  static_cast<unsigned long>(node.discoveryTxFailCount()),
                  static_cast<unsigned long>(node.discoveryRetryCount()),
                  static_cast<unsigned>(node.txQueueSize()),
                  node.lastDiscoveryTxResult(),
                  discAgeBuf);
    return std::string(buf);
}

} // namespace pole
} // namespace mscb
