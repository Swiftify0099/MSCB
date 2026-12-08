#pragma once

/**
 * @file gateway_reliability.h
 * @brief Portable, unit-testable reliability primitives for Gateway persistence,
 *        ROUTE_ASSIGN deferred/retry dispatch, and Telegram callback/queue guards.
 */

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

#include "command_manager.h"
#include "lora_radio_config.h"
#include "ota_protocol.h"
#include "pole_registry.h"

namespace mscb {

enum class ResetReasonCode : uint8_t {
    UNKNOWN = 0,
    POWERON,
    EXT,
    SW,
    PANIC,
    INT_WDT,
    TASK_WDT,
    WDT,
    DEEPSLEEP,
    BROWNOUT,
    SDIO,
    USB,
    JTAG,
    PWR_GLITCH,
    CPU_LOCKUP
};

const char* resetReasonToString(ResetReasonCode reason);
bool isBrownoutResetReason(ResetReasonCode reason);
void formatBootSessionId(uint32_t bootEpoch, uint32_t sessionNonce, char* out, size_t outSize);

struct BootSessionCorrelation {
    uint32_t        bootEpoch                   = 0;
    uint32_t        sessionNonce                = 0;
    ResetReasonCode resetReason                 = ResetReasonCode::UNKNOWN;
    bool            brownoutDetected            = false;
    uint32_t        interruptedRouteAssignCount = 0;
    uint32_t        interruptedCommandCount     = 0;
    char            sessionId[24]{};

    void init(uint32_t epoch, uint32_t nonce, ResetReasonCode reason);
    bool matchesSession(uint32_t txnBootEpoch, uint32_t txnSessionNonce) const;
};

class IAtomicFsBackend {
public:
    virtual ~IAtomicFsBackend() = default;
    virtual bool exists(const char* path) const = 0;
    virtual bool readAll(const char* path, std::string& outData) const = 0;
    virtual bool writeAll(const char* path, const std::string& data) = 0;
    virtual bool renameFile(const char* fromPath, const char* toPath) = 0;
    virtual bool removeFile(const char* path) = 0;
};

enum class AtomicSaveStatus : uint8_t {
    OK = 0,
    EMPTY_PAYLOAD,
    FAIL_WRITE_TEMP,
    FAIL_READBACK_OPEN,
    FAIL_READBACK_MISMATCH,
    FAIL_VALIDATION,
    FAIL_BACKUP_ROTATE,
    FAIL_COMMIT_RENAME
};

enum class AtomicLoadStatus : uint8_t {
    FRESH_EMPTY = 0,
    PRIMARY_OK,
    BACKUP_RECOVERED,
    FAILED_CORRUPT
};

typedef bool (*RegistryPayloadValidator)(const std::string& payload);

AtomicSaveStatus saveAtomicWithBackup(IAtomicFsBackend& fs,
                                      const char* primaryPath,
                                      const char* tempPath,
                                      const char* backupPath,
                                      const std::string& payload,
                                      RegistryPayloadValidator validator);

AtomicLoadStatus loadWithBackupFallback(IAtomicFsBackend& fs,
                                        const char* primaryPath,
                                        const char* backupPath,
                                        RegistryPayloadValidator validator,
                                        std::string& outPayload);

/**
 * @brief Bounded ring buffer preventing duplicate Telegram callback_query execution.
 */
class CallbackDeduplicator {
public:
    static constexpr size_t kCapacity = 24;

