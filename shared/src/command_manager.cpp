#include "command_manager.h"

#include <algorithm>

namespace mscb {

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
    for (auto& r : records_) {
        if (r.targetPoleId == targetPoleId &&
            (r.status == CommandStatus::QUEUED || r.status == CommandStatus::SENT_AWAITING_ACK)) {
            r.status = CommandStatus::SUPERSEDED;
            r.completedMs = nowMs;
            r.detail = "Superseded by newer command before completion";
            ++count;
        }
    }
    return count;
}

void CommandManager::trimHistoryIfNeeded() {
    while (records_.size() > kMaxHistoryEntries) {
        // Prefer removing oldest completed records first
        auto it = std::find_if(records_.begin(), records_.end(), [](const PoleCommandRecord& r) {
            return r.status != CommandStatus::QUEUED && r.status != CommandStatus::SENT_AWAITING_ACK;
        });
        if (it != records_.end()) {
            records_.erase(it);
        } else {
            records_.erase(records_.begin());
        }
    }
}

EnqueueBatchResult CommandManager::enqueueTargets(const std::vector<CommandTargetSpec>& targets,
                                                  uint8_t action,
                                                  CommandScope scope,
                                                  uint32_t nowMs) {
    EnqueueBatchResult res;
    res.batchId = nextBatchId_++;

    for (const auto& t : targets) {
        if (t.poleId <= mesh::kGatewayNodeId) {
            continue;
        }
        // 1 & 2. Cancel/supersede any older pending command for this target Pole
        res.supersededCount += supersedePendingForTarget(t.poleId, nowMs);

        // 3 & 4. Assign new strictly increasing SEQ ONLY to the latest command
        const uint32_t cmdId = nextCommandId_++;
        const uint32_t seq   = allocateNextSeq(t.poleId);

        PoleCommandRecord rec;
        rec.commandId    = cmdId;
        rec.batchId      = res.batchId;
        rec.targetPoleId = t.poleId;
        rec.targetName   = t.name;
        rec.action       = action ? 1 : 0;
        rec.scope        = scope;
        rec.seq          = seq;
        rec.status       = CommandStatus::QUEUED;
        rec.createdMs    = nowMs;
        rec.detail       = "Queued for encrypted LoRa transmission";

        records_.push_back(rec);
        res.commandIds.push_back(cmdId);
        ++res.queuedCount;
    }

    trimHistoryIfNeeded();
    return res;
}

bool CommandManager::popNextReadyToSend(PoleCommandRecord& outRecord) {
    for (const auto& r : records_) {
        if (r.status == CommandStatus::QUEUED) {
            outRecord = r;
            return true;
        }
    }
    return false;
}

bool CommandManager::markSent(uint32_t commandId, uint32_t nowMs) {
    for (auto& r : records_) {
        if (r.commandId == commandId) {
            if (r.status != CommandStatus::QUEUED) {
                return false; // Already superseded or failed
            }
            r.status = CommandStatus::SENT_AWAITING_ACK;
            r.sentMs = nowMs;
            r.detail = "Awaiting Target Pole ACK";
            return true;
        }
    }
    return false;
}

bool CommandManager::markSendFailed(uint32_t commandId, const std::string& reason, uint32_t nowMs) {
    for (auto& r : records_) {
        if (r.commandId == commandId) {
            if (r.status == CommandStatus::SUPERSEDED) {
                return false;
            }
            r.status = CommandStatus::FAILED;
            r.completedMs = nowMs;
            r.detail = reason;
            return true;
        }
    }
    return false;
}

