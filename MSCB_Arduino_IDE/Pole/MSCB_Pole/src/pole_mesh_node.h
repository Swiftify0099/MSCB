#pragma once

/**
 * @file pole_mesh_node.h
 * @brief Self-forming LoRa multi-hop mesh state machine + Phase 3 AES-128-GCM
 *        commands/ACKs + Phase 4 ZMPT101B telemetry, periodic Heartbeat,
 *        Parent Child-health tracking, Gateway Time Sync, Individual Scheduling,
 *        and Power-Failure Command/Config Recovery.
 */

#include <stdint.h>
#include <vector>

#include "link_quality.h"
#include "mesh_protocol.h"
#include "ota_boot_validator.h"
#include "ota_protocol.h"
#include "pole_ota_receiver.h"
#include "pole_scheduler.h"
#include "relay_driver.h"
#include "secure_mesh.h"
#include "sx1278_rx_diag.h"
#include "zmpt_sensor.h"

namespace mscb {
namespace pole {

struct PoleMeshConfig {
    uint32_t neighborTimeoutMs      = 15000;
    uint32_t beaconIntervalMs       = 5000;
    uint32_t discoveryIntervalMs    = 10000;
    uint32_t heartbeatIntervalMs    = 15000;
    uint32_t childOfflineTimeoutMs  = 45000;
    uint32_t timeSyncIntervalMs     = 21600000UL; // 6 hours when synced
    uint32_t timeSyncRetryMs        = 15000;      // Retry every 15s when unsynced
    uint32_t otaVerifyRetryIntervalMs = 5000;     // Controlled retry for post-OTA INSTALLED_VERIFIED
    uint32_t otaMissingReqCooldownMs  = 400;      // Throttle duplicate MISSING_CHUNK_REQ only after successful enqueue
    uint32_t txStaggerMs              = 0;        // Optional startup/reattach TX phase stagger (ms) for multi-Pole collision avoidance
};

class IPoleOtaSessionStore {
public:
    virtual ~IPoleOtaSessionStore() = default;
    virtual bool savePendingSession(uint32_t sessionId) = 0;
    virtual uint32_t loadPendingSession() = 0;
    virtual bool clearPendingSession() = 0;

    virtual bool savePendingTargetPartition(uint32_t targetPartitionAddr) {
        (void)targetPartitionAddr;
        return true;
    }
    virtual uint32_t loadPendingTargetPartition() { return 0; }
    virtual bool clearPendingTargetPartition() { return true; }

    virtual bool saveRolledBackSession(uint32_t sessionId) {
        (void)sessionId;
        return true;
    }
    virtual uint32_t loadRolledBackSession() { return 0; }
    virtual bool clearRolledBackSession() { return true; }
};

struct ChildHealthEntry {
    bool     active          = false;
    uint64_t childId         = 0;
    uint32_t lastHeardMs     = 0;
    bool     offlineReported = false;
};

enum class PoleDiagEvent : uint8_t {
    GATEWAY_BEACON_RX = 0,
    PARENT_SELECTED,
    PARENT_CHANGED,
    PARENT_LOST,
    DISCOVERY_QUEUED,
    DISCOVERY_RETRY_QUEUED,
    DISCOVERY_TX_DEFERRED,
    ROUTE_ASSIGN_RX,
    RELAY_CMD_REJECTED_NO_KEY,
    RELAY_CMD_REJECTED_AUTH_FAIL,
    RELAY_CMD_REJECTED_ROUTE,
    RELAY_CMD_REJECTED_TARGET,
    RELAY_CMD_REJECTED_STALE_SEQ,
    RELAY_CMD_DUPLICATE_RESEND,
    RELAY_CMD_UNCONFIGURED,
    RELAY_CMD_EXEC_OK,
    RELAY_CMD_EXEC_FAILED,
    RELAY_ACK_NO_PARENT,
    RELAY_ACK_SEAL_FAILED,
    RELAY_ACK_QUEUE_FULL_RETAINED,
    RELAY_ACK_TX_DONE,
    RELAY_ACK_TX_FAIL_RETAINED,
    RELAY_ACK_FWD_QUEUE_FULL_RETAINED,
    RELAY_ACK_RETRY_QUEUED,
    RELAY_ACK_DROPPED_MAX_RETRIES,
    ROUTE_ASSIGN_ACK_QUEUE_FULL_RETAINED,
    ROUTE_ASSIGN_ACK_TX_DONE,
    ROUTE_ASSIGN_ACK_TX_FAIL_RETAINED,
    ROUTE_ASSIGN_ACK_RETRY_QUEUED,
    ROUTE_ASSIGN_ACK_DROPPED
};

struct RelayCmdDiagTrace {
    uint32_t cmdRxSeqNumber              = 0;
    uint32_t packetId                    = 0;
    char     originResult[20]            = "NONE";
    char     destResult[24]              = "NONE";
    char     routeResult[24]             = "NONE";
    bool     keyPresent                  = false;
    security::NonceManagerStatus nonceStatus = security::NonceManagerStatus::UNINITIALIZED;
    char     authResult[24]              = "NONE";
    uint64_t authenticatedTargetId       = 0;
    uint32_t commandId                   = 0;
    uint32_t seq                         = 0;
    char     decision[24]                = "NONE";
    char     execStatus[24]              = "NONE";
    char     ackSealResult[24]           = "NONE";
    char     ackQueueResult[24]          = "NONE";
    char     ackTxResult[24]             = "NONE";
    char     ackRetryStatus[28]          = "NONE";
    uint32_t ackPacketId                 = 0;
};

using PoleRelayDiagCallback = void (*)(const RelayCmdDiagTrace& trace, void* ctx);

enum class RelayAckResult : uint8_t {
    QUEUED = 0,
    DEFERRED_QUEUE_FULL,
    NO_PARENT,
    SECURITY_UNAVAILABLE,
    SEAL_FAILED
};

using PoleDiagCallback = void (*)(PoleDiagEvent ev,
                                  uint64_t primaryParentId,
                                  uint64_t backupParentId,
                                  uint8_t hopCount,
                                  int16_t rssi,
                                  uint8_t regState,
                                  void* ctx);

class PoleMeshNode {
public:
    static constexpr size_t   kMaxTrackedChildren         = 16;
    static constexpr size_t   kMaxTxQueueSize             = 32;
    static constexpr size_t   kMaxPendingRelayAckQueue    = 4;
    static constexpr uint8_t  kMaxPendingRelayAckRetries  = 16;
    static constexpr size_t   kMaxPendingRouteAckQueue    = 4;
    static constexpr uint8_t  kMaxPendingRouteAckRetries  = 6;
    static constexpr uint8_t  kMaxConsecutiveHighPrioTx   = 4;
    static constexpr uint8_t  kMaxHeartbeatTxRetries      = 2;
    static constexpr uint32_t kHeartbeatTxRetryBaseMs     = 1500;