    // Returns true if queryId is ALREADY seen (duplicate -> skip execution);
    // returns false and records queryId if it is new.
    bool seenOrRecord(const std::string& queryId);
    void clear();
    size_t size() const { return count_; }

private:
    std::string ring_[kCapacity];
    size_t nextSlot_ = 0;
    size_t count_    = 0;
};

struct DeferredRouteAssignEntry {
    uint64_t poleId           = 0;
    uint32_t routeEpoch       = 0;
    uint32_t queuedAtMs       = 0;
    uint32_t nextTryMs        = 0;
    uint8_t  attempts         = 0;
    uint8_t  ackTimeouts      = 0;
    uint32_t ackDeadlineMs    = 0;
    uint8_t  hopCount         = 1;
    bool     trackNotice      = true;
    uint8_t  expectedRegState = 0xFF;
    uint64_t expectedParentId = 0;
    uint32_t bootSessionNonce = 0;
};

enum class RouteAckConfirmResult : uint8_t {
    CONFIRMED = 0,
    NOT_FOUND,
    EPOCH_MISMATCH
};

/**
 * @brief Deduplicated, bounded retry queue for Gateway ROUTE_ASSIGN frames when
 *        LoRa radio TX pacer is busy or immediate TX fails, plus awaiting-ACK
 *        tracking until exact-epoch destination ROUTE_ASSIGN_ACK confirmation arrives.
 *        Enforces at most ONE active assignment transaction per Pole across queued
 *        and awaiting-ACK states.
 */
class PendingRouteAssignQueue {
public:
    static constexpr size_t   kMaxEntries                  = 16;
    static constexpr uint8_t  kMaxAttempts                 = 6;
    static constexpr uint32_t kRetryGapMs                  = 250;
    static constexpr uint32_t kDefaultAckWaitMs            = 4000;
    static constexpr uint8_t  kMaxAckTimeouts              = 2;
    static constexpr uint32_t kUnresolvedCooldownMs        = 45000;
    static constexpr uint8_t  kMaxUnresolvedRecoveryCycles = 2;

    static uint32_t calculateAckWaitMs(uint8_t hopCount,
                                       const lora::LoRaRadioConfig& cfg = lora::kActiveRadioConfig);
    static uint32_t calculateRetryBackoffMs(uint8_t ackTimeouts, uint8_t hopCount);

    bool enqueue(uint64_t poleId,
                 uint32_t nowMs,
                 uint32_t routeEpoch = 0,
                 uint8_t hopCount = 1,
                 bool trackNotice = true,
                 uint32_t initialDelayMs = 0,
                 uint8_t expectedRegState = 0xFF,
                 uint64_t expectedParentId = 0,
                 uint32_t bootSessionNonce = 0);
    bool popNextReady(uint32_t nowMs, DeferredRouteAssignEntry& outEntry);
    void reportOutcome(const DeferredRouteAssignEntry& entry, bool ok, uint32_t nowMs);
    void reportBuildFailure(const DeferredRouteAssignEntry& entry, uint32_t nowMs, bool retryLater = true);
    void trackAwaitingAck(uint64_t poleId,
                          uint32_t routeEpoch,
                          uint32_t nowMs,
                          uint8_t priorAckTimeouts = 0,
                          uint32_t ackTimeoutMs = kDefaultAckWaitMs,
                          uint8_t hopCount = 1,
                          bool trackNotice = true,
                          uint8_t expectedRegState = 0xFF,
                          uint64_t expectedParentId = 0,
                          uint32_t bootSessionNonce = 0);
    RouteAckConfirmResult confirmAckDetailed(uint64_t poleId,
                                             uint32_t ackEpoch,
                                             DeferredRouteAssignEntry* outConfirmed = nullptr);
    bool confirmAck(uint64_t poleId, uint32_t ackEpoch, DeferredRouteAssignEntry* outConfirmed = nullptr);
    void pollAckTimeouts(uint32_t nowMs,
                         std::vector<DeferredRouteAssignEntry>& outRequeued,
                         std::vector<DeferredRouteAssignEntry>& outTimedOut,
                         uint32_t retryBackoffMs = 0);
    bool hasQueued(uint64_t poleId) const;
    bool hasAwaitingAck(uint64_t poleId) const;
    bool hasActiveTransaction(uint64_t poleId) const;
    bool getActiveEpoch(uint64_t poleId, uint32_t& outEpoch) const;
    void remove(uint64_t poleId);
    void clear();
    size_t size() const { return entries_.size(); }
    size_t awaitingAckCount() const { return awaitingAck_.size(); }

