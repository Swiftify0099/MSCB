#pragma once

/**
 * @file command_manager.h
 * @brief Gateway ON/OFF command lifecycle, monotonic SEQ assignment,
 *        mandatory latest-command supersession, and end-to-end ACK tracking.
 *
 * Enforces:
 *  - Only the latest command for a target Pole (or ALL/Branch batch) gets a new
 *    SEQ and is transmitted.
 *  - Any older pending (`QUEUED` or `SENT_AWAITING_ACK`) command for the same
 *    target Pole is immediately marked `SUPERSEDED` and will never be transmitted
 *    or accepted as a confirmation.
 *  - Only a verified destination `RELAY_ACK` matching `(poleId, commandId, seq)`
 *    transitions status to `CONFIRMED_ON` / `CONFIRMED_OFF` / `FAILED`.
 */

#include <stdint.h>
#include <string>
#include <vector>

#include "lora_radio_config.h"
#include "ota_protocol.h"
#include "secure_mesh.h"

namespace mscb {

enum class CommandScope : uint8_t {
    INDIVIDUAL = 0,
    BRANCH     = 1,
    ALL        = 2
};

enum class CommandStatus : uint8_t {
    QUEUED = 0,
    SENT_AWAITING_ACK,
    CONFIRMED_ON,
    CONFIRMED_OFF,
    SUPERSEDED,
    TIMEOUT,
    FAILED,
    RETRY_PENDING
};

enum class AckMatchOutcome : uint8_t {
    MATCHED = 0,
    UNKNOWN_COMMAND_ID,
    POLE_ID_MISMATCH,
    SEQ_MISMATCH,
    REJECTED_SUPERSEDED,
    REJECTED_ALREADY_COMPLETED
};

struct PoleCommandRecord {
    uint32_t commandId  = 0;
    uint32_t batchId    = 0;
    uint64_t targetPoleId = 0;
    std::string targetName;
    uint8_t  action     = 0; // 1=ON, 0=OFF
    CommandScope scope  = CommandScope::INDIVIDUAL;
    uint32_t seq        = 0;
    CommandStatus status = CommandStatus::QUEUED;
    security::RelayOutputState confirmedRelay = security::RelayOutputState::UNKNOWN;
    uint8_t  gpioReadback = 0xFF;
    uint8_t  attemptCount = 0;
    uint8_t  maxAttempts  = 3;
    uint8_t  hopCount     = 1;
    uint32_t createdMs  = 0;
    uint32_t sentMs     = 0;
    uint32_t nextRetryAtMs = 0;
    uint32_t attemptTimeoutMs = 8000;
    uint32_t completedMs = 0;
    std::string detail;
};

struct CommandTargetSpec {
    uint64_t poleId = 0;
    std::string name;
};

struct EnqueueBatchResult {
    uint32_t batchId = 0;
    size_t   queuedCount = 0;
    size_t   supersededCount = 0;
    size_t   rejectedQueueFullCount = 0;
    std::vector<uint32_t> commandIds;
    std::vector<uint64_t> rejectedPoleIds;
};

class ICommandIdStore {
public:
    virtual ~ICommandIdStore() = default;
    virtual uint32_t loadCommandIdWatermark() = 0;
    virtual bool saveCommandIdWatermark(uint32_t watermark) = 0;
};

#if defined(MSCB_NATIVE_TEST)
class MemoryCommandIdStore final : public ICommandIdStore {
public:
    uint32_t storedWatermark = 0;
    bool     failSave        = false;
    uint32_t loadCount       = 0;
    uint32_t saveCount       = 0;

    uint32_t loadCommandIdWatermark() override {
        ++loadCount;
        return storedWatermark;
    }
    bool saveCommandIdWatermark(uint32_t watermark) override {
        if (failSave) {
            return false;
        }
        storedWatermark = watermark;
        ++saveCount;
        return true;
    }
};
#else
class Esp32CommandIdStore final : public ICommandIdStore {
public:
    explicit Esp32CommandIdStore(const char* nvsNamespace, const char* key = "cmd_id_wm");

    uint32_t loadCommandIdWatermark() override;
    bool saveCommandIdWatermark(uint32_t watermark) override;

private:
    const char* nvsNamespace_;
    const char* key_;
};
#endif

class CommandManager {
public:
    static constexpr size_t   kMaxActiveCommands   = 64;
    static constexpr size_t   kMaxHistoryEntries   = 64;
    static constexpr uint32_t kDefaultAckTimeoutMs = 8000;
    static constexpr uint8_t  kDefaultMaxAttempts  = 3;
    static constexpr uint32_t kCommandIdBlockSize  = 64;

