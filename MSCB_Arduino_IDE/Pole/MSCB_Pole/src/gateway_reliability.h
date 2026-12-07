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

namespace mscb {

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
    uint64_t poleId        = 0;
    uint32_t routeEpoch    = 0;
    uint32_t queuedAtMs    = 0;
    uint32_t nextTryMs     = 0;
    uint8_t  attempts      = 0;
    uint8_t  ackTimeouts   = 0;
    uint32_t ackDeadlineMs = 0;
};

/**
 * @brief Deduplicated, bounded retry queue for Gateway ROUTE_ASSIGN frames when
 *        LoRa radio TX pacer is busy or immediate TX fails, plus awaiting-ACK
 *        tracking until destination ROUTE_ASSIGN_ACK confirmation arrives.
 */
class PendingRouteAssignQueue {
public:
    static constexpr size_t   kMaxEntries      = 16;
    static constexpr uint8_t  kMaxAttempts     = 6;
    static constexpr uint32_t kRetryGapMs      = 250;
    static constexpr uint32_t kDefaultAckWaitMs = 4000;
    static constexpr uint8_t  kMaxAckTimeouts  = 2;

    bool enqueue(uint64_t poleId, uint32_t nowMs, uint32_t routeEpoch = 0);
    bool popNextReady(uint32_t nowMs, DeferredRouteAssignEntry& outEntry);
    void reportOutcome(const DeferredRouteAssignEntry& entry, bool ok, uint32_t nowMs);
    void reportBuildFailure(const DeferredRouteAssignEntry& entry, uint32_t nowMs, bool retryLater = true);
    void trackAwaitingAck(uint64_t poleId,
                          uint32_t routeEpoch,
                          uint32_t nowMs,
                          uint8_t priorAckTimeouts = 0,
                          uint32_t ackTimeoutMs = kDefaultAckWaitMs);
    bool confirmAck(uint64_t poleId, uint32_t ackEpoch, DeferredRouteAssignEntry* outConfirmed = nullptr);
    void pollAckTimeouts(uint32_t nowMs,
                         std::vector<DeferredRouteAssignEntry>& outRequeued,
                         std::vector<DeferredRouteAssignEntry>& outTimedOut);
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
    uint32_t totalAckTimeouts_       = 0;
    const char* lastFailureReason_   = "NONE";
    uint64_t lastFailurePoleId_      = 0;
};

} // namespace mscb