    uint32_t totalEnqueued() const { return totalEnqueued_; }
    uint32_t totalRetries() const { return totalRetries_; }
    uint32_t totalDroppedCapacity() const { return totalDroppedCapacity_; }
    uint32_t totalDroppedMaxRetries() const { return totalDroppedMaxRetries_; }
    uint32_t totalBuildFailures() const { return totalBuildFailures_; }
    uint32_t totalAckConfirmed() const { return totalAckConfirmed_; }
    uint32_t totalAckEpochMismatch() const { return totalAckEpochMismatch_; }
    uint32_t totalAckTimeouts() const { return totalAckTimeouts_; }
    const char* lastFailureReason() const { return lastFailureReason_; }
    uint64_t lastFailurePoleId() const { return lastFailurePoleId_; }

private:
    std::vector<DeferredRouteAssignEntry> entries_;
    std::vector<DeferredRouteAssignEntry> awaitingAck_;
    uint32_t totalEnqueued_          = 0;
    uint32_t totalRetries_           = 0;
    uint32_t totalDroppedCapacity_   = 0;
    uint32_t totalDroppedMaxRetries_ = 0;
    uint32_t totalBuildFailures_     = 0;
    uint32_t totalAckConfirmed_      = 0;
    uint32_t totalAckEpochMismatch_  = 0;
    uint32_t totalAckTimeouts_       = 0;
    const char* lastFailureReason_   = "NONE";
    uint64_t lastFailurePoleId_      = 0;
};

enum class RouteAssignTrigger : uint8_t {
    NONE_UNCHANGED_CONFIRMED = 0,
    NONE_IN_FLIGHT_UNCHANGED,
    NONE_COOLDOWN_OR_EXHAUSTED,
    NEW_POLE_INITIAL,
    STATE_TRANSITION,
    ROUTE_CHANGED,
    UNRESOLVED_CONTROLLED_RETRY,
    ROUTE_LOST_OR_INVALID
};

const char* routeAssignTriggerToString(RouteAssignTrigger trigger);

struct DiscoveryRouteAssignInput {
    DiscoveryOutcome outcome                  = DiscoveryOutcome::IGNORED_INVALID;
    bool             existedBefore            = false;
    PoleRegState     prevState                = PoleRegState::PENDING;
    PoleRegState     currState                = PoleRegState::PENDING;
    uint64_t         prevParentId             = 0;
    uint64_t         currParentId             = 0;
    uint64_t         prevBackupParentId       = 0;
    uint64_t         currBackupParentId       = 0;
    uint8_t          prevHopCount             = 0;
    uint8_t          currHopCount             = 0;
    bool             hadRouteBefore           = false;
    std::vector<uint64_t> routeBefore;
    bool             hasRouteAfter            = false;
    std::vector<uint64_t> routeAfter;
    bool             routeInvalidOrLost       = false;
    bool             prevRedetectedAfterDelete = false;
    RouteAssignStatus currAssignStatus        = RouteAssignStatus::NONE;
    bool             pendingRouteAssignUnresolved = false;
    uint32_t         savedRouteEpoch          = 0;
    uint8_t          confirmedRegState        = 0xFF;
    uint64_t         confirmedParentId        = 0;
    uint8_t          confirmedHopCount        = 0;
    std::vector<uint64_t> confirmedRouteHops;
    bool             hasActiveTxnInQueue      = false;
    uint32_t         cooldownUntilMs          = 0;
    uint8_t          recoveryCycles           = 0;
    uint32_t         nowMs                    = 0;
};

struct DiscoveryRouteAssignDecision {
    bool               shouldInitiate   = false;
    bool               allocateNewEpoch = false;
    bool               trackNotice      = true;
    bool               enterRouteRecovery = false;
    uint32_t           reuseEpoch       = 0;
    RouteAssignTrigger trigger          = RouteAssignTrigger::NONE_UNCHANGED_CONFIRMED;
};

DiscoveryRouteAssignDecision evaluateDiscoveryRouteAssignDecision(const DiscoveryRouteAssignInput& in);

/**
 * @brief Deduplicates terminal ROUTE_ASSIGN_RESULT notifications per Pole so a
 *        single (poleId, routeEpoch, terminalStatus) transaction emits at most one
 *        failure notice, while still allowing genuinely new epochs or recovery ACKs.
 */
class RouteAssignNoticeTracker {
public:
    static constexpr size_t kMaxTrackedPoles = 64;