    explicit PoleMeshNode(uint64_t selfId, PoleMeshConfig cfg = PoleMeshConfig{});

    void tick(uint32_t nowMs);
    bool ingestRawFrame(const uint8_t* frame, size_t len, int16_t rxRssi, float rxSnrDb, uint32_t nowMs);
    void onReceivePacket(const mesh::MeshPacket& pkt, int16_t rxRssi, float rxSnrDb, uint32_t nowMs);
    void reportParentTxFailure(uint32_t nowMs);
    void reportTxPacketStarted(const mesh::MeshPacket& pkt, uint32_t nowMs);
    void reportTxPacketCompleted(const mesh::MeshPacket& pkt, bool ok, uint32_t nowMs);
    void reportTxPacketEncodeFailed(const mesh::MeshPacket& pkt, uint32_t nowMs);

    bool popTxPacket(mesh::MeshPacket& outPkt);
    bool hasPendingTx() const { return !txQueue_.empty(); }

    // Phase 3 & 4 security, relay, sensor, schedule, time & recovery hooks
    void setNonceStore(security::INonceStore* store);
    bool provisionNewMeshKeyHex(const std::string& hexKey,
                                uint32_t bootEpoch = 1,
                                const std::string& previousHexKey = "");
    bool setSecurityKeyHex(const std::string& hexKey, uint32_t bootEpoch = 1);
    void clearSecurityState();
    void setBootEpoch(uint32_t bootEpoch);
    bool isSecurityReady() const { return codec_.isKeyConfigured(); }
    bool hasSuppliedMeshKey() const { return keySupplied_ || codec_.hasRawKey(); }
    std::string meshKeyFingerprint() const;
    security::NonceManagerStatus securityStatus() const { return codec_.nonceStatus(); }
    const security::SecureMeshCodec& securityCodec() const { return codec_; }
    void restorePersistedState(mesh::RegStateWire regState,
                               uint32_t lastSeq,
                               int8_t persistedDesiredRelayOn, // -1=unset, 0=OFF, 1=ON
                               const PoleSchedule& sched,
                               uint32_t persistedHighestProcessedSeq = 0);
    bool bootRelayRestoreAttempted() const { return bootRelayRestoreAttempted_; }
    bool bootRelayRestoreFailed() const { return bootRelayRestoreFailed_; }
    const char* bootRelayRestoreReason() const { return bootRelayRestoreReason_; }

    RelayDriver& relay() { return relay_; }
    const RelayDriver& relay() const { return relay_; }
    // Backward-compatible single-channel alias -> R Phase (GPIO34)
    ZmptVoltageSensor& voltageSensor() { return zmptSampler_.phaseR(); }
    const ZmptVoltageSensor& voltageSensor() const { return zmptSampler_.phaseR(); }
    ThreePhaseZmptSampler& voltageSensors() { return zmptSampler_; }
    const ThreePhaseZmptSampler& voltageSensors() const { return zmptSampler_; }
    ZmptVoltageSensor& phaseSensor(ZmptPhaseId phaseId) { return zmptSampler_.phase(phaseId); }
    const ZmptVoltageSensor& phaseSensor(ZmptPhaseId phaseId) const { return zmptSampler_.phase(phaseId); }
    PoleScheduler& scheduler() { return scheduler_; }
    const PoleScheduler& scheduler() const { return scheduler_; }
    PoleOtaReceiver& otaReceiver() { return otaReceiver_; }

