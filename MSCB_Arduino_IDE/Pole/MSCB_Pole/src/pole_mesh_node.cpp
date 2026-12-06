#include "pole_mesh_node.h"

#include <cmath>

namespace mscb {
namespace pole {

PoleMeshNode::PoleMeshNode(uint64_t selfId, PoleMeshConfig cfg)
    : selfId_(selfId), cfg_(cfg) {}

void PoleMeshNode::setBootEpoch(uint32_t bootEpoch) {
    // Keep packetId namespace disjoint across Pole reboots so live Parents do
    // not drop post-reboot packets as duplicates in PacketDeduplicator.
    nextPacketId_ = ((bootEpoch & 0xFFFFUL) << 16) + 1UL;
}

void PoleMeshNode::setNonceStore(security::INonceStore* store) {
    codec_.setNonceStore(store);
}

bool PoleMeshNode::provisionNewMeshKeyHex(const std::string& hexKey,
                                          uint32_t bootEpoch,
                                          const std::string& previousHexKey) {
    if (!codec_.provisionNewKeyHex(hexKey, selfId_, previousHexKey)) {
        return false;
    }
    setBootEpoch(bootEpoch);
    return true;
}

bool PoleMeshNode::setSecurityKeyHex(const std::string& hexKey, uint32_t bootEpoch) {
    if (!codec_.activateExistingKeyHex(hexKey, selfId_)) {
        return false;
    }
    setBootEpoch(bootEpoch);
    return true;
}

void PoleMeshNode::restorePersistedState(mesh::RegStateWire regState,
                                         uint32_t lastSeq,
                                         int8_t persistedDesiredRelayOn,
                                         const PoleSchedule& sched) {
    regState_        = regState;
    lastExecutedSeq_ = lastSeq;
    desiredRelayOn_  = persistedDesiredRelayOn;
    scheduler_.setSchedule(sched);

    if (desiredRelayOn_ == 0 || desiredRelayOn_ == 1) {
        relay_.applyCommand(desiredRelayOn_ == 1);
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
    outPkt = txQueue_.front();
    txQueue_.erase(txQueue_.begin());
    return true;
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

void PoleMeshNode::evaluateParents(uint32_t nowMs) {
    const bool prevHasParent = selection_.hasParent;
    const uint64_t prevParent = selection_.primaryParentId;
    const auto nextSel = neighbors_.selectParents(prevParent, nowMs, cfg_.neighborTimeoutMs);
    const bool parentChanged = (nextSel.hasParent != prevHasParent) ||
                               (nextSel.primaryParentId != prevParent);
    selection_ = nextSel;
    if (!prevHasParent && selection_.hasParent) {
        discoveryPending_ = true;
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
        discoveryPending_ = true;
        emitDiag(PoleDiagEvent::PARENT_CHANGED,
                 selection_.primaryParentId,
                 selection_.backupParentId,
                 selection_.hopCount,
                 selection_.primaryRssi,
                 static_cast<uint8_t>(regState_));
    } else if (parentChanged && selection_.hasParent) {
        discoveryPending_ = true;
    }
}

void PoleMeshNode::enqueueBeacon() {
    if (!selection_.hasParent || selection_.hopCount >= mesh::kMaxMeshHops) {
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
        const bool wasRetry = discoveryRetryPending_ || (lastDiscoveryMs_ != 0 && !discoveryPending_);
        if (enqueueTx(pkt, discoveryPending_)) {
            discoveryPending_ = false;
            discoveryRetryPending_ = false;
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
            discoveryRetryPending_ = true;
            emitDiag(PoleDiagEvent::DISCOVERY_TX_DEFERRED,
                     selection_.primaryParentId,
                     selection_.backupParentId,
                     selection_.hopCount,
                     selection_.primaryRssi,
                     static_cast<uint8_t>(regState_));
        }
    }
}

void PoleMeshNode::enqueueHeartbeat(uint32_t nowMs) {
    if (!selection_.hasParent || selection_.primaryParentId == 0) {
        return;
    }
    const auto& vm = voltSensor_.latest();

    mesh::HeartbeatPayload hb;
    hb.poleId              = selfId_;
    hb.parentId            = selection_.primaryParentId;
    hb.hopCount            = selection_.hopCount;
    hb.parentRssi          = selection_.primaryRssi;
    hb.parentSnrX4         = selection_.primarySnrX4;
    hb.linkScore           = selection_.primaryLinkScore;
    hb.relayState          = static_cast<uint8_t>(relay_.currentState());
    hb.voltageStatus       = static_cast<uint8_t>(vm.status);
    hb.voltageDeciV        = vm.valid ? vm.voltageDeciV : 0;
    hb.lastValidVoltAgeSec = voltSensor_.lastValidAgeSec(nowMs);
    hb.lastExecutedSeq     = lastExecutedSeq_;
    hb.timeValid           = timeValid_ ? 1 : 0;
    hb.schedEnabled        = scheduler_.schedule().enabled ? 1 : 0;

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
            ++heartbeatSentCount_;
            lastHeartbeatMs_ = nowMs;
        }
    }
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
        if (enqueueTx(pkt, true)) {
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
        desiredRelayOn_ = tr.turnOn ? 1 : 0;
        relay_.applyCommand(tr.turnOn);
    }
}

void PoleMeshNode::tick(uint32_t nowMs) {
    if (lastSelectionMs_ == 0 || (nowMs - lastSelectionMs_ >= 1000)) {
        lastSelectionMs_ = nowMs;
        evaluateParents(nowMs);
    }

    if (selection_.hasParent) {
        if (discoveryPending_ || (nowMs - lastDiscoveryMs_ >= cfg_.discoveryIntervalMs)) {
            enqueueDiscoveryReport(nowMs);
        }
        if (lastBeaconMs_ == 0 || (nowMs - lastBeaconMs_ >= cfg_.beaconIntervalMs)) {
            lastBeaconMs_ = nowMs;
            enqueueBeacon();
        }
        if (regState_ == mesh::RegStateWire::ACTIVE &&
            (lastHeartbeatMs_ == 0 || (nowMs - lastHeartbeatMs_ >= cfg_.heartbeatIntervalMs))) {
            enqueueHeartbeat(nowMs);
        }
        const uint32_t syncPeriod = timeValid_ ? cfg_.timeSyncIntervalMs : cfg_.timeSyncRetryMs;
        if (lastTimeSyncReqMs_ == 0 || (nowMs - lastTimeSyncReqMs_ >= syncPeriod)) {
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
    neighbors_.reportTxFailure(selection_.primaryParentId);
    evaluateParents(nowMs);
    if (selection_.hasParent) {
        enqueueDiscoveryReport(nowMs);
    }
}

void PoleMeshNode::sendRelayAck(uint32_t commandId,
                                uint32_t seq,
                                security::AckExecStatus execStatus,
                                security::RelayOutputState relayState,
                                uint8_t gpioReadback) {
    if (!selection_.hasParent || selection_.primaryParentId == 0 || !codec_.isKeyConfigured()) {
        return;
    }

    security::RelayAckPlain ack;
    ack.poleId           = selfId_;
    ack.commandId        = commandId;
    ack.seq              = seq;
    ack.execStatus       = static_cast<uint8_t>(execStatus);
    ack.actualRelayState = static_cast<uint8_t>(relayState);
    ack.gpioReadback     = gpioReadback;
    ack.hopCount         = selection_.hopCount;

    mesh::MeshPacket reply;
    reply.msgType     = mesh::MeshMsgType::RELAY_ACK;
    reply.originId    = selfId_;
    reply.finalDestId = mesh::kGatewayNodeId;
    reply.prevHopId   = selfId_;
    reply.nextHopId   = selection_.primaryParentId;
    reply.packetId    = nextPacketId_++;
    reply.hopCount    = 0;
    reply.maxHops     = mesh::kMaxMeshHops;

    if (codec_.sealRelayAck(ack,
                             selfId_,
                             mesh::kGatewayNodeId,
                             reply.payload,
                             sizeof(reply.payload),
                             reply.payloadLen)) {
        if (enqueueTx(reply, true)) {
            ++ackSentCount_;
        }
    }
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

bool PoleMeshNode::enqueueTx(const mesh::MeshPacket& pkt, bool highPriority) {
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
    txQueue_.push_back(pkt);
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
    txQueue_.push_back(reply);
    return true;
}

void PoleMeshNode::handleOtaMeta(const mesh::MeshPacket& pkt) {
    if (!codec_.isKeyConfigured()) {
        ++securityRejectCount_;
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

void PoleMeshNode::handleRelayCommand(const mesh::MeshPacket& pkt) {
    if (!codec_.isKeyConfigured()) {
        ++securityRejectCount_;
        return;
    }

    mesh::RouteEnvelope env;
    const uint8_t* sealed = pkt.payload;
    uint8_t sealedLen     = pkt.payloadLen;
    if (mesh::unwrapRouteEnvelope(pkt.payload, pkt.payloadLen, env)) {
        sealed    = env.innerPayload;
        sealedLen = env.innerLen;
    }

    security::RelayCommandPlain cmd;
    if (!codec_.openRelayCommand(sealed, sealedLen, pkt.originId, pkt.finalDestId, cmd)) {
        ++securityRejectCount_;
        return;
    }

    if (pkt.originId != mesh::kGatewayNodeId || cmd.targetPoleId != selfId_) {
        ++securityRejectCount_;
        sendRelayAck(cmd.commandId,
                     cmd.seq,
                     security::AckExecStatus::REJECTED_TARGET,
                     relay_.currentState(),
                     relay_.readbackLevel());
        return;
    }

    if (cmd.seq <= lastExecutedSeq_) {
        ++staleSeqRejectCount_;
        sendRelayAck(cmd.commandId,
                     cmd.seq,
                     security::AckExecStatus::REJECTED_STALE_SEQ,
                     relay_.currentState(),
                     relay_.readbackLevel());
        return;
    }

    lastExecutedSeq_ = cmd.seq;
    desiredRelayOn_  = cmd.action ? 1 : 0;
    const RelayApplyResult applied = relay_.applyCommand(cmd.action != 0);
    sendRelayAck(cmd.commandId,
                 cmd.seq,
                 applied.execStatus,
                 applied.relayState,
                 applied.gpioReadback);
}

void PoleMeshNode::handleScheduleSet(const mesh::MeshPacket& pkt, uint32_t nowMs) {
    if (!codec_.isKeyConfigured()) {
        ++securityRejectCount_;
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
        mesh::RouteEnvelope env;
        const uint8_t* inner = pkt.payload;
        uint8_t innerLen     = pkt.payloadLen;
        if (mesh::unwrapRouteEnvelope(pkt.payload, pkt.payloadLen, env)) {
            inner    = env.innerPayload;
            innerLen = env.innerLen;
        }
        mesh::RouteAssignPayload assign;
        if (mesh::decodeRouteAssign(inner, innerLen, assign)) {
            regState_ = static_cast<mesh::RegStateWire>(assign.regState);
            ++routeAssignRxCount_;
            emitDiag(PoleDiagEvent::ROUTE_ASSIGN_RX,
                     assign.assignedParentId,
                     selection_.backupParentId,
                     selection_.hopCount,
                     selection_.primaryRssi,
                     assign.regState);
        }
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::RELAY_CMD) {
        handleRelayCommand(pkt);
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

void PoleMeshNode::forwardUpstream(const mesh::MeshPacket& pkt) {
    if (!selection_.hasParent || selection_.primaryParentId == 0) {
        return;
    }
    if (selection_.primaryParentId == pkt.prevHopId) {
        return;
    }
    if (pkt.hopCount + 1 >= pkt.maxHops) {
        return;
    }
    mesh::MeshPacket fwd = pkt;
    fwd.prevHopId = selfId_;
    fwd.nextHopId = selection_.primaryParentId;
    fwd.hopCount  = static_cast<uint8_t>(pkt.hopCount + 1);
    const bool highPrio = (pkt.msgType == mesh::MeshMsgType::OTA_STATUS ||
                           pkt.msgType == mesh::MeshMsgType::RELAY_ACK ||
                           pkt.msgType == mesh::MeshMsgType::SCHEDULE_ACK);
    if (enqueueTx(fwd, highPrio)) {
        ++forwardedCount_;
    }
}

void PoleMeshNode::forwardDownstream(const mesh::MeshPacket& pkt) {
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
    if (pkt.originId == selfId_) {
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::GATEWAY_BEACON) {
        mesh::GatewayBeaconPayload bp;
        if (pkt.originId == mesh::kGatewayNodeId &&
            (pkt.nextHopId == mesh::kBroadcastNodeId || pkt.nextHopId == selfId_) &&
            mesh::decodeGatewayBeacon(pkt.payload, pkt.payloadLen, bp)) {
            ++gatewayBeaconRxCount_;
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
        }
        return;
    }

    if (pkt.msgType == mesh::MeshMsgType::POLE_BEACON) {
        mesh::PoleBeaconPayload bp;
        if (mesh::decodePoleBeacon(pkt.payload, pkt.payloadLen, bp)) {
            neighbors_.observeBeacon(selfId_,
                                     pkt.originId,
                                     bp.parentId,
                                     bp.hopCount,
                                     bp.pathScore,
                                     rxRssi,
                                     rxSnrDb,
                                     nowMs);
            evaluateParents(nowMs);
        }
        return;
    }

    if (pkt.nextHopId != selfId_) {
        return;
    }

    if (dedup_.seenAndRecord(pkt.originId, pkt.packetId)) {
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
        forwardUpstream(pkt);
    } else {
        forwardDownstream(pkt);
    }
}

} // namespace pole
} // namespace mscb
