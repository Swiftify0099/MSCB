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

enum class MeshNoticeType : uint8_t {
    NONE = 0,
    NEW_PENDING_POLE,
    REDETECTED_DELETED_POLE,
    MESH_PING_REPLY,
    CMD_ACK_RESULT,
    CMD_TIMEOUT_RESULT,
    POLE_OFFLINE_ALERT,
    POLE_RECOVERY_ALERT,
    SCHEDULE_ACK_RESULT,
    POLE_OTA_EVENT,
    ROUTE_ASSIGN_RESULT
};

struct MeshAdminNotice {
    MeshNoticeType type = MeshNoticeType::NONE;
    uint64_t poleId     = 0;
    uint64_t parentId   = 0;
    uint8_t  hopCount   = 0;
    int16_t  rssi       = -127;
    int8_t   snrX4      = 0;
    uint8_t  linkScore  = 0;
    uint32_t rttMs      = 0;

    // Phase 3 command feedback
    uint32_t commandId  = 0;
    uint32_t seq        = 0;
    CommandStatus cmdStatus = CommandStatus::QUEUED;
    uint8_t actualRelayState = 2;
    uint8_t gpioReadback = 0xFF;

    // Phase 4 health & schedule feedback
    uint32_t lastCommEpochSec      = 0;
    uint32_t offlineDurationSec    = 0;
    bool     hasLastKnownVoltage   = false;
    uint16_t lastKnownVoltageDeciV = 0;
    uint8_t  schedAckStatus        = 0;
    bool     schedEnabled          = false;
    uint8_t  schedOnHour           = 0;
    uint8_t  schedOnMinute         = 0;
    uint8_t  schedOffHour          = 0;
    uint8_t  schedOffMinute        = 0;
    RouteAssignStatus routeAssignStatus = RouteAssignStatus::NONE;
    uint8_t  appliedRegState       = 0;
    char detail[96]{};
};

struct GatewayPoleCmdDiag {
    uint64_t poleId               = 0;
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
    char     lastTxResult[24]     = "NONE";
    char     lastRetrySched[28]   = "NONE";
    char     lastAckAuth[28]      = "NONE";
    char     lastAckMatch[32]     = "NONE";
    char     lastFinalResult[32]  = "NONE";
};

class GatewayMesh {
public:
    GatewayMesh(LoraRadio& radio,
                PoleRegistryStore& registry,
                ConfigStore& configStore,
                GatewayOtaManager& otaMgr);

    void setNonceStore(security::INonceStore* store) { codec_.setNonceStore(store); }
    void setCommandIdStore(ICommandIdStore* store);
    void begin();
    void poll();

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
    void syncSecurityKeyNow() { syncSecurityKey(); }
    bool dequeueAdminNotice(MeshAdminNotice& outNotice);
    bool isSecurityReady() const;
    std::string keyFingerprint() const;
    security::NonceManagerStatus securityNonceStatus() const { return codec_.nonceStatus(); }
    bool isOperational() const { return cmdMutex_ != nullptr && noticeQueue_ != nullptr; }

    uint32_t rxPacketCount() const { return rxCount_; }
    uint32_t txPacketCount() const { return txCount_; }
    uint32_t meshPollCount() const { return meshPollCount_; }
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
        if (packetDecodeFailCount_ > 0) {
            return "PACKET_DECODE_FAILED";
        }
        return schedReason;
    }
    const std::string& lastRadioTxDetail() const { return beaconScheduler_.lastRadioTxDetail(); }
    uint32_t packetDecodeOkCount() const { return packetDecodeOkCount_; }
    uint32_t packetDecodeFailCount() const { return packetDecodeFailCount_; }
    uint32_t wrongProtocolVersionCount() const { return wrongProtocolVersionCount_; }
    uint32_t routeAssignAckRxCount() const { return routeAssignAckRxCount_; }
    uint32_t routeAssignTimeoutCount() const { return pendingRouteAssigns_.totalAckTimeouts(); }
    void noteBootValidationHalted() { beaconScheduler_.noteBootValidationBlocked(); }
    uint32_t discoveryRxCount() const { return discoveryRxCount_; }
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
    QueueHandle_t noticeQueue_ = nullptr;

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
    uint32_t packetDecodeOkCount_ = 0;
    uint32_t packetDecodeFailCount_ = 0;
    uint32_t wrongProtocolVersionCount_ = 0;
    uint32_t routeAssignAckRxCount_ = 0;
    bool     routeDispatchTurn_ = true;
    uint32_t discoveryRxCount_ = 0;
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

    GatewayPoleCmdDiag& findOrAddPoleDiagLocked(uint64_t poleId);
    void syncSecurityKey();
    void sendGatewayBeacon();
    void dispatchNextQueuedCommand();
    void dispatchPendingRouteAssigns();
    void pollRouteAssignAckTimeouts(uint32_t nowMs);
    bool buildRouteAssignPacket(uint64_t poleId, uint32_t routeEpoch, mesh::MeshPacket& outPkt);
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