    // Phase 5 OTA reboot & post-boot verification hooks
    void setOtaSessionStore(IPoleOtaSessionStore* store);
    void setOtaBootValidator(ota::OtaBootValidator* validator);
    void setPendingOtaTargetPartition(uint32_t targetPartitionAddr);
    void setPendingOtaVerifySession(uint32_t sessionId);
    void setRolledBackOtaSession(uint32_t sessionId);
    bool shouldRebootForOta() const { return otaRebootPending_; }
    uint32_t pendingOtaSessionId() const { return otaPendingVerifySession_; }
    uint32_t pendingOtaTargetPartition() const { return otaPendingTargetPartition_; }
    uint32_t rolledBackOtaSessionId() const { return otaRolledBackSession_; }
    bool hasPendingOtaVerify() const { return otaPendingVerifySession_ != 0; }
    bool isOtaBootAllowedToVerify() const;
    bool isOtaVerifyConfirmed() const { return otaVerifyConfirmed_; }
    bool isOtaNvsCleanupPending() const { return otaNeedsNvsClear_; }
    bool isOtaVerifyTxAttempted() const { return otaVerifyTxAttempted_; }
    uint32_t otaVerifyAttemptCount() const { return otaVerifyAttemptCount_; }
    uint32_t otaRollbackNoticeCount() const { return otaRollbackNoticeCount_; }
    uint32_t otaNvsClearFailCount() const { return otaNvsClearFailCount_; }
    bool consumeOtaPersistFailure();
    void cancelPendingOtaReboot();
    void clearPendingOtaVerify();

    uint64_t selfId() const { return selfId_; }
    std::string selfIdHex() const { return mesh::formatNodeId(selfId_); }
    bool hasParent() const { return selection_.hasParent; }
    uint64_t primaryParentId() const { return selection_.primaryParentId; }
    uint64_t backupParentId() const { return selection_.backupParentId; }
    uint8_t hopCount() const { return selection_.hopCount; }
    uint8_t linkScore() const { return selection_.primaryLinkScore; }
    uint8_t pathScore() const { return selection_.primaryPathScore; }
    mesh::RegStateWire regState() const { return regState_; }

    uint32_t lastExecutedSeq() const { return lastExecutedSeq_; }
    uint32_t highestProcessedSeq() const { return highestProcessedSeq_; }
    uint32_t lastRelayCommandId() const { return lastRelayCommandId_; }
    int8_t desiredRelayOn() const { return desiredRelayOn_; }
    bool isTimeValid() const { return timeValid_; }
    uint32_t currentLocalEpochSec(uint32_t nowMs) const;

    uint32_t forwardedCount() const { return forwardedCount_; }
    uint32_t pongSentCount() const { return pongSentCount_; }
    uint32_t ackSentCount() const { return ackSentCount_; }
    uint32_t heartbeatSentCount() const { return heartbeatTxCompletedCount_; }
    uint32_t heartbeatQueuedCount() const { return heartbeatQueuedCount_; }
    uint32_t heartbeatTxCompletedCount() const { return heartbeatTxCompletedCount_; }
    uint32_t heartbeatTxFailCount() const { return heartbeatTxFailCount_; }
    uint32_t heartbeatRetryCount() const { return heartbeatRetryCount_; }
    bool lastHeartbeatTxOk() const { return lastHeartbeatTxOk_; }
    bool hasPendingHeartbeatRetry() const { return heartbeatRetryPending_; }
    const char* lastHeartbeatTxResult() const { return lastHeartbeatTxResult_; }
    uint32_t securityRejectCount() const { return securityRejectCount_; }
    uint32_t staleSeqRejectCount() const { return staleSeqRejectCount_; }
    uint32_t txQueueDropCount() const { return txQueueDropCount_; }
    uint32_t otaTxDropCount() const { return otaTxDropCount_; }
    bool hasPendingOtaStatusRetry() const { return hasPendingOtaStatusRetry_; }

    // Phase C Relay command & ACK reliability diagnostic counters
    uint32_t relayCmdRxCount() const { return relayCmdRxCount_; }
    uint32_t relayCmdAuthFailCount() const { return relayCmdAuthFailCount_; }
    uint32_t relayExecSuccessCount() const { return relayExecSuccessCount_; }
    uint32_t relayExecFailCount() const { return relayExecFailCount_; }
    uint32_t relayAckSealFailCount() const { return relayAckSealFailCount_; }
    uint32_t relayAckQueueFullCount() const { return relayAckQueueFullCount_; }
    uint32_t relayAckQueueSuccessCount() const { return relayAckQueueSuccessCount_; }
    uint32_t relayAckTxCompleteCount() const { return relayAckTxCompleteCount_; }
    uint32_t relayAckTxFailCount() const { return relayAckTxFailCount_; }
    uint32_t relayAckRetryCount() const { return relayAckRetryCount_; }
    uint32_t relayAckForwardQueueFullCount() const { return relayAckForwardQueueFullCount_; }
    uint32_t relayParentUnavailableCount() const { return relayParentUnavailableCount_; }
    size_t pendingRelayAckCount() const { return pendingRelayAcks_.size(); }
    const char* lastSecurityRejectReason() const { return lastSecurityRejectReason_; }

