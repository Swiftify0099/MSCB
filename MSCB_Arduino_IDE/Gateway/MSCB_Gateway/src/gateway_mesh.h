#pragma once

/**
 * @file gateway_mesh.h
 * @brief Gateway LoRa mesh coordinator: periodic beacons, discovery ingestion,
 *        encrypted AES-128-GCM relay command dispatch with SEQ supersession,
 *        and verified end-to-end destination ACK handling.
 */

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <stdint.h>
#include <string>
#include <vector>

#include "command_manager.h"
#include "config_store.h"
#include "gateway_ota.h"
#include "gateway_reliability.h"
#include "lora_radio.h"
#include "lora_radio_config.h"
#include "mesh_protocol.h"
#include "offline_monitor.h"
#include "ota_protocol.h"
#include "pole_registry_store.h"
#include "secure_mesh.h"

namespace mscb {

struct GatewayPoleRouteDiag {
    uint64_t poleId               = 0;
    uint32_t routeAssignTxCount   = 0;
    uint32_t routeAssignRetryCount = 0;
    uint32_t ackRxCount           = 0;
    uint32_t ackMismatchCount     = 0;
    uint32_t timeoutCount         = 0;
    uint32_t dupSuppressedCount   = 0;
    uint32_t lastEpoch            = 0;
    uint32_t lastAckEpoch         = 0;
    uint32_t lastTimeoutMs        = 0;
    uint8_t  lastHopCount         = 1;
    char     lastTrigger[28]      = "NONE";
    char     lastResult[32]       = "NONE";
};

struct GatewayPoleCmdDiag {
    uint64_t poleId               = 0;
    uint64_t lastDestPoleId       = 0;
    uint32_t cmdTxCount           = 0;
    uint32_t cmdRetryCount        = 0;
    uint32_t ackRxCount           = 0;
    uint32_t ackAuthFailCount     = 0;
    uint32_t ackUnmatchedCount    = 0;
    uint32_t cmdTimeoutCount      = 0;
    uint32_t lastCommandId        = 0;
    uint32_t lastSeq              = 0;
    uint8_t  lastAttempt          = 0;
    uint8_t  lastMaxAttempts      = 0;
    uint8_t  lastHopCount         = 0;
    uint32_t lastPacketId         = 0;
    uint32_t lastTimeoutMs        = 0;
    uint8_t  lastRelayState       = static_cast<uint8_t>(security::RelayOutputState::UNKNOWN);
    uint8_t  lastGpioReadback     = 0xFF;
    char     lastTxResult[24]     = "NONE";
    char     lastRetrySched[28]   = "NONE";
    char     lastAckAuth[28]      = "NONE";
    char     lastAckMatch[32]     = "NONE";
    char     lastFinalResult[32]  = "NONE";
    char     lastFailureReason[48] = "NONE";
};

class GatewayMesh {
public:
    GatewayMesh(LoraRadio& radio,
                PoleRegistryStore& registry,
                ConfigStore& configStore,
                GatewayOtaManager& otaMgr);

    void setNonceStore(security::INonceStore* store) { codec_.setNonceStore(store); }
    void setCommandIdStore(ICommandIdStore* store);
    void setBootSessionContext(uint32_t bootEpoch, uint32_t sessionNonce, ResetReasonCode resetReason);
    void begin();
    void poll();

    void resetRouteNoticeTracking(uint64_t poleId);
    bool sendRouteAssign(uint64_t poleId, std::string* outDetail = nullptr);
    bool sendMeshPing(uint64_t targetPoleId, std::string& outError);

    // Phase 3 encrypted command dispatch with mandatory latest-command supersession
    bool enqueueRelayCommands(const std::vector<CommandTargetSpec>& targets,
                              uint8_t action,
                              CommandScope scope,
                              EnqueueBatchResult& outResult,
                              std::string& outError);

    // Phase 4 encrypted schedule dispatch & time sync helpers
    bool sendScheduleToPole(uint64_t poleId, const PoleSchedule& sched, std::string& outError);
    static bool isGatewayTimeValid(uint32_t& outUnixEpoch);

    // Phase 5 LoRa Multi-Hop Pole OTA campaign
    bool startPoleOtaCampaign(const std::vector<PoleRecord>& targets, std::string& outError);
    std::vector<ota::OtaPoleJob> snapshotOtaJobs() const;
    bool isPoleOtaRunning() const;

