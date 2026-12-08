#pragma once

/**
 * @file pole_registry.h
 * @brief Authoritative Gateway Pole Registry managing Pending, Active, and
 *        Deleted states, Parent/Child hierarchy, duplicate protection,
 *        controlled restoration, and cycle-free route computation.
 */

#include <stdint.h>
#include <string>
#include <vector>

#include "mesh_protocol.h"
#include "pole_scheduler.h"

namespace mscb {

enum class PoleRegState : uint8_t {
    PENDING = 0,
    ACTIVE  = 1,
    DELETED = 2
};

enum class PoleOnlineState : uint8_t {
    UNKNOWN           = 0,
    ONLINE            = 1,
    CONFIRMED_OFFLINE = 2
};

enum class DiscoveryOutcome : uint8_t {
    IGNORED_INVALID = 0,
    NEW_PENDING,
    UPDATED_PENDING,
    UPDATED_ACTIVE,
    REDETECTED_DELETED
};

enum class RouteAssignStatus : uint8_t {
    NONE = 0,
    QUEUED,
    LOCAL_TX_OK,
    LOCAL_TX_FAIL,
    DESTINATION_CONFIRMED,
    TIMED_OUT,
    QUEUE_FULL_REJECTED,
    BUILD_FAILED
};

enum class PoleRouteOrigin : uint8_t {
    TOPOLOGY = 0,
    NEW_REGISTER = 1,
    RESTORE = 2,
    REREGISTER = 3,
    DELETE = 4
};

enum class RelayFeedbackSource : uint8_t {
    NONE = 0,
    HEARTBEAT,
    RELAY_ACK,
    RELAY_UNCONFIGURED,
    GPIO_READBACK_FAIL,
    CMD_TIMEOUT,
    HEARTBEAT_UNKNOWN
};

struct CandidateParentInfo {
    uint64_t nodeId    = 0;
    uint8_t  hopCount  = 0xFF;
    uint8_t  linkScore = 0;
    int16_t  rssi      = -127;
    int8_t   snrX4     = 0;
};

struct PhaseVoltageTelemetry {
    bool     currentValid       = false;
    uint8_t  currentStatus      = static_cast<uint8_t>(mesh::VoltageSensorStatus::UNCALIBRATED);
    uint16_t currentDeciV       = 0;
    uint32_t currentEpochSec    = 0;

    bool     lastKnownValid     = false;
    uint16_t lastKnownDeciV     = 0;
    uint32_t lastKnownEpochSec  = 0;
};

struct PoleRecord {
    uint64_t poleId = 0;
    std::string name;
    std::string location;

    PoleRegState state = PoleRegState::PENDING;

    uint64_t parentId            = mesh::kGatewayNodeId;
    uint64_t recommendedParentId = mesh::kGatewayNodeId;
    uint64_t backupParentId      = 0;

    uint8_t  hopCount  = 0xFF;
    int16_t  rssi      = -127;
    int8_t   snrX4     = 0;
    uint8_t  linkScore = 0;
    uint8_t  pathScore = 0;

    uint32_t lastSeenMs         = 0;
    uint32_t registeredEpochSec = 0;
    uint32_t deletedEpochSec    = 0;

    // Phase 3 command state (confirmed ONLY by destination ACK)
    // plus live hardware output reported by authenticated RELAY_ACK or Heartbeat telemetry
    uint32_t lastCmdSeq            = 0;
    uint32_t lastAckedRelaySeq     = 0;
    uint8_t  confirmedRelayState   = 2; // 0=OFF, 1=ON, 2=UNKNOWN/UNCONFIRMED
    RelayFeedbackSource relayFeedbackSource = RelayFeedbackSource::NONE;
    std::string relayUnconfirmedReason      = "Awaiting first Heartbeat telemetry or RELAY_ACK";

    // Phase 4 live monitoring, voltage, heartbeat, offline tracking & schedule
    PoleOnlineState onlineState       = PoleOnlineState::UNKNOWN;
    uint32_t lastHeartbeatMs          = 0;
    uint32_t lastSuccessfulCommMs     = 0;
    uint32_t lastSuccessfulCommEpochSec = 0;
    uint32_t offlineSinceMs           = 0;
    uint32_t recoveryGraceUntilMs     = 0;
    bool     offlineAlertSent         = false;