    void setDiagCallback(PoleDiagCallback cb, void* ctx) { diagCb_ = cb; diagCtx_ = ctx; }
    void setRelayDiagCallback(PoleRelayDiagCallback cb, void* ctx) { relayDiagCb_ = cb; relayDiagCtx_ = ctx; }
    const RelayCmdDiagTrace& lastRelayCmdDiag() const { return lastRelayCmdDiag_; }
    uint32_t gatewayBeaconRxCount() const { return gatewayBeaconRxCount_; }
    uint32_t discoveryQueuedCount() const { return discoveryQueuedCount_; }
    uint32_t discoveryRetryCount() const { return discoveryRetryCount_; }
    uint32_t discoveryTxStartedCount() const { return discoveryTxStartedCount_; }
    uint32_t discoveryTxOkCount() const { return discoveryTxOkCount_; }
    uint32_t discoveryTxFailCount() const { return discoveryTxFailCount_; }
    uint32_t discoveryEncodeFailCount() const { return discoveryEncodeFailCount_; }
    uint32_t packetEncodeFailCount() const { return packetEncodeFailCount_; }
    bool discoveryPending() const { return discoveryPending_; }
    bool lastDiscoveryAgeMs(uint32_t nowMs, uint32_t& outAgeMs) const;
    const char* lastDiscoveryTxResult() const { return lastDiscoveryTxResult_; }
    uint32_t routeAssignRxCount() const { return routeAssignRxCount_; }
    uint32_t routeAssignAcceptedCount() const { return routeAssignAcceptedCount_; }
    uint32_t routeAssignRejectedCount() const { return routeAssignRejectedCount_; }
    uint32_t parentLossCount() const { return parentLossCount_; }
    uint32_t parentChangeCount() const { return parentChangeCount_; }
    size_t txQueueSize() const { return txQueue_.size(); }

    // Phase 4 Pole LoRa RX/decode/beacon stage-wise diagnostic counters
    uint32_t rawRxPacketCount() const { return rawRxPacketCount_; }
    uint32_t rawRxByteCount() const { return rawRxByteCount_; }
    uint32_t packetDecodeOkCount() const { return packetDecodeOkCount_; }
    uint32_t packetDecodeFailCount() const { return packetDecodeFailCount_; }
    uint32_t decodeNullOrZeroCount() const { return decodeNullOrZeroCount_; }
    uint32_t decodeTooShortCount() const { return decodeTooShortCount_; }
    uint32_t decodeTooLongCount() const { return decodeTooLongCount_; }
    uint32_t decodeInvalidMagicCount() const { return decodeInvalidMagicCount_; }
    uint32_t wrongProtocolVersionCount() const { return wrongProtocolVersionCount_; }
    uint32_t decodeWrongPayloadLenCount() const { return decodeWrongPayloadLenCount_; }
    uint32_t decodeCrc16FailCount() const { return decodeCrc16FailCount_; }
    mesh::PacketDecodeStatus lastDecodeStatus() const { return lastDecodeStatus_; }
    uint8_t  lastDecodeObservedVersion() const { return lastDecodeObservedVersion_; }
    uint16_t lastDecodeObservedMagic() const { return lastDecodeObservedMagic_; }
    uint32_t ineligibleParentRejectCount() const { return ineligibleParentRejectCount_; }
    uint32_t forwardedBlockedNonActiveCount() const { return forwardedBlockedNonActiveCount_; }
    uint32_t duplicatePacketCount() const { return duplicatePacketCount_; }
    uint32_t authFailCount() const { return authFailCount_; }
    uint32_t txCompletedCount() const { return txCompletedCount_; }
    uint32_t txFailCount() const { return txFailCount_; }
    uint32_t invalidPacketLenCount() const {
        return decodeNullOrZeroCount_ + decodeTooShortCount_ + decodeTooLongCount_ + decodeWrongPayloadLenCount_;
    }
    uint32_t routeAssignAckSentCount() const { return routeAssignAckSentCount_; }
    uint32_t routeAssignAckEnqueuedCount() const { return routeAssignAckEnqueuedCount_; }
    uint32_t routeAssignAckTxStartedCount() const { return routeAssignAckTxStartedCount_; }
    uint32_t routeAssignAckTxOkCount() const { return routeAssignAckTxOkCount_; }
    uint32_t routeAssignAckTxFailCount() const { return routeAssignAckTxFailCount_; }
    uint32_t routeAssignAckRetryCount() const { return routeAssignAckRetryCount_; }
    uint32_t routeAssignAckQueueFullCount() const { return routeAssignAckQueueFullCount_; }
    uint32_t routeAssignAckDroppedCount() const { return routeAssignAckDroppedCount_; }
    uint32_t routeAssignStaleRejectedCount() const { return routeAssignStaleRejectedCount_; }
    uint32_t lastRouteAssignEpoch() const { return lastRouteAssignEpoch_; }
    uint32_t lastRouteAssignAckPacketId() const { return lastRouteAssignAckPacketId_; }
    size_t pendingRouteAckCount() const { return pendingRouteAcks_.size(); }
    const char* lastRouteAssignStateStr() const { return lastRouteAssignStateStr_; }
    const char* lastRouteAssignAckQueueResult() const { return lastRouteAssignAckQueueResult_; }
    const char* lastRouteAssignAckTxResult() const { return lastRouteAssignAckTxResult_; }
    const char* lastRouteAssignAckDropReason() const { return lastRouteAssignAckDropReason_; }
    uint32_t decodedGatewayBeaconCount() const { return decodedGatewayBeaconCount_; }
    uint32_t gatewayBeaconValidCount() const { return gatewayBeaconValidCount_; }
    uint32_t gatewayBeaconRejectOriginCount() const { return gatewayBeaconRejectOriginCount_; }
    uint32_t gatewayBeaconRejectNextHopCount() const { return gatewayBeaconRejectNextHopCount_; }
    uint32_t gatewayBeaconPayloadDecodeFailCount() const { return gatewayBeaconPayloadDecodeFailCount_; }
    uint32_t validBeaconNoParentCount() const { return validBeaconNoParentCount_; }
    bool hasLastRxPacket() const { return hasLastRxPacket_; }
    int16_t lastRxRssi() const { return lastRxRssi_; }
    float lastRxSnrDb() const { return lastRxSnrDb_; }
    bool hasLastDecodedMsg() const { return hasLastDecodedMsg_; }
    uint8_t lastDecodedMsgType() const { return lastDecodedMsgType_; }
    uint32_t lastRxMs() const { return lastRxMs_; }
    int16_t primaryParentRssi() const { return selection_.primaryRssi; }
    float primaryParentSnrDb() const { return static_cast<float>(selection_.primarySnrX4) / 4.0f; }
    bool parentAgeMs(uint32_t nowMs, uint32_t& outAgeMs) const;
    const char* parentTimeoutStatus(uint32_t nowMs) const;