    bool shouldEmit(uint64_t poleId, uint32_t routeEpoch, RouteAssignStatus status);
    bool shouldEmitRouteState(uint64_t poleId,
                              uint32_t routeEpoch,
                              RouteAssignStatus status,
                              uint8_t appliedRegState,
                              uint64_t appliedParentId,
                              uint8_t hopCount);
    void resetPole(uint64_t poleId);
    void clear();
    uint32_t suppressedCount() const { return suppressedCount_; }

private:
    struct Entry {
        uint64_t          poleId                = 0;
        uint32_t          lastNotifiedEpoch     = 0;
        RouteAssignStatus lastNotifiedStatus    = RouteAssignStatus::NONE;
        bool              hasConfirmedActive    = false;
        uint8_t           lastConfirmedRegState = 0xFF;
        uint64_t          lastConfirmedParentId = 0;
        uint8_t           lastConfirmedHopCount = 0;
        bool              lastEmittedFailure    = false;
    };
    std::vector<Entry> entries_;
    uint32_t suppressedCount_ = 0;
};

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

enum class NoticePriority : uint8_t {
    PRIORITY_1_IMMEDIATE = 1,
    PRIORITY_2_IMPORTANT = 2,
    PRIORITY_3_BACKGROUND = 3
};

NoticePriority classifyMeshNoticePriority(MeshNoticeType type);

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
    uint32_t commandId        = 0;
    uint32_t seq              = 0;
    CommandStatus cmdStatus   = CommandStatus::QUEUED;
    uint8_t actualRelayState  = 2;
    uint8_t gpioReadback      = 0xFF;
    uint8_t requestedAction   = 0xFF; // 0=OFF, 1=ON, 0xFF=unspecified
    uint8_t execStatus        = 0xFF; // Raw security::AckExecStatus, 0xFF=N/A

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
    uint8_t  appliedRegState            = 0;
    bool     isReregistration           = false;
    uint32_t enqueuedAtMs               = 0;
    char detail[96]{};
};

std::string formatConciseRelayResultText(const std::string& poleDisplayName,
                                         const MeshAdminNotice& notice);

/**
 * @brief Priority-ordered, coalescing cross-core mailbox for MeshAdminNotice.
 *        - Priority 1 (terminal RELAY ACK/TIMEOUT results) always pops first.
 *        - Priority 2 (pending/deleted/offline/recovery alerts) pops before Priority 3.
 *        - Priority 3 (route assignment background notices).
 *        - Coalesces repeated ROUTE_ASSIGN_RESULT notices per Pole and deduplicates terminal commands.
 *        - Valid DESTINATION_CONFIRMED cancels queued timeout/failure notices.
 */
class PriorityMeshNoticeBuffer {
public:
    static constexpr size_t kCapacity = 32;

    bool push(const MeshAdminNotice& notice);
    bool popNext(MeshAdminNotice& outNotice);
    size_t cancelRouteTimeoutsForPole(uint64_t poleId, uint32_t confirmedEpoch = 0);
    void clear();

    size_t size() const { return items_.size(); }
    size_t priority1Count() const;
    size_t priority2Count() const;
    size_t priority3Count() const;
    uint32_t pushedCount() const { return pushedCount_; }
    uint32_t droppedCount() const { return droppedCount_; }
    uint32_t coalescedCount() const { return coalescedCount_; }
    uint32_t cancelledCount() const { return cancelledCount_; }

private:
    std::vector<MeshAdminNotice> items_;
    uint32_t pushedCount_    = 0;
    uint32_t droppedCount_   = 0;
    uint32_t coalescedCount_ = 0;
    uint32_t cancelledCount_ = 0;
};