    // R Phase (compatible with legacy single-phase fields)
    bool     currentVoltageValid      = false;
    uint8_t  currentVoltageStatus     = static_cast<uint8_t>(mesh::VoltageSensorStatus::UNCALIBRATED);
    uint16_t currentVoltageDeciV      = 0;
    uint32_t currentVoltageEpochSec   = 0;

    bool     lastKnownVoltageValid    = false;
    uint16_t lastKnownVoltageDeciV    = 0;
    uint32_t lastKnownVoltageEpochSec = 0;

    // Independent Y and B Phases
    bool                   threePhaseTelemetrySeen = false;
    PhaseVoltageTelemetry  phaseY{};
    PhaseVoltageTelemetry  phaseB{};

    PhaseVoltageTelemetry phaseRTelemetry() const {
        PhaseVoltageTelemetry p;
        p.currentValid      = currentVoltageValid;
        p.currentStatus     = currentVoltageStatus;
        p.currentDeciV      = currentVoltageDeciV;
        p.currentEpochSec   = currentVoltageEpochSec;
        p.lastKnownValid    = lastKnownVoltageValid;
        p.lastKnownDeciV    = lastKnownVoltageDeciV;
        p.lastKnownEpochSec = lastKnownVoltageEpochSec;
        return p;
    }

    bool     poleTimeValid            = false;
    PoleSchedule schedule{};

    bool     redetectedAfterDelete           = false;
    bool     pendingNotified                 = false; // True ONLY after Telegram send confirms delivery
    bool     redetectNotified                = false; // True ONLY after Telegram send confirms delivery
    bool     pendingNoticeQueued             = false;
    bool     pendingNoticeDeliveryAttempted  = false;
    bool     pendingNoticeDelivered          = false;
    std::string pendingNoticeLastFailure     = "NONE";
    uint32_t pendingNoticeRetryCount         = 0;

    bool     redetectNoticeQueued            = false;
    bool     redetectNoticeDeliveryAttempted = false;
    bool     redetectNoticeDelivered         = false;
    std::string redetectNoticeLastFailure    = "NONE";
    uint32_t redetectNoticeRetryCount        = 0;

    RouteAssignStatus routeAssignStatus            = RouteAssignStatus::NONE;
    uint32_t          routeEpoch                   = 0;
    uint32_t          lastRouteAssignTxMs          = 0;
    uint32_t          lastRouteAssignAckMs         = 0;
    uint8_t           routeAssignTxAttempts        = 0;
    std::string       routeAssignLastFailure       = "NONE";
    bool              pendingRouteAssignUnresolved = false;
    PoleRouteOrigin   routeAssignOrigin            = PoleRouteOrigin::TOPOLOGY;

    // Last destination-confirmed route snapshot (used to suppress redundant periodic ROUTE_ASSIGNs)
    uint8_t               confirmedRegState            = 0xFF;
    uint64_t              confirmedParentId            = 0;
    std::vector<uint64_t> confirmedRouteHops;
    uint32_t              routeAssignRetryCooldownUntilMs = 0;
    uint8_t               routeAssignRecoveryCycles    = 0;

    std::vector<CandidateParentInfo> candidates;
};

class PoleRegistry {
public:
    static constexpr size_t kMaxPoleNameLen     = 32;  // UTF-8 codepoints
    static constexpr size_t kMaxPoleLocationLen = 48;  // UTF-8 codepoints
    static constexpr size_t kMaxPoleNameBytes     = 96;  // Hard byte cap (32 * 3B Devanagari)
    static constexpr size_t kMaxPoleLocationBytes = 144; // Hard byte cap (48 * 3B Devanagari)

    void clear();
    size_t count() const { return records_.size(); }
    const std::vector<PoleRecord>& all() const { return records_; }

    const PoleRecord* find(uint64_t poleId) const;
    PoleRecord* findMutable(uint64_t poleId);

    std::vector<PoleRecord> listByState(PoleRegState state) const;
    std::vector<PoleRecord> getChildrenOf(uint64_t parentId, bool activeOnly = true) const;
    std::vector<PoleRecord> getDescendantsOf(uint64_t rootParentId, bool activeOnly = true) const;