    void setPersistedRegState(mesh::RegStateWire state) { regState_ = state; }
    void setPersistedLastSeq(uint32_t seq) {
        lastExecutedSeq_ = seq;
        if (seq > highestProcessedSeq_) {
            highestProcessedSeq_ = seq;
        }
    }
    const mesh::NeighborTable& neighbors() const { return neighbors_; }

private:
    uint64_t selfId_ = 0;
    PoleMeshConfig cfg_{};
    mesh::NeighborTable neighbors_;
    mesh::PacketDeduplicator dedup_;
    mesh::ParentSelectionResult selection_;

    security::SecureMeshCodec codec_;
    RelayDriver relay_;
    ThreePhaseZmptSampler zmptSampler_;
    PoleScheduler scheduler_;
    PoleOtaReceiver otaReceiver_;
    ChildHealthEntry children_[kMaxTrackedChildren]{};

    IPoleOtaSessionStore* otaSessionStore_ = nullptr;
    ota::OtaBootValidator* bootValidator_  = nullptr;
    bool     otaRebootPending_         = false;
    bool     otaVerifyPersistFailed_   = false;
    uint32_t otaPendingVerifySession_  = 0;
    uint32_t otaPendingTargetPartition_ = 0;
    uint32_t otaRolledBackSession_     = 0;
    uint32_t otaRollbackNoticeCount_   = 0;
    uint32_t otaLastRollbackTxMs_      = 0;
    uint32_t otaLastConfirmedSession_  = 0;
    bool     otaVerifyTxAttempted_     = false;
    uint32_t otaLastVerifyTxMs_        = 0;
    uint32_t otaVerifyAttemptCount_    = 0;
    bool     otaVerifyConfirmed_       = false;
    bool     otaNeedsNvsClear_         = false;
    bool     otaNvsClearRetryAttempted_ = false;
    uint32_t otaLastNvsClearAttemptMs_ = 0;
    uint32_t otaNvsClearFailCount_     = 0;