    std::vector<PoleCommandRecord> snapshotRecentCommands(size_t maxItems = 32) const;
    std::vector<PoleCommandRecord> snapshotLatestCommandsPerPole() const;
    std::vector<GatewayPoleCmdDiag> snapshotPoleCmdDiags() const;
    std::vector<GatewayPoleRouteDiag> snapshotPoleRouteDiags() const;
    void syncSecurityKeyNow() { syncSecurityKey(); }
    bool dequeueAdminNotice(MeshAdminNotice& outNotice);
    bool isSecurityReady() const;
    std::string keyFingerprint() const;
    security::NonceManagerStatus securityNonceStatus() const { return codec_.nonceStatus(); }
    bool isOperational() const { return cmdMutex_ != nullptr && noticeMutex_ != nullptr; }

    uint32_t rxPacketCount() const { return rxCount_; }
    uint32_t txPacketCount() const { return txCount_; }
    uint32_t meshPollCount() const { return meshPollCount_; }
    uint32_t rawRxPacketCount() const { return rxStats_.rawRxPacketCount; }
    uint32_t rawRxByteCount() const { return rxStats_.rawRxByteCount; }
    uint32_t beaconTxCount() const { return beaconScheduler_.txOkCount(); }
    uint32_t beaconAttemptCount() const { return beaconScheduler_.attemptCount(); }
    uint32_t beaconEncodeOkCount() const { return beaconScheduler_.encodeOkCount(); }
    uint32_t beaconTxFailCount() const { return beaconScheduler_.txFailCount(); }
    uint32_t beaconBlockedPacerCount() const { return beaconScheduler_.blockedPacerCount(); }
    uint32_t beaconLastSeq() const { return beaconScheduler_.lastSeq(); }
    uint32_t beaconLastTxMs() const { return beaconScheduler_.lastTxAttemptMs(); }
    const char* beaconSchedulerStateStr() const {
        return gatewayBeaconStageToString(beaconScheduler_.currentState());
    }
    const char* beaconLastTxResultStr() const {
        return gatewayBeaconStageToString(beaconScheduler_.lastTxResult());
    }
    std::string lastFailureReason() const {
        const std::string& schedReason = beaconScheduler_.lastFailureReason();
        if (schedReason != "NONE" && schedReason != "NOT_SCHEDULED") {
            return schedReason;
        }
        if (rxStats_.packetDecodeFailCount > 0) {
            return "PACKET_DECODE_FAILED";
        }
        return schedReason;
    }
    const std::string& lastRadioTxDetail() const { return beaconScheduler_.lastRadioTxDetail(); }
    uint32_t packetDecodeOkCount() const { return rxStats_.packetDecodeOkCount; }
    uint32_t packetDecodeFailCount() const { return rxStats_.packetDecodeFailCount; }
    uint32_t wrongProtocolVersionCount() const { return rxStats_.wrongProtocolVersionCount; }
    uint32_t invalidPacketLenCount() const { return rxStats_.invalidPacketLenCount; }
    uint32_t decodeInvalidMagicCount() const { return rxStats_.invalidMagicCount; }
    uint32_t decodeCrc16FailCount() const { return rxStats_.decodeCrc16FailCount; }
    uint32_t protocolRejectionCount() const { return rxStats_.protocolRejectionCount; }
    uint32_t duplicatePacketCount() const { return rxStats_.duplicatePacketCount; }
    uint32_t authFailCount() const { return authFailCount_; }
    uint32_t txFailCount() const { return txFailCount_; }
    bool hasLastRxPacket() const { return hasLastRxPacket_; }
    int16_t lastRxRssi() const { return rxStats_.lastRxRssi; }
    float lastRxSnrDb() const { return rxStats_.lastRxSnrDb; }
    bool hasLastRxMsg() const { return rxStats_.hasLastRxMsg; }
    uint8_t lastRxMsgType() const { return rxStats_.lastRxMsgType; }
    const char* lastRejectionReason() const { return rxStats_.lastRejectionReason; }
    uint32_t lastRejectionMs() const { return rxStats_.lastRejectionMs; }
    const GatewayRxPipelineStats& rxPipelineStats() const { return rxStats_; }
    const BootSessionCorrelation& bootSession() const { return bootSession_; }
    const char* bootSessionIdStr() const { return bootSession_.sessionId; }
    uint32_t routeAssignAckRxCount() const { return routeAssignAckRxCount_; }
    uint32_t routeAssignTimeoutCount() const { return pendingRouteAssigns_.totalAckTimeouts(); }
    uint32_t routeAssignSentCount() const { return routeAssignSentCount_; }
    uint32_t routeAssignDuplicateSuppressedCount() const { return routeAssignDuplicateSuppressedCount_; }
    uint32_t routeAssignAckStaleCount() const { return routeAssignAckStaleCount_; }
    uint32_t routeAssignAckDuplicateCount() const { return routeAssignAckDuplicateCount_; }
    uint32_t routeAssignAckMalformedCount() const { return routeAssignAckMalformedCount_; }
    uint32_t routeAssignAckMismatchCount() const {
        return pendingRouteAssigns_.totalAckEpochMismatch() + routeAssignAckMismatchExtraCount_;
    }
    uint32_t routeAssignRecoveryCount() const { return routeAssignRecoveryCount_; }
    uint32_t routeNoticeSuppressedCount() const { return routeNoticeTracker_.suppressedCount(); }
    uint32_t meshNoticeDroppedCount() const;
    uint32_t meshNoticeCoalescedCount() const;
    uint32_t meshNoticeCancelledCount() const;
    size_t meshNoticeBufferDepth() const;
    size_t routeAssignQueueDepth() const;
    size_t routeAssignAwaitingAckCount() const;
    void noteBootValidationHalted() { beaconScheduler_.noteBootValidationBlocked(); }
    uint32_t discoveryRxCount() const { return rxStats_.discoveryRxCount; }
    uint32_t discoveryAcceptedCount() const { return rxStats_.discoveryAcceptedCount; }
    uint32_t discoveryRejectedCount() const { return rxStats_.discoveryRejectedCount; }
    uint32_t discoveryNewPendingCount() const { return rxStats_.discoveryNewPendingCount; }
    uint32_t discoveryUpdatedPendingCount() const { return rxStats_.discoveryUpdatedPendingCount; }
    uint32_t discoveryUpdatedActiveCount() const { return rxStats_.discoveryUpdatedActiveCount; }
    uint32_t discoveryRedetectedDeletedCount() const { return rxStats_.discoveryRedetectedDeletedCount; }
    uint32_t registryUpdateOkCount() const { return rxStats_.registryUpdateOkCount; }
    uint32_t registryUpdateFailCount() const { return rxStats_.registryUpdateFailCount; }
    bool hasLastDiscovery() const { return rxStats_.hasLastDiscovery; }
    uint64_t lastDiscoveryPoleId() const { return rxStats_.lastDiscoveryPoleId; }
    int16_t lastDiscoveryRssi() const { return rxStats_.lastDiscoveryRssi; }
    float lastDiscoverySnrDb() const { return rxStats_.lastDiscoverySnrDb; }
    uint32_t lastDiscoveryMs() const { return rxStats_.lastDiscoveryMs; }
    uint32_t discoveryDecodeFailCount() const { return discoveryDecodeFailCount_; }
    uint32_t registryNewPendingCount() const { return registryNewPendingCount_; }
    uint32_t noticeQueueOkCount() const { return noticeQueueOkCount_; }
    uint32_t noticeQueueFailCount() const { return noticeQueueFailCount_; }
    uint32_t relayCmdTxCount() const { return relayCmdTxCount_; }
    uint32_t relayCmdRetryCount() const { return relayCmdRetryCount_; }
    uint32_t ackRxCount() const { return ackRxCount_; }
    uint32_t ackAuthFailCount() const { return ackAuthFailCount_; }
    uint32_t unmatchedAckCount() const { return unmatchedAckCount_; }
    uint32_t commandTimeoutCount() const { return commandTimeoutCount_; }

private:
    LoraRadio& radio_;
    PoleRegistryStore& registry_;
    ConfigStore& configStore_;
    GatewayOtaManager& otaMgr_;