    void setCommandIdStore(ICommandIdStore* store);
    uint32_t nextCommandId() const { return nextCommandId_; }
    uint32_t reservedCommandIdWatermark() const { return reservedCommandIdWatermark_; }
    uint32_t commandIdSaveFailCount() const { return commandIdSaveFailCount_; }
    size_t activeCount() const { return activeRecords_.size(); }
    size_t historyCount() const { return historyRecords_.size(); }

    static uint32_t calculateAttemptTimeoutMs(uint8_t hopCount,
                                              const lora::LoRaRadioConfig& cfg = lora::kActiveRadioConfig);
    static uint32_t calculateRetryBackoffMs(uint8_t completedAttempts,
                                            uint8_t hopCount,
                                            const lora::LoRaRadioConfig& cfg = lora::kActiveRadioConfig);

    void seedMinSeqForPole(uint64_t poleId, uint32_t minSeq);
    uint32_t currentSeqForPole(uint64_t poleId) const;

    // Enqueues command(s) with mandatory latest-command supersession & new SEQ
    EnqueueBatchResult enqueueTargets(const std::vector<CommandTargetSpec>& targets,
                                      uint8_t action,
                                      CommandScope scope,
                                      uint32_t nowMs,
                                      uint8_t maxAttempts = kDefaultMaxAttempts);

    // Fetches next QUEUED or due RETRY_PENDING command for LoRa TX; superseded commands are skipped
    bool popNextReadyToSend(PoleCommandRecord& outRecord, uint32_t nowMs = 0);
    bool markSent(uint32_t commandId,
                  uint32_t nowMs,
                  uint8_t hopCount = 1,
                  uint32_t attemptTimeoutMs = kDefaultAckTimeoutMs);
    bool markSendFailed(uint32_t commandId, const std::string& reason, uint32_t nowMs);
    bool markRetryOrFail(uint32_t commandId,
                         const std::string& reason,
                         uint32_t nowMs,
                         uint8_t hopCount = 1);

    // Processes an authenticated destination RELAY_ACK; returns true if matched active command
    bool onAckReceived(const security::RelayAckPlain& ack,
                       uint32_t nowMs,
                       PoleCommandRecord& outUpdated);
    bool onAckReceived(const security::RelayAckPlain& ack,
                       uint32_t nowMs,
                       PoleCommandRecord& outUpdated,
                       AckMatchOutcome& outOutcome);

    // Evaluates bounded retry scheduling and final timeout exhaustion using airtime-aware per-attempt timeouts
    void evaluateRetriesAndTimeouts(uint32_t nowMs,
                                    std::vector<PoleCommandRecord>& outRetryScheduled,
                                    std::vector<PoleCommandRecord>& outTimedOut);

    // Checks pending SENT_AWAITING_ACK entries against fixed ackTimeoutMs (single-attempt timeout helper)
    std::vector<PoleCommandRecord> checkTimeouts(uint32_t nowMs,
                                                 uint32_t ackTimeoutMs = kDefaultAckTimeoutMs);

    const PoleCommandRecord* findByCommandId(uint32_t commandId) const;
    std::vector<PoleCommandRecord> snapshotRecent(size_t maxItems = 32) const;
    std::vector<PoleCommandRecord> snapshotBatch(uint32_t batchId) const;
    std::vector<PoleCommandRecord> snapshotLatestPerPole() const;

    static const char* statusToString(CommandStatus st);

private:
    struct SeqEntry {
        uint64_t poleId = 0;
        uint32_t lastSeq = 0;
    };

    uint32_t nextCommandId_              = 1;
    uint32_t nextBatchId_                = 1;
    uint32_t reservedCommandIdWatermark_ = 0;
    uint32_t commandIdSaveFailCount_     = 0;
    ICommandIdStore* cmdIdStore_         = nullptr;
    std::vector<SeqEntry> seqTable_;
    std::vector<PoleCommandRecord> activeRecords_;
    std::vector<PoleCommandRecord> historyRecords_;

    void ensureCommandIdBlockReserved();
    uint32_t allocateNextSeq(uint64_t poleId);
    size_t supersedePendingForTarget(uint64_t targetPoleId, uint32_t nowMs);
    void moveActiveToHistory(size_t activeIdx);
    void trimHistoryIfNeeded();
};

} // namespace mscb