    mesh::RegStateWire regState_ = mesh::RegStateWire::UNREGISTERED_OR_PENDING;
    uint32_t lastExecutedSeq_     = 0;
    uint32_t highestProcessedSeq_ = 0;
    int8_t   desiredRelayOn_      = -1; // -1=unset, 0=OFF, 1=ON
    bool     hasLastRelayCmd_     = false;
    uint32_t lastRelayCommandId_  = 0;
    uint32_t lastRelayCmdSeq_     = 0;
    uint8_t  lastRelayCmdAction_  = 0;
    security::AckExecStatus    lastRelayExecStatus_  = security::AckExecStatus::RELAY_UNCONFIGURED;
    security::RelayOutputState lastRelayAckState_    = security::RelayOutputState::UNKNOWN;
    uint8_t                    lastRelayGpioReadback_ = 0xFF;
    const char*                lastSecurityRejectReason_ = "NONE";
    uint32_t nextPacketId_       = 1;
    uint32_t lastSelectionMs_    = 0;
    uint32_t lastBeaconMs_       = 0;
    uint32_t lastDiscoveryMs_    = 0;
    uint32_t lastHeartbeatMs_    = 0;
    uint32_t lastTimeSyncReqMs_  = 0;
    uint32_t nextTimeNonce_      = 1;
    bool discoveryPending_       = true;
    bool     hasDiscoveryWindowGate_ = false;
    uint32_t discoveryNotBeforeMs_   = 0;
    bool     hasBeaconWindowGate_    = false;
    uint32_t beaconNotBeforeMs_      = 0;
    bool     hasHeartbeatWindowGate_ = false;
    uint32_t heartbeatNotBeforeMs_   = 0;
    bool     hasTimeSyncWindowGate_  = false;
    uint32_t timeSyncNotBeforeMs_    = 0;

    // Time synchronization state (invalid until Gateway replies with valid NTP time)
    bool     timeValid_          = false;
    uint32_t syncedEpochSec_     = 0;
    int32_t  tzOffsetSec_        = 0;
    uint32_t syncedAtMs_         = 0;

    uint32_t forwardedCount_     = 0;
    uint32_t pongSentCount_      = 0;
    uint32_t ackSentCount_             = 0;
    uint32_t heartbeatQueuedCount_     = 0;
    uint32_t heartbeatTxCompletedCount_ = 0;
    uint32_t heartbeatTxFailCount_     = 0;
    uint32_t heartbeatRetryCount_      = 0;
    bool     heartbeatRetryPending_    = false;
    uint8_t  heartbeatRetryAttempts_   = 0;
    uint32_t heartbeatNextRetryAtMs_   = 0;
    bool     lastHeartbeatTxOk_        = false;
    char     lastHeartbeatTxResult_[32] = "NONE";
    uint32_t securityRejectCount_ = 0;
    uint32_t staleSeqRejectCount_ = 0;
    uint32_t txQueueDropCount_    = 0;
    uint32_t otaTxDropCount_      = 0;
    uint32_t relayCmdRxCount_            = 0;
    uint32_t relayCmdAuthFailCount_      = 0;
    uint32_t relayExecSuccessCount_      = 0;
    uint32_t relayExecFailCount_         = 0;
    uint32_t relayAckSealFailCount_      = 0;
    uint32_t relayAckQueueFullCount_     = 0;
    uint32_t relayAckQueueSuccessCount_  = 0;
    uint32_t relayAckTxCompleteCount_    = 0;
    uint32_t relayAckTxFailCount_        = 0;
    uint32_t relayAckRetryCount_         = 0;
    uint32_t relayAckForwardQueueFullCount_ = 0;
    uint32_t relayParentUnavailableCount_ = 0;
    uint32_t gatewayBeaconRxCount_ = 0;
    uint32_t discoveryQueuedCount_ = 0;
    uint32_t discoveryRetryCount_  = 0;
    uint32_t discoveryTxStartedCount_ = 0;
    uint32_t discoveryTxOkCount_      = 0;
    uint32_t discoveryTxFailCount_    = 0;
    uint32_t discoveryEncodeFailCount_ = 0;
    uint32_t packetEncodeFailCount_   = 0;
    uint8_t  discoveryRetryAttempts_  = 0;
    uint32_t discoveryNextRetryAtMs_  = 0;
    bool     hasLastDiscoveryTxCompleted_ = false;
    uint32_t lastDiscoveryTxCompletedMs_  = 0;
    bool     lastDiscoveryTxOk_       = true;
    char     lastDiscoveryTxResult_[24] = "NONE";
    uint32_t routeAssignRxCount_   = 0;
    uint32_t routeAssignAcceptedCount_ = 0;
    uint32_t routeAssignRejectedCount_ = 0;
    uint32_t parentLossCount_      = 0;
    uint32_t parentChangeCount_    = 0;
    uint32_t rawRxPacketCount_     = 0;
    uint32_t rawRxByteCount_       = 0;
    uint32_t packetDecodeOkCount_  = 0;
    uint32_t packetDecodeFailCount_ = 0;
    uint32_t decodeNullOrZeroCount_ = 0;
    uint32_t decodeTooShortCount_ = 0;
    uint32_t decodeTooLongCount_ = 0;
    uint32_t decodeInvalidMagicCount_ = 0;
    uint32_t wrongProtocolVersionCount_ = 0;
    uint32_t decodeWrongPayloadLenCount_ = 0;
    uint32_t decodeCrc16FailCount_ = 0;
    mesh::PacketDecodeStatus lastDecodeStatus_ = mesh::PacketDecodeStatus::OK;
    uint8_t  lastDecodeObservedVersion_ = 0;
    uint16_t lastDecodeObservedMagic_   = 0;
    uint32_t ineligibleParentRejectCount_ = 0;
    uint32_t forwardedBlockedNonActiveCount_ = 0;
    uint32_t duplicatePacketCount_ = 0;
    uint32_t authFailCount_ = 0;
    uint32_t txCompletedCount_ = 0;
    uint32_t txFailCount_ = 0;
    uint32_t routeAssignAckSentCount_ = 0;
    uint32_t routeAssignAckEnqueuedCount_ = 0;
    uint32_t routeAssignAckTxStartedCount_ = 0;
    uint32_t routeAssignAckTxOkCount_ = 0;
    uint32_t routeAssignAckTxFailCount_ = 0;
    uint32_t routeAssignAckRetryCount_ = 0;
    uint32_t routeAssignAckQueueFullCount_ = 0;
    uint32_t routeAssignAckDroppedCount_ = 0;
    uint32_t routeAssignStaleRejectedCount_ = 0;
    uint32_t lastRouteAssignEpoch_ = 0;
    uint32_t lastRouteAssignAckPacketId_ = 0;
    bool     hasLastRouteAssign_ = false;
    uint8_t  lastRouteAssignRegState_ = 0;
    uint64_t lastRouteAssignParentId_ = 0;
    char     lastRouteAssignStateStr_[24] = "NONE";
    char     lastRouteAssignAckQueueResult_[24] = "NONE";
    char     lastRouteAssignAckTxResult_[24] = "NONE";
    char     lastRouteAssignAckDropReason_[32] = "NONE";
    bool     bootRelayRestoreAttempted_ = false;
    bool     bootRelayRestoreFailed_    = false;
    const char* bootRelayRestoreReason_ = "NONE";
    uint32_t decodedGatewayBeaconCount_ = 0;
    uint32_t gatewayBeaconValidCount_   = 0;
    uint32_t gatewayBeaconRejectOriginCount_ = 0;
    uint32_t gatewayBeaconRejectNextHopCount_ = 0;
    uint32_t gatewayBeaconPayloadDecodeFailCount_ = 0;
    uint32_t validBeaconNoParentCount_ = 0;
    bool     hasLastRxPacket_      = false;
    int16_t  lastRxRssi_           = -127;
    float    lastRxSnrDb_          = 0.0f;
    bool     hasLastDecodedMsg_    = false;
    uint8_t  lastDecodedMsgType_   = 0;
    uint32_t lastRxMs_             = 0;
    uint32_t lastGatewayBeaconMs_  = 0;
    bool     discoveryRetryPending_ = false;
    PoleDiagCallback diagCb_        = nullptr;
    void*            diagCtx_       = nullptr;
    PoleRelayDiagCallback relayDiagCb_ = nullptr;
    void*                 relayDiagCtx_ = nullptr;
    bool             keySupplied_   = false;
    std::string      suppliedKeyFingerprint_ = "NONE";
    RelayCmdDiagTrace lastRelayCmdDiag_{};