    mesh::PacketDeduplicator dedup_;
    security::SecureMeshCodec codec_;
    CommandManager cmdMgr_;
    OfflineMonitor offlineMonitor_;
    ota::OtaCampaignManager otaCampaign_;
    mutable SemaphoreHandle_t cmdMutex_ = nullptr;
    mutable SemaphoreHandle_t noticeMutex_ = nullptr;
    PriorityMeshNoticeBuffer noticeBuffer_;
    RouteAssignNoticeTracker routeNoticeTracker_;

    std::string activeKeyHex_;
    uint32_t activeKeyRevision_ = 0xFFFFFFFFUL;
    uint32_t lastCmdDispatchMs_ = 0;
    uint32_t lastOfflineEvalMs_ = 0;
    ota::RadioTxPacer txPacer_{ota::RadioTxPacer::kDefaultGatewayGuardMs, lora::kActiveRadioConfig};
    GatewayBeaconScheduler beaconScheduler_{};
    uint32_t nextPacketId_ = 1;
    uint32_t nextRouteEpoch_ = 1;
    uint32_t nextPingNonce_ = 1;
    uint32_t pendingPingNonce_ = 0;
    uint64_t pendingPingTarget_ = 0;
    uint32_t pendingPingTxMs_ = 0;

    uint32_t meshPollCount_ = 0;
    uint32_t rxCount_ = 0;
    uint32_t txCount_ = 0;
    GatewayRxPipelineStats rxStats_{};
    uint32_t authFailCount_ = 0;
    uint32_t txFailCount_ = 0;
    bool     hasLastRxPacket_ = false;
    BootSessionCorrelation bootSession_{};
    uint32_t routeAssignAckRxCount_ = 0;
    uint32_t routeAssignSentCount_ = 0;
    uint32_t routeAssignDuplicateSuppressedCount_ = 0;
    uint32_t routeAssignAckStaleCount_ = 0;
    uint32_t routeAssignAckDuplicateCount_ = 0;
    uint32_t routeAssignAckMalformedCount_ = 0;
    uint32_t routeAssignAckMismatchExtraCount_ = 0;
    uint32_t routeAssignRecoveryCount_ = 0;
    bool     routeDispatchTurn_ = true;
    uint32_t discoveryDecodeFailCount_ = 0;
    uint32_t registryNewPendingCount_ = 0;
    uint32_t noticeQueueOkCount_ = 0;
    uint32_t noticeQueueFailCount_ = 0;
    uint32_t relayCmdTxCount_ = 0;
    uint32_t relayCmdRetryCount_ = 0;
    uint32_t ackRxCount_ = 0;
    uint32_t ackAuthFailCount_ = 0;
    uint32_t unmatchedAckCount_ = 0;
    uint32_t commandTimeoutCount_ = 0;
    uint32_t lastAckAuthFailLogMs_ = 0;
    uint32_t lastUnmatchedAckLogMs_ = 0;
    uint32_t lastBeaconFailLogMs_ = 0;
    uint32_t lastRxDecodeFailLogMs_ = 0;
    PendingRouteAssignQueue pendingRouteAssigns_;
    std::vector<GatewayPoleCmdDiag> poleCmdDiags_;
    std::vector<GatewayPoleRouteDiag> poleRouteDiags_;

