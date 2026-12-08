#include "command_manager.h"

#include <algorithm>
#include <cstdio>

#if !defined(MSCB_NATIVE_TEST)
#include <Preferences.h>
#endif

namespace mscb {

#if __cplusplus < 201703L
constexpr size_t   CommandManager::kMaxHistoryEntries;
constexpr uint32_t CommandManager::kDefaultAckTimeoutMs;
constexpr uint8_t  CommandManager::kDefaultMaxAttempts;
constexpr uint32_t CommandManager::kCommandIdBlockSize;
#endif

#if !defined(MSCB_NATIVE_TEST)
Esp32CommandIdStore::Esp32CommandIdStore(const char* nvsNamespace, const char* key)
    : nvsNamespace_(nvsNamespace), key_(key) {}

uint32_t Esp32CommandIdStore::loadCommandIdWatermark() {
    if (!nvsNamespace_ || !key_) {
        return 0;
    }
    Preferences prefs;
    if (!prefs.begin(nvsNamespace_, true)) {
        return 0;
    }
    const uint32_t wm = prefs.getUInt(key_, 0);
    prefs.end();
    return wm;
}

bool Esp32CommandIdStore::saveCommandIdWatermark(uint32_t watermark) {
    if (!nvsNamespace_ || !key_) {
        return false;
    }
    Preferences prefs;
    if (!prefs.begin(nvsNamespace_, false)) {
        return false;
    }
    const size_t written = prefs.putUInt(key_, watermark);
    const uint32_t readback = prefs.getUInt(key_, 0);
    prefs.end();
    return (written == sizeof(uint32_t)) && (readback == watermark);
}
#endif

uint32_t CommandManager::calculateAttemptTimeoutMs(uint8_t hopCount,
                                                   const lora::LoRaRadioConfig& cfg) {
    const uint8_t hops = (hopCount == 0)
        ? 1
        : (hopCount > mesh::kMaxMeshHops ? mesh::kMaxMeshHops : hopCount);
    const size_t cmdWireBytes = mesh::kPacketHeaderBytes + 3 + static_cast<size_t>(hops) * 8 + 46 + mesh::kPacketCrcBytes;
    const size_t ackWireBytes = mesh::kPacketHeaderBytes + 52 + mesh::kPacketCrcBytes;
    const uint32_t cmdAirMs = ota::calculateLoRaAirtimeMs(cmdWireBytes, cfg);
    const uint32_t ackAirMs = ota::calculateLoRaAirtimeMs(ackWireBytes, cfg);
    uint32_t timeoutMs = static_cast<uint32_t>(hops) * (cmdAirMs + ackAirMs + 250UL) + 1800UL;
    if (timeoutMs < 2400UL) timeoutMs = 2400UL;
    if (timeoutMs > 8000UL) timeoutMs = 8000UL;
    return timeoutMs;
}

uint32_t CommandManager::calculateRetryBackoffMs(uint8_t completedAttempts,
                                                 uint8_t hopCount,
                                                 const lora::LoRaRadioConfig& cfg) {
    const uint8_t hops = (hopCount == 0)
        ? 1
        : (hopCount > mesh::kMaxMeshHops ? mesh::kMaxMeshHops : hopCount);
    const uint8_t idx = (completedAttempts == 0) ? 1 : completedAttempts;
    const size_t ackWireBytes = mesh::kPacketHeaderBytes + 52 + mesh::kPacketCrcBytes;
    const uint32_t ackAirMs = ota::calculateLoRaAirtimeMs(ackWireBytes, cfg);
    uint32_t backoffMs = static_cast<uint32_t>(idx) * (ackAirMs + 150UL) + static_cast<uint32_t>(hops) * 100UL;
    if (backoffMs < 350UL) backoffMs = 350UL;
    if (backoffMs > 2000UL) backoffMs = 2000UL;
    return backoffMs;
}

void CommandManager::setCommandIdStore(ICommandIdStore* store) {
    cmdIdStore_ = store;
    if (!cmdIdStore_) {
        reservedCommandIdWatermark_ = 0;
        return;
    }
    const uint32_t stored = cmdIdStore_->loadCommandIdWatermark();
    if (stored > nextCommandId_) {
        nextCommandId_ = stored;
    }
    if (stored > nextBatchId_) {
        nextBatchId_ = stored;
    }
    reservedCommandIdWatermark_ = stored;
}

void CommandManager::ensureCommandIdBlockReserved() {
    if (!cmdIdStore_) {
        return;
    }
    if (nextCommandId_ == 0) {
        nextCommandId_ = 1;
    }
    if (nextCommandId_ >= reservedCommandIdWatermark_) {
        // Reserve a block of kCommandIdBlockSize IDs (next + 64) to prevent NVS wear
        // on every command while guaranteeing no commandId reuse across reboots.
        const uint32_t nextWatermark = nextCommandId_ + kCommandIdBlockSize;
        if (cmdIdStore_->saveCommandIdWatermark(nextWatermark)) {
            reservedCommandIdWatermark_ = nextWatermark;
        } else {
            ++commandIdSaveFailCount_;
        }
    }
}

void CommandManager::seedMinSeqForPole(uint64_t poleId, uint32_t minSeq) {
    for (auto& s : seqTable_) {
        if (s.poleId == poleId) {
            if (minSeq > s.lastSeq) {
                s.lastSeq = minSeq;
            }
            return;
        }
    }
    seqTable_.push_back(SeqEntry{poleId, minSeq});
}

uint32_t CommandManager::currentSeqForPole(uint64_t poleId) const {
    for (const auto& s : seqTable_) {
        if (s.poleId == poleId) {
            return s.lastSeq;
        }
    }
    return 0;
}

uint32_t CommandManager::allocateNextSeq(uint64_t poleId) {
    for (auto& s : seqTable_) {
        if (s.poleId == poleId) {
            return ++s.lastSeq;
        }
    }
    seqTable_.push_back(SeqEntry{poleId, 1});
    return 1;
}

size_t CommandManager::supersedePendingForTarget(uint64_t targetPoleId, uint32_t nowMs) {
    size_t count = 0;
    for (size_t i = 0; i < activeRecords_.size();) {
        auto& r = activeRecords_[i];
        if (r.targetPoleId == targetPoleId) {
            r.status      = CommandStatus::SUPERSEDED;
            r.completedMs = nowMs;
            r.detail      = "Superseded by newer command before completion";
            moveActiveToHistory(i);
            ++count;
        } else {
            ++i;
        }
    }
    return count;
}

void CommandManager::moveActiveToHistory(size_t activeIdx) {
    if (activeIdx >= activeRecords_.size()) {
        return;
    }
    historyRecords_.push_back(std::move(activeRecords_[activeIdx]));
    activeRecords_.erase(activeRecords_.begin() + static_cast<ptrdiff_t>(activeIdx));
    trimHistoryIfNeeded();
}

void CommandManager::trimHistoryIfNeeded() {
    // Only completed history is bounded here; active commands are stored
    // separately in activeRecords_ and are NEVER evicted by history trimming.
    while (historyRecords_.size() > kMaxHistoryEntries) {
        historyRecords_.erase(historyRecords_.begin());
    }
}

EnqueueBatchResult CommandManager::enqueueTargets(const std::vector<CommandTargetSpec>& targets,
                                                  uint8_t action,
                                                  CommandScope scope,
                                                  uint32_t nowMs,
                                                  uint8_t maxAttempts) {
    EnqueueBatchResult res;
    res.batchId = nextBatchId_++;
    const uint8_t boundedAttempts = (maxAttempts == 0) ? 1 : maxAttempts;

    for (const auto& t : targets) {
        if (t.poleId <= mesh::kGatewayNodeId) {
            continue;
        }
        // 1 & 2. Cancel/supersede any older active command for this target Pole
        res.supersededCount += supersedePendingForTarget(t.poleId, nowMs);

        // Enforce explicit active capacity without evicting any existing active command
        if (activeRecords_.size() >= kMaxActiveCommands) {
            ++res.rejectedQueueFullCount;
            res.rejectedPoleIds.push_back(t.poleId);
            continue;
        }

        // 3 & 4. Assign new strictly increasing SEQ ONLY to the accepted latest command
        ensureCommandIdBlockReserved();
        const uint32_t cmdId = nextCommandId_++;
        const uint32_t seq   = allocateNextSeq(t.poleId);

        PoleCommandRecord rec;
        rec.commandId        = cmdId;
        rec.batchId          = res.batchId;
        rec.targetPoleId     = t.poleId;
        rec.targetName       = t.name;
        rec.action           = action ? 1 : 0;
        rec.scope            = scope;
        rec.seq              = seq;
        rec.status           = CommandStatus::QUEUED;
        rec.maxAttempts      = boundedAttempts;
        rec.attemptCount     = 0;
        rec.hopCount         = 1;
        rec.createdMs        = nowMs;
        rec.attemptTimeoutMs = kDefaultAckTimeoutMs;
        rec.detail           = "Queued for encrypted LoRa transmission";

        activeRecords_.push_back(std::move(rec));
        res.commandIds.push_back(cmdId);
        ++res.queuedCount;
    }

    return res;
}

bool CommandManager::popNextReadyToSend(PoleCommandRecord& outRecord, uint32_t nowMs) {
    for (const auto& r : activeRecords_) {
        if (r.status == CommandStatus::QUEUED) {
            outRecord = r;
            return true;
        }
        if (r.status == CommandStatus::RETRY_PENDING &&
            static_cast<int32_t>(nowMs - r.nextRetryAtMs) >= 0) {
            outRecord = r;
            return true;
        }
    }
    return false;
}

bool CommandManager::markSent(uint32_t commandId,
                              uint32_t nowMs,
                              uint8_t hopCount,
                              uint32_t attemptTimeoutMs) {
    for (auto& r : activeRecords_) {
        if (r.commandId == commandId) {
            if (r.status != CommandStatus::QUEUED && r.status != CommandStatus::RETRY_PENDING) {
                return false;
            }
            ++r.attemptCount;
            r.hopCount         = (hopCount == 0) ? 1 : hopCount;
            r.attemptTimeoutMs = (attemptTimeoutMs == 0) ? kDefaultAckTimeoutMs : attemptTimeoutMs;
            r.status           = CommandStatus::SENT_AWAITING_ACK;
            r.sentMs           = nowMs;
            if (r.attemptCount <= 1) {
                r.detail = "Dispatched locally via LoRa; awaiting destination Pole ACK";
            } else {
                r.detail = "Retry #" + std::to_string(r.attemptCount - 1) +
                           " dispatched locally; awaiting destination Pole ACK";
            }
            return true;
        }
    }
    return false;
}

bool CommandManager::markSendFailed(uint32_t commandId, const std::string& reason, uint32_t nowMs) {
    for (size_t i = 0; i < activeRecords_.size(); ++i) {
        auto& r = activeRecords_[i];
        if (r.commandId == commandId) {
            r.status         = CommandStatus::FAILED;
            r.completedMs    = nowMs;
            r.confirmedRelay = security::RelayOutputState::UNKNOWN;
            r.gpioReadback   = 0xFF;
            r.detail         = reason;
            moveActiveToHistory(i);
            return true;
        }
    }
    return false;
}

bool CommandManager::markRetryOrFail(uint32_t commandId,
                                     const std::string& reason,
                                     uint32_t nowMs,
                                     uint8_t hopCount) {
    for (size_t i = 0; i < activeRecords_.size(); ++i) {
        auto& r = activeRecords_[i];
        if (r.commandId == commandId) {
            if (r.status != CommandStatus::QUEUED && r.status != CommandStatus::RETRY_PENDING) {
                return false;
            }
            ++r.attemptCount;
            r.hopCount = (hopCount == 0) ? 1 : hopCount;
            if (r.attemptCount < r.maxAttempts) {
                r.status        = CommandStatus::RETRY_PENDING;
                r.nextRetryAtMs = nowMs + calculateRetryBackoffMs(r.attemptCount, r.hopCount);
                r.detail        = "TX retry scheduled after: " + reason;
                return true;
            }
            r.status         = CommandStatus::FAILED;
            r.completedMs    = nowMs;
            r.confirmedRelay = security::RelayOutputState::UNKNOWN;
            r.gpioReadback   = 0xFF;
            r.detail         = reason;
            moveActiveToHistory(i);
            return true;
        }
    }
    return false;
}

bool CommandManager::onAckReceived(const security::RelayAckPlain& ack,
                                   uint32_t nowMs,
                                   PoleCommandRecord& outUpdated) {
    AckMatchOutcome ignored = AckMatchOutcome::UNKNOWN_COMMAND_ID;
    return onAckReceived(ack, nowMs, outUpdated, ignored);
}

bool CommandManager::onAckReceived(const security::RelayAckPlain& ack,
                                   uint32_t nowMs,
                                   PoleCommandRecord& outUpdated,
                                   AckMatchOutcome& outOutcome) {
    outOutcome = AckMatchOutcome::UNKNOWN_COMMAND_ID;

    auto applyAckOutcome = [&](PoleCommandRecord& r) {
        r.completedMs  = nowMs;
        r.gpioReadback = ack.gpioReadback;

        const auto execSt = static_cast<security::AckExecStatus>(ack.execStatus);
        if (execSt == security::AckExecStatus::OK) {
            const uint8_t expectedRelayState = (r.action != 0)
                ? static_cast<uint8_t>(security::RelayOutputState::ON)
                : static_cast<uint8_t>(security::RelayOutputState::OFF);
            // Owner-locked GPIO26 ACTIVE_HIGH verification: ON requires HIGH (1), OFF requires LOW (0).
            const uint8_t expectedGpioLevel = (r.action != 0) ? 1U : 0U;
            if (ack.actualRelayState != expectedRelayState) {
                r.status         = CommandStatus::FAILED;
                r.confirmedRelay = security::RelayOutputState::UNKNOWN;
                r.detail         = (r.action != 0)
                                       ? "Relay ON failed — destination reported non-ON state."
                                       : "Relay OFF failed — destination reported non-OFF state.";
            } else if (ack.gpioReadback != expectedGpioLevel) {
                r.status         = CommandStatus::FAILED;
                r.confirmedRelay = security::RelayOutputState::UNKNOWN;
                char msg[96];
                std::snprintf(msg,
                              sizeof(msg),
                              "GPIO26 output could not be verified (GPIO26 readback %s; expected %s).",
                              (ack.gpioReadback == 1U) ? "HIGH" : (ack.gpioReadback == 0U ? "LOW" : "UNKNOWN"),
                              (expectedGpioLevel == 1U) ? "HIGH" : "LOW");
                r.detail = msg;
            } else if (r.action != 0) {
                r.status         = CommandStatus::CONFIRMED_ON;
                r.confirmedRelay = security::RelayOutputState::ON;
                r.detail         = "Relay ON confirmed by destination Pole — GPIO26 readback verified.";
            } else {
                r.status         = CommandStatus::CONFIRMED_OFF;
                r.confirmedRelay = security::RelayOutputState::OFF;
                r.detail         = "Relay OFF confirmed by destination Pole — GPIO26 readback verified.";
            }
        } else if (execSt == security::AckExecStatus::REJECTED_STALE_SEQ) {
            r.status         = CommandStatus::FAILED;
            r.confirmedRelay = static_cast<security::RelayOutputState>(ack.actualRelayState);
            if (ack.lastExecSeq > 0) {
                seedMinSeqForPole(ack.poleId, ack.lastExecSeq);
                char buf[96];
                std::snprintf(buf,
                              sizeof(buf),
                              "Rejected by Pole (stale/superseded SEQ; poleLastSeq=%lu)",
                              static_cast<unsigned long>(ack.lastExecSeq));
                r.detail = buf;
            } else {
                r.detail = "Rejected by Pole (stale/superseded SEQ)";
            }
        } else if (execSt == security::AckExecStatus::RELAY_UNCONFIGURED) {
            r.status         = CommandStatus::FAILED;
            r.confirmedRelay = security::RelayOutputState::UNKNOWN;
            r.detail         = "Destination Pole received command; relay polarity unconfirmed; GPIO26 not activated.";
        } else if (execSt == security::AckExecStatus::INVALID_GPIO) {
            r.status         = CommandStatus::FAILED;
            r.confirmedRelay = security::RelayOutputState::UNKNOWN;
            r.detail         = "Configured Relay GPIO is invalid for Pole MCU";
        } else if (execSt == security::AckExecStatus::GPIO_READBACK_MISMATCH) {
            r.status         = CommandStatus::FAILED;
            r.confirmedRelay = security::RelayOutputState::UNKNOWN;
            r.detail         = "Destination Pole received command; GPIO26 output could not be verified.";
        } else {
            r.status         = CommandStatus::FAILED;
            r.confirmedRelay = security::RelayOutputState::UNKNOWN;
            r.detail         = "Target Pole rejected command";
        }
    };

    for (size_t i = 0; i < activeRecords_.size(); ++i) {
        auto& r = activeRecords_[i];
        if (r.commandId != ack.commandId) {
            continue;
        }
        if (r.targetPoleId != ack.poleId) {
            outOutcome = AckMatchOutcome::POLE_ID_MISMATCH;
            return false;
        }
        if (r.seq != ack.seq) {
            outOutcome = AckMatchOutcome::SEQ_MISMATCH;
            return false;
        }
        const auto rawExecSt = static_cast<security::AckExecStatus>(ack.execStatus);
        if (rawExecSt == security::AckExecStatus::REJECTED_STALE_SEQ && ack.lastExecSeq > 0) {
            seedMinSeqForPole(ack.poleId, ack.lastExecSeq);
        }
        if (r.status != CommandStatus::SENT_AWAITING_ACK &&
            r.status != CommandStatus::RETRY_PENDING) {
            outOutcome = AckMatchOutcome::REJECTED_ALREADY_COMPLETED;
            return false;
        }
        applyAckOutcome(r);
        outUpdated = r;
        outOutcome = AckMatchOutcome::MATCHED;
        moveActiveToHistory(i);
        return true;
    }

    for (auto& r : historyRecords_) {
        if (r.commandId != ack.commandId) {
            continue;
        }
        if (r.targetPoleId != ack.poleId) {
            outOutcome = AckMatchOutcome::POLE_ID_MISMATCH;
            return false;
        }
        if (r.seq != ack.seq) {
            outOutcome = AckMatchOutcome::SEQ_MISMATCH;
            return false;
        }
        const auto rawExecSt = static_cast<security::AckExecStatus>(ack.execStatus);
        if (rawExecSt == security::AckExecStatus::REJECTED_STALE_SEQ && ack.lastExecSeq > 0) {
            seedMinSeqForPole(ack.poleId, ack.lastExecSeq);
        }
        if (r.status == CommandStatus::SUPERSEDED) {
            outOutcome = AckMatchOutcome::REJECTED_SUPERSEDED;
            return false;
        }
        if (r.status == CommandStatus::TIMEOUT && r.seq < currentSeqForPole(r.targetPoleId)) {
            r.status   = CommandStatus::SUPERSEDED;
            r.detail   = "Timed-out command superseded by newer command before late ACK";
            outOutcome = AckMatchOutcome::REJECTED_SUPERSEDED;
            return false;
        }
        if (r.status != CommandStatus::TIMEOUT) {
            outOutcome = AckMatchOutcome::REJECTED_ALREADY_COMPLETED;
            return false;
        }
        applyAckOutcome(r);
        outUpdated = r;
        outOutcome = AckMatchOutcome::MATCHED;
        return true;
    }

    return false;
}

void CommandManager::evaluateRetriesAndTimeouts(uint32_t nowMs,
                                                std::vector<PoleCommandRecord>& outRetryScheduled,
                                                std::vector<PoleCommandRecord>& outTimedOut) {
    outRetryScheduled.clear();
    outTimedOut.clear();
    for (size_t i = 0; i < activeRecords_.size();) {
        auto& r = activeRecords_[i];
        if (r.status == CommandStatus::SENT_AWAITING_ACK &&
            (nowMs - r.sentMs) >= r.attemptTimeoutMs) {
            if (r.attemptCount < r.maxAttempts) {
                r.status        = CommandStatus::RETRY_PENDING;
                r.nextRetryAtMs = nowMs + calculateRetryBackoffMs(r.attemptCount, r.hopCount);
                r.detail        = "Retry in progress (" + std::to_string(r.attemptCount) +
                                  "/" + std::to_string(r.maxAttempts) + " attempts sent)";
                outRetryScheduled.push_back(r);
                ++i;
                continue;
            }
            r.status         = CommandStatus::TIMEOUT;
            r.completedMs    = nowMs;
            r.confirmedRelay = security::RelayOutputState::UNKNOWN;
            r.gpioReadback   = 0xFF;
            char msg[96];
            std::snprintf(msg,
                          sizeof(msg),
                          "Destination ACK not received after %u attempts — physical relay state unknown.",
                          static_cast<unsigned>(r.attemptCount));
            r.detail = msg;
            outTimedOut.push_back(r);
            moveActiveToHistory(i);
            continue;
        }
        ++i;
    }
}

std::vector<PoleCommandRecord> CommandManager::checkTimeouts(uint32_t nowMs, uint32_t ackTimeoutMs) {
    std::vector<PoleCommandRecord> timedOut;
    for (size_t i = 0; i < activeRecords_.size();) {
        auto& r = activeRecords_[i];
        if (r.status == CommandStatus::SENT_AWAITING_ACK &&
            (nowMs - r.sentMs) >= ackTimeoutMs) {
            r.status         = CommandStatus::TIMEOUT;
            r.completedMs    = nowMs;
            r.confirmedRelay = security::RelayOutputState::UNKNOWN;
            r.gpioReadback   = 0xFF;
            r.detail         = "Destination ACK not received — physical relay state unknown.";
            timedOut.push_back(r);
            moveActiveToHistory(i);
            continue;
        }
        ++i;
    }
    return timedOut;
}

const PoleCommandRecord* CommandManager::findByCommandId(uint32_t commandId) const {
    for (const auto& r : activeRecords_) {
        if (r.commandId == commandId) {
            return &r;
        }
    }
    for (const auto& r : historyRecords_) {
        if (r.commandId == commandId) {
            return &r;
        }
    }
    return nullptr;
}

std::vector<PoleCommandRecord> CommandManager::snapshotRecent(size_t maxItems) const {
    std::vector<PoleCommandRecord> combined;
    combined.reserve(activeRecords_.size() + historyRecords_.size());
    combined.insert(combined.end(), activeRecords_.begin(), activeRecords_.end());
    combined.insert(combined.end(), historyRecords_.begin(), historyRecords_.end());
    std::sort(combined.begin(), combined.end(), [](const PoleCommandRecord& a, const PoleCommandRecord& b) {
        return a.commandId > b.commandId;
    });
    if (combined.size() > maxItems) {
        combined.resize(maxItems);
    }
    return combined;
}

std::vector<PoleCommandRecord> CommandManager::snapshotBatch(uint32_t batchId) const {
    std::vector<PoleCommandRecord> out;
    for (const auto& r : activeRecords_) {
        if (r.batchId == batchId) {
            out.push_back(r);
        }
    }
    for (const auto& r : historyRecords_) {
        if (r.batchId == batchId) {
            out.push_back(r);
        }
    }
    std::sort(out.begin(), out.end(), [](const PoleCommandRecord& a, const PoleCommandRecord& b) {
        return a.commandId < b.commandId;
    });
    return out;
}

std::vector<PoleCommandRecord> CommandManager::snapshotLatestPerPole() const {
    std::vector<PoleCommandRecord> sorted = snapshotRecent(activeRecords_.size() + historyRecords_.size());
    std::vector<PoleCommandRecord> out;
    for (const auto& r : sorted) {
        bool seen = false;
        for (const auto& existing : out) {
            if (existing.targetPoleId == r.targetPoleId) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            out.push_back(r);
        }
    }
    return out;
}

const char* CommandManager::statusToString(CommandStatus st) {
    switch (st) {
        case CommandStatus::QUEUED:            return "Command Queued (QUEUED)";
        case CommandStatus::SENT_AWAITING_ACK: return "SENT (Awaiting Destination ACK)";
        case CommandStatus::RETRY_PENDING:     return "Retry Pending (QUEUED)";
        case CommandStatus::CONFIRMED_ON:      return "Confirmed ON (CONFIRMED)";
        case CommandStatus::CONFIRMED_OFF:     return "Confirmed OFF (CONFIRMED)";
        case CommandStatus::SUPERSEDED:        return "Command Superseded";
        case CommandStatus::TIMEOUT:           return "Command Timeout (TIMEOUT)";
        case CommandStatus::FAILED:
        default:                               return "Command Failed (FAILED)";
    }
}

} // namespace mscb