    void emitDiag(PoleDiagEvent ev,
                  uint64_t primaryParentId,
                  uint64_t backupParentId,
                  uint8_t hopCount,
                  int16_t rssi,
                  uint8_t regState);
    void emitRelayDiag();

    bool     hasPendingOtaStatusRetry_ = false;
    ota::OtaStatusPlain pendingOtaStatusRetry_{};
    bool     lastMissingReqSentOk_  = false;
    uint32_t lastMissingReqSentMs_  = 0;
    uint32_t lastMissingReqSession_ = 0;
    uint16_t lastMissingReqChunk_   = 0;

    struct PendingRelayAckEntry {
        mesh::MeshPacket pkt{};
        uint8_t  retryCount         = 0;
        uint32_t lastAttemptMs      = 0;
        bool     needsFreshPacketId = false;
        bool     wasAlreadyCounted  = false;
    };

    struct PendingRouteAckEntry {
        mesh::MeshPacket pkt{};
        uint32_t routeEpoch         = 0;
        uint8_t  retryCount         = 0;
        uint32_t lastAttemptMs      = 0;
        uint32_t nextRetryMs        = 0;
        bool     needsFreshPacketId = false;
        bool     wasAlreadyCounted  = false;
    };

    struct TxQueueItem {
        mesh::MeshPacket pkt{};
        uint8_t ackRetryCount = 0;
        bool    highPriority  = false;
    };

    struct PoppedAckRetryEntry {
        uint64_t originId   = 0;
        uint32_t packetId   = 0;
        uint8_t  retryCount = 0;
        bool     valid      = false;
    };

    std::vector<TxQueueItem> txQueue_;
    uint8_t consecutiveHighPrioPops_ = 0;
    std::vector<PendingRelayAckEntry> pendingRelayAcks_;
    std::vector<PendingRouteAckEntry> pendingRouteAcks_;
    PoppedAckRetryEntry recentPoppedAckRetries_[8]{};
    size_t poppedAckWriteIdx_ = 0;
    PoppedAckRetryEntry recentPoppedRouteAckRetries_[8]{};
    size_t poppedRouteAckWriteIdx_ = 0;

