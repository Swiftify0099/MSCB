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
#include "ota_protocol.h"
#include "pole_ota_receiver.h"
#include "pole_scheduler.h"
#include "relay_driver.h"
#include "secure_mesh.h"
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
};

struct ChildHealthEntry {
    bool     active          = false;
    uint64_t childId         = 0;
    uint32_t lastHeardMs     = 0;
    bool     offlineReported = false;
};

class PoleMeshNode {
public:
    static constexpr size_t kMaxTrackedChildren = 16;

    explicit PoleMeshNode(uint64_t selfId, PoleMeshConfig cfg = PoleMeshConfig{});

    void tick(uint32_t nowMs);
    void onReceivePacket(const mesh::MeshPacket& pkt, int16_t rxRssi, float rxSnrDb, uint32_t nowMs);
    void reportParentTxFailure(uint32_t nowMs);

    bool popTxPacket(mesh::MeshPacket& outPkt);
    bool hasPendingTx() const { return !txQueue_.empty(); }

    // Phase 3 & 4 security, relay, sensor, schedule, time & recovery hooks
    bool setSecurityKeyHex(const std::string& hexKey, uint32_t bootEpoch = 1);
    void setBootEpoch(uint32_t bootEpoch);
    void restorePersistedState(mesh::RegStateWire regState,
                               uint32_t lastSeq,
                               int8_t persistedDesiredRelayOn, // -1=unset, 0=OFF, 1=ON
                               const PoleSchedule& sched);

    RelayDriver& relay() { return relay_; }
    const RelayDriver& relay() const { return relay_; }
    ZmptVoltageSensor& voltageSensor() { return voltSensor_; }
    const ZmptVoltageSensor& voltageSensor() const { return voltSensor_; }
    PoleScheduler& scheduler() { return scheduler_; }
    const PoleScheduler& scheduler() const { return scheduler_; }
    PoleOtaReceiver& otaReceiver() { return otaReceiver_; }

    // Phase 5 OTA reboot & post-boot verification hooks
    void setPendingOtaVerifySession(uint32_t sessionId);
    bool shouldRebootForOta() const { return otaRebootPending_; }
    uint32_t pendingOtaSessionId() const { return otaPendingVerifySession_; }
    void clearPendingOtaVerify();

    uint64_t selfId() const { return selfId_; }
    bool hasParent() const { return selection_.hasParent; }
    uint64_t primaryParentId() const { return selection_.primaryParentId; }
    uint64_t backupParentId() const { return selection_.backupParentId; }
    uint8_t hopCount() const { return selection_.hopCount; }
    uint8_t linkScore() const { return selection_.primaryLinkScore; }
    uint8_t pathScore() const { return selection_.primaryPathScore; }
    mesh::RegStateWire regState() const { return regState_; }

    uint32_t lastExecutedSeq() const { return lastExecutedSeq_; }
    int8_t desiredRelayOn() const { return desiredRelayOn_; }
    bool isTimeValid() const { return timeValid_; }
    uint32_t currentLocalEpochSec(uint32_t nowMs) const;

    uint32_t forwardedCount() const { return forwardedCount_; }
    uint32_t pongSentCount() const { return pongSentCount_; }
    uint32_t ackSentCount() const { return ackSentCount_; }
    uint32_t heartbeatSentCount() const { return heartbeatSentCount_; }
    uint32_t securityRejectCount() const { return securityRejectCount_; }
    uint32_t staleSeqRejectCount() const { return staleSeqRejectCount_; }

    void setPersistedRegState(mesh::RegStateWire state) { regState_ = state; }
    void setPersistedLastSeq(uint32_t seq) { lastExecutedSeq_ = seq; }
    const mesh::NeighborTable& neighbors() const { return neighbors_; }

private:
    uint64_t selfId_ = 0;
    PoleMeshConfig cfg_{};
    mesh::NeighborTable neighbors_;
    mesh::PacketDeduplicator dedup_;
    mesh::ParentSelectionResult selection_;

    security::SecureMeshCodec codec_;
    RelayDriver relay_;
    ZmptVoltageSensor voltSensor_;
    PoleScheduler scheduler_;
    PoleOtaReceiver otaReceiver_;
    ChildHealthEntry children_[kMaxTrackedChildren]{};

    bool     otaRebootPending_        = false;
    uint32_t otaPendingVerifySession_ = 0;
    bool     otaVerifySent_           = false;

    mesh::RegStateWire regState_ = mesh::RegStateWire::UNREGISTERED_OR_PENDING;
    uint32_t lastExecutedSeq_    = 0;
    int8_t   desiredRelayOn_     = -1; // -1=unset, 0=OFF, 1=ON
    uint32_t nextPacketId_       = 1;
    uint32_t lastSelectionMs_    = 0;
    uint32_t lastBeaconMs_       = 0;
    uint32_t lastDiscoveryMs_    = 0;
    uint32_t lastHeartbeatMs_    = 0;
    uint32_t lastTimeSyncReqMs_  = 0;
    uint32_t nextTimeNonce_      = 1;
    bool discoveryPending_       = true;

    // Time synchronization state (invalid until Gateway replies with valid NTP time)
    bool     timeValid_          = false;
    uint32_t syncedEpochSec_     = 0;
    int32_t  tzOffsetSec_        = 0;
    uint32_t syncedAtMs_         = 0;

    uint32_t forwardedCount_     = 0;
    uint32_t pongSentCount_      = 0;
    uint32_t ackSentCount_       = 0;
    uint32_t heartbeatSentCount_ = 0;
    uint32_t securityRejectCount_ = 0;
    uint32_t staleSeqRejectCount_ = 0;

    std::vector<mesh::MeshPacket> txQueue_;

    void evaluateParents(uint32_t nowMs);
    void enqueueBeacon();
    void enqueueDiscoveryReport(uint32_t nowMs);
    void enqueueHeartbeat(uint32_t nowMs);
    void enqueueTimeSyncReq(uint32_t nowMs);
    void evaluateChildHealth(uint32_t nowMs);
    void noteDirectChildHeard(uint64_t childId, uint32_t nowMs);
    void evaluateSchedule(uint32_t nowMs);

    void handleLocalDestination(const mesh::MeshPacket& pkt, int16_t rxRssi, float rxSnrDb, uint32_t nowMs);
    void handleRelayCommand(const mesh::MeshPacket& pkt);
    void handleScheduleSet(const mesh::MeshPacket& pkt, uint32_t nowMs);
    void handleOtaMeta(const mesh::MeshPacket& pkt);
    void handleOtaChunk(const mesh::MeshPacket& pkt);
    void sendOtaStatus(const ota::OtaStatusPlain& st);
    void sendRelayAck(uint32_t commandId,
                      uint32_t seq,
                      security::AckExecStatus execStatus,
                      security::RelayOutputState relayState,
                      uint8_t gpioReadback);
    void sendScheduleAck(const security::ScheduleAckPlain& ack);
    void forwardUpstream(const mesh::MeshPacket& pkt);
    void forwardDownstream(const mesh::MeshPacket& pkt);
};

} // namespace pole
} // namespace mscb