bool CommandManager::onAckReceived(const security::RelayAckPlain& ack,
                                   uint32_t nowMs,
                                   PoleCommandRecord& outUpdated) {
    for (auto& r : records_) {
        if (r.targetPoleId == ack.poleId &&
            r.commandId == ack.commandId &&
            r.seq == ack.seq) {
            // Reject stale/outdated ACKs if this command was already superseded
            if (r.status == CommandStatus::SUPERSEDED) {
                return false;
            }
            if (r.status != CommandStatus::SENT_AWAITING_ACK &&
                r.status != CommandStatus::TIMEOUT) {
                return false;
            }

            r.completedMs   = nowMs;
            r.gpioReadback  = ack.gpioReadback;
            r.confirmedRelay = static_cast<security::RelayOutputState>(ack.actualRelayState);

            const auto execSt = static_cast<security::AckExecStatus>(ack.execStatus);
            if (execSt == security::AckExecStatus::OK) {
                if (ack.actualRelayState == static_cast<uint8_t>(security::RelayOutputState::ON)) {
                    r.status = CommandStatus::CONFIRMED_ON;
                    r.detail = "Confirmed ON by destination Pole";
                } else if (ack.actualRelayState == static_cast<uint8_t>(security::RelayOutputState::OFF)) {
                    r.status = CommandStatus::CONFIRMED_OFF;
                    r.detail = "Confirmed OFF by destination Pole";
                } else {
                    r.status = CommandStatus::FAILED;
                    r.detail = "Destination ACK reported unknown relay state";
                }
            } else if (execSt == security::AckExecStatus::REJECTED_STALE_SEQ) {
                r.status = CommandStatus::FAILED;
                r.detail = "Rejected by Pole (stale/superseded SEQ)";
            } else if (execSt == security::AckExecStatus::RELAY_UNCONFIGURED) {
                r.status = CommandStatus::FAILED;
                r.detail = "Relay polarity unconfirmed on Pole hardware";
            } else if (execSt == security::AckExecStatus::INVALID_GPIO) {
                r.status = CommandStatus::FAILED;
                r.detail = "Configured Relay GPIO is invalid for Pole MCU";
            } else {
                r.status = CommandStatus::FAILED;
                r.detail = "Target Pole rejected command";
            }

            outUpdated = r;
            return true;
        }
    }
    return false;
}

std::vector<PoleCommandRecord> CommandManager::checkTimeouts(uint32_t nowMs, uint32_t ackTimeoutMs) {
    std::vector<PoleCommandRecord> timedOut;
    for (auto& r : records_) {
        if (r.status == CommandStatus::SENT_AWAITING_ACK &&
            (nowMs - r.sentMs) >= ackTimeoutMs) {
            r.status = CommandStatus::TIMEOUT;
            r.completedMs = nowMs;
            r.detail = "Command Timeout (no destination Pole ACK)";
            timedOut.push_back(r);
        }
    }
    return timedOut;
}

const PoleCommandRecord* CommandManager::findByCommandId(uint32_t commandId) const {
    for (const auto& r : records_) {
        if (r.commandId == commandId) {
            return &r;
        }
    }
    return nullptr;
}

std::vector<PoleCommandRecord> CommandManager::snapshotRecent(size_t maxItems) const {
    std::vector<PoleCommandRecord> out;
    const size_t n = std::min(maxItems, records_.size());
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        out.push_back(records_[records_.size() - 1 - i]);
    }
    return out;
}

std::vector<PoleCommandRecord> CommandManager::snapshotBatch(uint32_t batchId) const {
    std::vector<PoleCommandRecord> out;
    for (const auto& r : records_) {
        if (r.batchId == batchId) {
            out.push_back(r);
        }
    }
    return out;
}

const char* CommandManager::statusToString(CommandStatus st) {
    switch (st) {
        case CommandStatus::QUEUED:            return "Command Queued";
        case CommandStatus::SENT_AWAITING_ACK: return "Awaiting Target Pole ACK";
        case CommandStatus::CONFIRMED_ON:      return "Confirmed ON";
        case CommandStatus::CONFIRMED_OFF:     return "Confirmed OFF";
        case CommandStatus::SUPERSEDED:        return "Command Superseded";
        case CommandStatus::TIMEOUT:           return "Command Timeout";
        case CommandStatus::FAILED:
        default:                               return "Command Failed";
    }
}

} // namespace mscb