    void recordPoppedAckRetryCount(uint64_t originId, uint32_t packetId, uint8_t retryCount);
    uint8_t consumePoppedAckRetryCount(uint64_t originId, uint32_t packetId);
    void recordPoppedRouteAckRetryCount(uint64_t originId, uint32_t packetId, uint8_t retryCount);
    uint8_t consumePoppedRouteAckRetryCount(uint64_t originId, uint32_t packetId);
    static uint32_t calculateRouteAckRetryBackoffMs(uint8_t retryCount);
    static uint32_t calculateHeartbeatRetryBackoffMs(uint8_t retryCount);
    bool retainRouteAckForRetry(const mesh::MeshPacket& pkt,
                                uint32_t routeEpoch,
                                bool needsFreshPacketId,
                                bool wasAlreadyCounted,
                                uint32_t nowMs,
                                uint8_t initialRetryCount,
                                uint32_t nextRetryMs);
    void flushPendingRouteAcks(uint32_t nowMs);
    bool hasQueuedOrPendingSelfRouteAck(uint32_t routeEpoch, uint32_t nowMs);

    void evaluateParents(uint32_t nowMs);
    void enqueueBeacon();
    void enqueueDiscoveryReport(uint32_t nowMs);
    void enqueueHeartbeat(uint32_t nowMs);
    void enqueueTimeSyncReq(uint32_t nowMs);
    void evaluateChildHealth(uint32_t nowMs);
    void noteDirectChildHeard(uint64_t childId, uint32_t nowMs);
    void evaluateSchedule(uint32_t nowMs);

    void handleLocalDestination(const mesh::MeshPacket& pkt, int16_t rxRssi, float rxSnrDb, uint32_t nowMs);
    void handleRelayCommand(const mesh::MeshPacket& pkt, uint32_t nowMs);
    void handleScheduleSet(const mesh::MeshPacket& pkt, uint32_t nowMs);
    void handleOtaMeta(const mesh::MeshPacket& pkt);
    void handleOtaChunk(const mesh::MeshPacket& pkt, uint32_t nowMs);
    void handleOtaVerifyAck(const mesh::MeshPacket& pkt, uint32_t nowMs);
    bool enqueueTx(const mesh::MeshPacket& pkt, bool highPriority, uint8_t ackRetryCount = 0);
    void queueOrScheduleOtaStatus(const ota::OtaStatusPlain& st);
    bool sendOtaStatus(const ota::OtaStatusPlain& st);
    RelayAckResult sendRelayAck(uint32_t commandId,
                                uint32_t seq,
                                security::AckExecStatus execStatus,
                                security::RelayOutputState relayState,
                                uint8_t gpioReadback,
                                uint32_t nowMs,
                                uint32_t* outAckPacketId = nullptr);
    bool retainRelayAckForRetry(const mesh::MeshPacket& pkt,
                                bool needsFreshPacketId,
                                bool wasAlreadyCounted,
                                uint32_t nowMs,
                                uint8_t initialRetryCount = 0);
    void flushPendingRelayAcks(uint32_t nowMs);
    void sendScheduleAck(const security::ScheduleAckPlain& ack);
    void forwardUpstream(const mesh::MeshPacket& pkt, uint32_t nowMs);
    void forwardDownstream(const mesh::MeshPacket& pkt);
};

struct PoleLoraDiagContext {
    bool     loraInitialized  = false;
    int8_t   pinNss           = -1;
    int8_t   pinRst           = -1;
    int8_t   pinDio0          = -1;
    int8_t   pinSck           = -1;
    int8_t   pinMiso          = -1;
    int8_t   pinMosi          = -1;
    long     frequencyHz      = 0;
    uint8_t  spreadingFactor  = 0;
    long     signalBandwidthHz = 0;
    uint8_t  codingRateDenom  = 0;
    uint16_t preambleSymbols  = 0;
    bool     crcEnabled       = false;
    uint8_t  txPowerDbm       = 0;
    uint8_t  syncWord         = 0;
    bool     implicitHeader   = false;
    uint32_t nowMs            = 0;
    uint8_t  protocolVersion  = mesh::kProtocolVersion;
    const char* fwVersion     = nullptr;
    const char* regStateSource = "UNKNOWN";
    bool     nvsOpened        = false;
    uint32_t txBeginPacketFailCount = 0;
    uint32_t txWriteFailCount       = 0;
    uint32_t txEndPacketFailCount   = 0;
    lora::Sx1278RxDiagState sx1278{};
};

const char* meshMsgTypeToString(uint8_t msgType);
std::string formatPoleLoraDiagLine(const PoleMeshNode& node, const PoleLoraDiagContext& ctx);
std::string formatPoleDiscoveryDiagLine(const PoleMeshNode& node, const PoleLoraDiagContext& ctx);

} // namespace pole
} // namespace mscb