struct OutboundActionNotice {
    char     chatId[32]{};
    char     text[768]{};
    bool     withMainMenu = false;
    uint32_t enqueuedAtMs = 0;
    uint8_t  attempts     = 0;
    uint32_t nextTryMs    = 0;
};

struct TelegramDispatchBudget {
    uint8_t  maxPriority1PerStep    = 6;
    uint8_t  maxTerminalCmdPerStep  = 8;
    uint8_t  maxPriority2PerStep    = 2;
    uint8_t  maxPriority3PerStep    = 1;
    uint32_t p1TimeBudgetMs         = 2000;
    uint32_t backgroundTimeBudgetMs = 1500;
    uint8_t  maxTerminalCmdRetries  = 5;
    uint8_t  maxNonCriticalRetries  = 5;
    uint8_t  maxActionNoticeRetries = 3;
};

/**
 * @brief Priority-based Telegram outbound scheduler shared by TelegramService
 *        and unit tests. Separates immediate user action replies (P1) and
 *        dedicated terminal Relay command results (CMD_ACK_RESULT / CMD_TIMEOUT_RESULT)
 *        from important alerts (P2) and background route status notices (P3),
 *        with bounded per-step dispatch, deduplication, coalescing, timeout cancellation,
 *        short bounded retry backoff for terminal command results, and telemetry.
 */
class TelegramDispatchController {
public:
    static constexpr size_t kMaxP1Capacity           = 24;
    static constexpr size_t kMaxTerminalCmdCapacity  = 32;
    static constexpr size_t kMaxP2P3Capacity         = 32;
    static constexpr size_t kMaxTerminalDedupHistory = 32;

    struct QueuedMeshItem {
        MeshAdminNotice notice{};
        NoticePriority  priority      = NoticePriority::PRIORITY_2_IMPORTANT;
        uint32_t        nextAttemptMs = 0;
        uint8_t         attempts      = 0;
    };

    void enqueueActionReply(const OutboundActionNotice& reply);
    bool enqueueMeshNoticeChecked(const MeshAdminNotice& notice, uint32_t nowMs);
    void enqueueMeshNotice(const MeshAdminNotice& notice, uint32_t nowMs);
    size_t cancelRouteTimeoutsForPole(uint64_t poleId, uint32_t confirmedEpoch = 0);

    bool popNextPriority1(uint32_t nowMs, OutboundActionNotice& outReply);
    void requeuePriority1Failure(const OutboundActionNotice& reply, uint32_t nowMs, uint8_t maxRetries = 3);

    bool popNextTerminalCommandResult(uint32_t nowMs, QueuedMeshItem& outItem);
    bool popNextDueMeshNotice(NoticePriority targetPriority,
                              uint32_t nowMs,
                              QueuedMeshItem& outItem);
    void reportMeshNoticeOutcome(const QueuedMeshItem& item,
                                 bool ok,
                                 uint32_t sentAtMs,
                                 uint8_t maxNonCriticalRetries = 5);
    void recordNoticeDelivered(uint32_t enqueuedAtMs, uint32_t deliveredAtMs);
    void recordNoticeCancelled() { ++cancelledCount_; }
    void clear();

    size_t p1Depth() const { return p1Queue_.size(); }
    size_t terminalCmdDepth() const { return terminalCmdQueue_.size(); }
    size_t p2Depth() const;
    size_t p3Depth() const;
    size_t totalDepth() const { return p1Queue_.size() + terminalCmdQueue_.size() + meshQueue_.size(); }
    uint32_t droppedCount() const { return droppedCount_; }
    uint32_t coalescedCount() const { return coalescedCount_; }
    uint32_t cancelledCount() const { return cancelledCount_; }
    uint32_t deliveryFailCount() const { return deliveryFailCount_; }
    uint32_t deliveredCount() const { return deliveredCount_; }
    uint32_t lastLatencyMs() const { return lastLatencyMs_; }
    uint32_t maxLatencyMs() const { return maxLatencyMs_; }

