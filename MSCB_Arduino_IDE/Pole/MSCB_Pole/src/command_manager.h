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
    FAILED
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
    uint32_t createdMs  = 0;
    uint32_t sentMs     = 0;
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
    std::vector<uint32_t> commandIds;
};

class CommandManager {
public:
    static constexpr size_t   kMaxHistoryEntries = 64;
    static constexpr uint32_t kDefaultAckTimeoutMs = 8000;

    void seedMinSeqForPole(uint64_t poleId, uint32_t minSeq);
    uint32_t currentSeqForPole(uint64_t poleId) const;

    // Enqueues command(s) with mandatory latest-command supersession & new SEQ
    EnqueueBatchResult enqueueTargets(const std::vector<CommandTargetSpec>& targets,
                                      uint8_t action,
                                      CommandScope scope,
                                      uint32_t nowMs);

    // Fetches next QUEUED command for LoRa TX; superseded commands are skipped/never sent
    bool popNextReadyToSend(PoleCommandRecord& outRecord);
    bool markSent(uint32_t commandId, uint32_t nowMs);
    bool markSendFailed(uint32_t commandId, const std::string& reason, uint32_t nowMs);

    // Processes an authenticated destination RELAY_ACK; returns true if matched active command
    bool onAckReceived(const security::RelayAckPlain& ack,
                       uint32_t nowMs,
                       PoleCommandRecord& outUpdated);
    bool onAckReceived(const security::RelayAckPlain& ack,
                       uint32_t nowMs,
                       PoleCommandRecord& outUpdated,
                       AckMatchOutcome& outOutcome);

    // Checks pending SENT_AWAITING_ACK entries against ackTimeoutMs
    std::vector<PoleCommandRecord> checkTimeouts(uint32_t nowMs,
                                                 uint32_t ackTimeoutMs = kDefaultAckTimeoutMs);

    const PoleCommandRecord* findByCommandId(uint32_t commandId) const;
    std::vector<PoleCommandRecord> snapshotRecent(size_t maxItems = 32) const;
    std::vector<PoleCommandRecord> snapshotBatch(uint32_t batchId) const;

    static const char* statusToString(CommandStatus st);

private:
    struct SeqEntry {
        uint64_t poleId = 0;
        uint32_t lastSeq = 0;
    };

    uint32_t nextCommandId_ = 1;
    uint32_t nextBatchId_   = 1;
    std::vector<SeqEntry> seqTable_;
    std::vector<PoleCommandRecord> records_;

    uint32_t allocateNextSeq(uint64_t poleId);
    size_t supersedePendingForTarget(uint64_t targetPoleId, uint32_t nowMs);
    void trimHistoryIfNeeded();
};

} // namespace mscb