    GatewayPoleCmdDiag& findOrAddPoleDiagLocked(uint64_t poleId);
    GatewayPoleRouteDiag& findOrAddPoleRouteDiagLocked(uint64_t poleId);
    void syncSecurityKey();
    void sendGatewayBeacon();
    void dispatchNextQueuedCommand();
    bool initiateRouteAssign(uint64_t poleId,
                             uint32_t reuseEpoch,
                             bool trackNotice,
                             RouteAssignTrigger trigger,
                             uint32_t initialDelayMs,
                             std::string* outDetail = nullptr);
    void dispatchPendingRouteAssigns();
    void pollRouteAssignAckTimeouts(uint32_t nowMs);
    bool buildRouteAssignPacket(uint64_t poleId, uint32_t routeEpoch, mesh::MeshPacket& outPkt);
    void emitRecoveryAlertNotice(const HealthAlertEvent& recEv);
    void emitRouteAssignNotice(const PoleRecord& rec,
                               RouteAssignStatus status,
                               uint8_t appliedRegState,
                               uint64_t parentId,
                               uint8_t hopCount,
                               uint32_t routeEpoch,
                               const char* detail);
    void drivePoleOtaCampaign();
    bool sendOtaVerifyAck(uint64_t poleId, uint32_t sessionId);
    void handleIncomingPacket(const mesh::MeshPacket& pkt, int rxRssi, float rxSnr);
    bool enqueueNotice(const MeshAdminNotice& notice);
    bool transmitPacket(const mesh::MeshPacket& pkt);
};

} // namespace mscb