    bool updateRelayFeedback(uint64_t poleId, uint32_t seq, uint8_t confirmedRelayState);
    bool recordRelayExecutionFailure(uint64_t poleId, uint32_t seq, uint8_t execStatus);
    bool recordRelayCommandTimeout(uint64_t poleId, uint32_t seq);
    bool recordDispatchedCmdSeq(uint64_t poleId, uint32_t seq);
    static const char* relayFeedbackSourceToString(RelayFeedbackSource src);
    static std::string describeRelayStatusReason(const PoleRecord& rec);
    bool updateHeartbeatTelemetry(const mesh::HeartbeatPayload& hb,
                                  uint32_t nowMs,
                                  uint32_t nowEpochSec);
    bool setPoleSchedule(uint64_t poleId, const PoleSchedule& sched, uint32_t nextSchedSeq);

    // Handles incoming discovery telemetry without creating duplicate records
    // or auto-reactivating Deleted Poles.
    DiscoveryOutcome onDiscoveryReport(const mesh::DiscoveryReportPayload& report,
                                       uint32_t nowMs);

    // Registration, deletion, and controlled restoration
    bool registerPendingPole(uint64_t poleId,
                             const std::string& name,
                             const std::string& location,
                             uint64_t selectedParentId,
                             uint32_t epochSec,
                             std::string& outError);

    bool deletePole(uint64_t poleId, uint32_t epochSec, std::string& outError);

    bool restoreDeletedPole(uint64_t poleId, uint32_t epochSec, std::string& outError);

    bool reregisterDeletedPole(uint64_t poleId,
                               const std::string& name,
                               const std::string& location,
                               uint64_t selectedParentId,
                               uint32_t epochSec,
                               std::string& outError);

    bool markPendingNoticeQueued(uint64_t poleId, bool queued, const std::string& failureReason = "");
    bool recordPendingNoticeResult(uint64_t poleId, bool delivered, const std::string& failureReason = "");
    bool markRedetectNoticeQueued(uint64_t poleId, bool queued, const std::string& failureReason = "");
    bool recordRedetectNoticeResult(uint64_t poleId, bool delivered, const std::string& failureReason = "");
    bool markPendingNotified(uint64_t poleId);
    bool markRedetectNotified(uint64_t poleId);

    bool updateRouteAssignLifecycle(uint64_t poleId,
                                    RouteAssignStatus st,
                                    uint32_t routeEpoch,
                                    uint32_t nowMs,
                                    uint8_t attempts,
                                    const std::string& failureReason,
                                    bool unresolved);
    bool confirmRouteAssign(uint64_t poleId,
                            uint32_t routeEpoch,
                            uint32_t nowMs,
                            uint8_t attempts,
                            uint8_t appliedRegState,
                            uint64_t confirmedParentId,
                            const std::vector<uint64_t>& confirmedRouteHops);
    bool setRouteAssignCooldown(uint64_t poleId,
                                uint32_t cooldownUntilMs,
                                bool incrementRecoveryCycle = false);
    static const char* routeAssignStatusToString(RouteAssignStatus st);
    static bool isOperationalForRelay(const PoleRecord& rec, std::string* outReason = nullptr);
    bool canOperateRelay(uint64_t poleId, std::string* outReason = nullptr) const;

    // Validates whether setting parent of `poleId` to `candidateParentId` is loop-free
    bool wouldCreateCycle(uint64_t poleId, uint64_t candidateParentId) const;

    // Computes downstream route [Hop1, ..., targetPoleId] from Gateway -> Target
    bool computeRouteTo(uint64_t targetPoleId, std::vector<uint64_t>& outRouteHops) const;

    // Serialization support (used by LittleFS store and tests)
    void loadRecords(std::vector<PoleRecord>&& records);

private:
    std::vector<PoleRecord> records_;

    bool validateNameAndLocation(const std::string& name,
                                 const std::string& location,
                                 std::string& outError) const;
    bool validateParentChoice(uint64_t poleId,
                              uint64_t parentId,
                              std::string& outError) const;
    void applyReportMetrics(PoleRecord& rec,
                            const mesh::DiscoveryReportPayload& report,
                            uint32_t nowMs);
    void resetRouteAssignPending(PoleRecord& rec);
};

} // namespace mscb