    static uint32_t terminalCmdRetryBackoffMs(uint8_t attempts);
    static uint32_t retryBackoffMs(uint8_t attempts);

private:
    struct DeliveredTerminalKey {
        uint64_t       poleId    = 0;
        uint32_t       commandId = 0;
        uint32_t       seq       = 0;
        MeshNoticeType type      = MeshNoticeType::NONE;
    };

    bool wasTerminalCmdAlreadyDelivered(const MeshAdminNotice& notice) const;
    void recordTerminalCmdDelivered(const MeshAdminNotice& notice);

    std::vector<OutboundActionNotice> p1Queue_;
    std::vector<QueuedMeshItem>       terminalCmdQueue_;
    std::vector<QueuedMeshItem>       meshQueue_;
    std::vector<DeliveredTerminalKey> recentTerminalDelivered_;
    uint32_t droppedCount_      = 0;
    uint32_t coalescedCount_    = 0;
    uint32_t cancelledCount_    = 0;
    uint32_t deliveryFailCount_ = 0;
    uint32_t deliveredCount_    = 0;
    uint32_t lastLatencyMs_     = 0;
    uint32_t maxLatencyMs_      = 0;
};

struct GatewayRxPipelineStats {
    uint32_t rawRxPacketCount          = 0;
    uint32_t rawRxByteCount            = 0;
    uint32_t packetDecodeOkCount       = 0;
    uint32_t packetDecodeFailCount     = 0;
    uint32_t invalidMagicCount         = 0;
    uint32_t wrongProtocolVersionCount = 0;
    uint32_t invalidPacketLenCount     = 0;
    uint32_t decodeCrc16FailCount      = 0;
    uint32_t protocolRejectionCount    = 0;
    uint32_t duplicatePacketCount      = 0;
    uint32_t discoveryRxCount              = 0;
    uint32_t discoveryAcceptedCount        = 0;
    uint32_t discoveryRejectedCount        = 0;
    uint32_t discoveryNewPendingCount      = 0;
    uint32_t discoveryUpdatedPendingCount  = 0;
    uint32_t discoveryUpdatedActiveCount   = 0;
    uint32_t discoveryRedetectedDeletedCount = 0;
    uint32_t registryUpdateOkCount         = 0;
    uint32_t registryUpdateFailCount   = 0;
    bool     hasLastDiscovery          = false;
    uint64_t lastDiscoveryPoleId       = 0;
    int16_t  lastDiscoveryRssi         = -127;
    float    lastDiscoverySnrDb        = 0.0f;
    uint32_t lastDiscoveryMs           = 0;
    bool     hasLastRxMsg              = false;
    uint8_t  lastRxMsgType             = 0;
    int16_t  lastRxRssi                = -127;
    float    lastRxSnrDb               = 0.0f;
    char     lastRejectionReason[40]   = "NONE";
    uint32_t lastRejectionMs           = 0;

    void recordRejection(const char* reason, uint32_t nowMs);
};

enum class GatewayRawDecodeOutcome : uint8_t {
    DECODE_OK = 0,
    DECODE_FAILED,
    PROTOCOL_REJECTED,
    DUPLICATE_DROPPED
};

GatewayRawDecodeOutcome decodeAndValidateGatewayFrame(const uint8_t* frame,
                                                      size_t len,
                                                      int16_t rxRssi,
                                                      float rxSnrDb,
                                                      uint32_t nowMs,
                                                      mesh::PacketDeduplicator& dedup,
                                                      GatewayRxPipelineStats& stats,
                                                      mesh::MeshPacket& outPkt);

bool processGatewayDiscoveryReport(const mesh::MeshPacket& pkt,
                                   int16_t rxRssi,
                                   float rxSnrDb,
                                   uint32_t nowMs,
                                   PoleRegistry& registry,
                                   GatewayRxPipelineStats& stats,
                                   mesh::DiscoveryReportPayload& outReport,
                                   DiscoveryOutcome& outOutcome,
                                   bool persistOk = true);

} // namespace mscb
