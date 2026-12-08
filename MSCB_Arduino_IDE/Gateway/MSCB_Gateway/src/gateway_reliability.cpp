#include "gateway_reliability.h"

#include <cstdio>
#include <cstring>

namespace mscb {

#if __cplusplus < 201703L
constexpr size_t   PendingRouteAssignQueue::kMaxEntries;
constexpr uint8_t  PendingRouteAssignQueue::kMaxAttempts;
constexpr uint32_t PendingRouteAssignQueue::kRetryGapMs;
constexpr uint32_t PendingRouteAssignQueue::kDefaultAckWaitMs;
constexpr uint8_t  PendingRouteAssignQueue::kMaxAckTimeouts;
constexpr uint32_t PendingRouteAssignQueue::kUnresolvedCooldownMs;
constexpr uint8_t  PendingRouteAssignQueue::kMaxUnresolvedRecoveryCycles;
constexpr size_t   RouteAssignNoticeTracker::kMaxTrackedPoles;
constexpr size_t   PriorityMeshNoticeBuffer::kCapacity;
constexpr size_t   TelegramDispatchController::kMaxP1Capacity;
constexpr size_t   TelegramDispatchController::kMaxTerminalCmdCapacity;
constexpr size_t   TelegramDispatchController::kMaxP2P3Capacity;
constexpr size_t   TelegramDispatchController::kMaxTerminalDedupHistory;
#endif

AtomicSaveStatus saveAtomicWithBackup(IAtomicFsBackend& fs,
                                      const char* primaryPath,
                                      const char* tempPath,
                                      const char* backupPath,
                                      const std::string& payload,
                                      RegistryPayloadValidator validator) {
    if (!primaryPath || !tempPath || !backupPath || payload.empty()) {
        return AtomicSaveStatus::EMPTY_PAYLOAD;
    }

    if (!fs.writeAll(tempPath, payload)) {
        fs.removeFile(tempPath);
        return AtomicSaveStatus::FAIL_WRITE_TEMP;
    }

    std::string readback;
    if (!fs.readAll(tempPath, readback)) {
        fs.removeFile(tempPath);
        return AtomicSaveStatus::FAIL_READBACK_OPEN;
    }
    if (readback != payload) {
        fs.removeFile(tempPath);
        return AtomicSaveStatus::FAIL_READBACK_MISMATCH;
    }
    if (validator && !validator(readback)) {
        fs.removeFile(tempPath);
        return AtomicSaveStatus::FAIL_VALIDATION;
    }

    // Rotate current primary -> backup before replacing primary, so primary or backup
    // always holds the last known good dataset across sudden power loss.
    bool hasBackup = false;
    if (fs.exists(primaryPath)) {
        if (fs.exists(backupPath)) {
            if (!fs.removeFile(backupPath)) {
                fs.removeFile(tempPath);
                return AtomicSaveStatus::FAIL_BACKUP_ROTATE;
            }
        }
        if (!fs.renameFile(primaryPath, backupPath)) {
            fs.removeFile(tempPath);
            return AtomicSaveStatus::FAIL_BACKUP_ROTATE;
        }
        hasBackup = true;
    }

    if (!fs.renameFile(tempPath, primaryPath)) {
        // Attempt rollback so registry is not left missing if backup exists
        if (hasBackup && !fs.exists(primaryPath) && fs.exists(backupPath)) {
            (void)fs.renameFile(backupPath, primaryPath);
        }
        return AtomicSaveStatus::FAIL_COMMIT_RENAME;
    }

    return AtomicSaveStatus::OK;
}

AtomicLoadStatus loadWithBackupFallback(IAtomicFsBackend& fs,
                                        const char* primaryPath,
                                        const char* backupPath,
                                        RegistryPayloadValidator validator,
                                        std::string& outPayload) {
    outPayload.clear();
    if (!primaryPath || !backupPath) {
        return AtomicLoadStatus::FAILED_CORRUPT;
    }

    const bool hasPrimary = fs.exists(primaryPath);
    const bool hasBackup  = fs.exists(backupPath);
    if (!hasPrimary && !hasBackup) {
        return AtomicLoadStatus::FRESH_EMPTY;
    }

    if (hasPrimary) {
        std::string buf;
        if (fs.readAll(primaryPath, buf) && !buf.empty() && (!validator || validator(buf))) {
            outPayload = std::move(buf);
            return AtomicLoadStatus::PRIMARY_OK;
        }
    }

    if (hasBackup) {
        std::string bkp;
        if (fs.readAll(backupPath, bkp) && !bkp.empty() && (!validator || validator(bkp))) {
            outPayload = std::move(bkp);
            return AtomicLoadStatus::BACKUP_RECOVERED;
        }
    }

    // Do NOT delete or overwrite corrupt files; report corrupt state cleanly.
    return AtomicLoadStatus::FAILED_CORRUPT;
}

bool CallbackDeduplicator::seenOrRecord(const std::string& queryId) {
    if (queryId.empty()) {
        return false;
    }
    for (size_t i = 0; i < count_; ++i) {
        if (ring_[i] == queryId) {
            return true;
        }
    }
    ring_[nextSlot_] = queryId;
    nextSlot_ = (nextSlot_ + 1) % kCapacity;
    if (count_ < kCapacity) {
        ++count_;
    }
    return false;
}

void CallbackDeduplicator::clear() {
    for (size_t i = 0; i < kCapacity; ++i) {
        ring_[i].clear();
    }
    nextSlot_ = 0;
    count_    = 0;
}

uint32_t PendingRouteAssignQueue::calculateAckWaitMs(uint8_t hopCount,
                                                     const lora::LoRaRadioConfig& cfg) {
    const uint8_t hops = (hopCount == 0)
        ? 1
        : (hopCount > mesh::kMaxMeshHops ? mesh::kMaxMeshHops : hopCount);
    const size_t routeAssignWireBytes =
        mesh::kPacketHeaderBytes + 3 + static_cast<size_t>(hops) * 8 + 13 + mesh::kPacketCrcBytes;
    const size_t ackWireBytes = mesh::kPacketHeaderBytes + 23 + mesh::kPacketCrcBytes;
    const uint32_t raAirMs  = ota::calculateLoRaAirtimeMs(routeAssignWireBytes, cfg);
    const uint32_t ackAirMs = ota::calculateLoRaAirtimeMs(ackWireBytes, cfg);
    uint32_t waitMs = static_cast<uint32_t>(hops) * (raAirMs + ackAirMs + 250UL) + 3200UL;
    if (waitMs < kDefaultAckWaitMs) waitMs = kDefaultAckWaitMs;
    if (waitMs > 9000UL) waitMs = 9000UL;
    return waitMs;
}

uint32_t PendingRouteAssignQueue::calculateRetryBackoffMs(uint8_t ackTimeouts, uint8_t hopCount) {
    const uint8_t hops = (hopCount == 0)
        ? 1
        : (hopCount > mesh::kMaxMeshHops ? mesh::kMaxMeshHops : hopCount);
    uint32_t backoffMs = 400UL + static_cast<uint32_t>(ackTimeouts) * 400UL + static_cast<uint32_t>(hops) * 150UL;
    if (backoffMs > 2000UL) backoffMs = 2000UL;
    return backoffMs;
}

bool PendingRouteAssignQueue::hasQueued(uint64_t poleId) const {
    for (const auto& e : entries_) {
        if (e.poleId == poleId) {
            return true;
        }
    }
    return false;
}

bool PendingRouteAssignQueue::hasAwaitingAck(uint64_t poleId) const {
    for (const auto& e : awaitingAck_) {
        if (e.poleId == poleId) {
            return true;
        }
    }
    return false;
}

bool PendingRouteAssignQueue::hasActiveTransaction(uint64_t poleId) const {
    return hasQueued(poleId) || hasAwaitingAck(poleId);
}

bool PendingRouteAssignQueue::getActiveEpoch(uint64_t poleId, uint32_t& outEpoch) const {
    for (const auto& e : awaitingAck_) {
        if (e.poleId == poleId) {
            outEpoch = e.routeEpoch;
            return true;
        }
    }
    for (const auto& e : entries_) {
        if (e.poleId == poleId) {
            outEpoch = e.routeEpoch;
            return true;
        }
    }
    outEpoch = 0;
    return false;
}

const char* resetReasonToString(ResetReasonCode reason) {
    switch (reason) {
        case ResetReasonCode::POWERON:    return "POWERON";
        case ResetReasonCode::EXT:        return "EXT";
        case ResetReasonCode::SW:         return "SW";
        case ResetReasonCode::PANIC:      return "PANIC";
        case ResetReasonCode::INT_WDT:    return "INT_WDT";
        case ResetReasonCode::TASK_WDT:   return "TASK_WDT";
        case ResetReasonCode::WDT:        return "WDT";
        case ResetReasonCode::DEEPSLEEP:  return "DEEPSLEEP";
        case ResetReasonCode::BROWNOUT:   return "BROWNOUT";
        case ResetReasonCode::SDIO:       return "SDIO";
        case ResetReasonCode::USB:        return "USB";
        case ResetReasonCode::JTAG:       return "JTAG";
        case ResetReasonCode::PWR_GLITCH: return "PWR_GLITCH";
        case ResetReasonCode::CPU_LOCKUP: return "CPU_LOCKUP";
        case ResetReasonCode::UNKNOWN:
        default:                          return "UNKNOWN";
    }
}

bool isBrownoutResetReason(ResetReasonCode reason) {
    return reason == ResetReasonCode::BROWNOUT ||
           reason == ResetReasonCode::PWR_GLITCH;
}

void formatBootSessionId(uint32_t bootEpoch, uint32_t sessionNonce, char* out, size_t outSize) {
    if (!out || outSize == 0) {
        return;
    }
    std::snprintf(out,
                  outSize,
                  "B%lu-%08lX",
                  static_cast<unsigned long>(bootEpoch),
                  static_cast<unsigned long>(sessionNonce));
}

void BootSessionCorrelation::init(uint32_t epoch, uint32_t nonce, ResetReasonCode reason) {
    bootEpoch                   = epoch;
    sessionNonce                = nonce;
    resetReason                 = reason;
    brownoutDetected            = isBrownoutResetReason(reason);
    interruptedRouteAssignCount = 0;
    interruptedCommandCount     = 0;
    formatBootSessionId(epoch, nonce, sessionId, sizeof(sessionId));
}

bool BootSessionCorrelation::matchesSession(uint32_t txnBootEpoch, uint32_t txnSessionNonce) const {
    return bootEpoch != 0 &&
           txnBootEpoch == bootEpoch &&
           txnSessionNonce == sessionNonce;
}

bool PendingRouteAssignQueue::enqueue(uint64_t poleId,
                                      uint32_t nowMs,
                                      uint32_t routeEpoch,
                                      uint8_t hopCount,
                                      bool trackNotice,
                                      uint32_t initialDelayMs,
                                      uint8_t expectedRegState,
                                      uint64_t expectedParentId,
                                      uint32_t bootSessionNonce) {
    if (poleId == 0) {
        return false;
    }
    const uint8_t boundedHops = (hopCount == 0) ? 1 : hopCount;

    // Single active transaction per Pole across awaiting-ACK and queued entries:
    // - If an active awaiting-ACK transaction exists for the same epoch (or routeEpoch==0),
    //   do NOT replace/restart it or add a competing queued entry.
    // - Only supersede when a genuinely new non-zero routeEpoch differs AND we have
    //   confirmed space to queue the replacement transaction.
    for (size_t i = 0; i < awaitingAck_.size(); ++i) {
        if (awaitingAck_[i].poleId == poleId &&
            (routeEpoch == 0 || routeEpoch == awaitingAck_[i].routeEpoch)) {
            return true;
        }
    }

    size_t existingQueuedIdx = entries_.size();
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].poleId == poleId) {
            existingQueuedIdx = i;
            break;
        }
    }

    if (existingQueuedIdx == entries_.size() && entries_.size() >= kMaxEntries) {
        ++totalDroppedCapacity_;
        lastFailureReason_ = "QUEUE_FULL";
        lastFailurePoleId_ = poleId;
        return false;
    }

    // Now safe to supersede any older-epoch awaiting-ACK entry for this Pole.
    for (size_t i = 0; i < awaitingAck_.size();) {
        if (awaitingAck_[i].poleId == poleId &&
            routeEpoch != 0 &&
            routeEpoch != awaitingAck_[i].routeEpoch) {
            awaitingAck_.erase(awaitingAck_.begin() + static_cast<ptrdiff_t>(i));
        } else {
            ++i;
        }
    }

    if (existingQueuedIdx < entries_.size()) {
        auto& e = entries_[existingQueuedIdx];
        if (routeEpoch == 0 || routeEpoch == e.routeEpoch) {
            // Preserve existing attempts, ackTimeouts, and backoff schedule for same logical txn
            e.hopCount = boundedHops;
            if (trackNotice) {
                e.trackNotice = true;
            }
            if (expectedRegState != 0xFF) {
                e.expectedRegState = expectedRegState;
            }
            if (expectedParentId != 0) {
                e.expectedParentId = expectedParentId;
            }
            if (bootSessionNonce != 0) {
                e.bootSessionNonce = bootSessionNonce;
            }
            return true;
        }
        // Supersede with a genuinely new epoch
        e.routeEpoch       = routeEpoch;
        e.queuedAtMs       = nowMs;
        e.nextTryMs        = nowMs + initialDelayMs;
        e.attempts         = 0;
        e.ackTimeouts      = 0;
        e.hopCount         = boundedHops;
        e.trackNotice      = trackNotice;
        e.expectedRegState = expectedRegState;
        e.expectedParentId = expectedParentId;
        e.bootSessionNonce = bootSessionNonce;
        return true;
    }

    DeferredRouteAssignEntry e{};
    e.poleId           = poleId;
    e.routeEpoch       = routeEpoch;
    e.queuedAtMs       = nowMs;
    e.nextTryMs        = nowMs + initialDelayMs;
    e.attempts         = 0;
    e.ackTimeouts      = 0;
    e.hopCount         = boundedHops;
    e.trackNotice      = trackNotice;
    e.expectedRegState = expectedRegState;
    e.expectedParentId = expectedParentId;
    e.bootSessionNonce = bootSessionNonce;
    entries_.push_back(e);
    ++totalEnqueued_;
    return true;
}

bool PendingRouteAssignQueue::popNextReady(uint32_t nowMs, DeferredRouteAssignEntry& outEntry) {
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (static_cast<int32_t>(nowMs - entries_[i].nextTryMs) >= 0) {
            outEntry = entries_[i];
            entries_.erase(entries_.begin() + static_cast<ptrdiff_t>(i));
            return true;
        }
    }
    return false;
}

void PendingRouteAssignQueue::reportOutcome(const DeferredRouteAssignEntry& entry, bool ok, uint32_t nowMs) {
    if (ok) {
        return;
    }
    if (entry.attempts + 1 >= kMaxAttempts) {
        ++totalDroppedMaxRetries_;
        lastFailureReason_ = "MAX_TX_RETRIES_EXHAUSTED";
        lastFailurePoleId_ = entry.poleId;
        return;
    }
    if (entries_.size() >= kMaxEntries) {
        ++totalDroppedCapacity_;
        lastFailureReason_ = "RETRY_QUEUE_FULL";
        lastFailurePoleId_ = entry.poleId;
        return;
    }
    DeferredRouteAssignEntry retry = entry;
    ++retry.attempts;
    retry.nextTryMs = nowMs + kRetryGapMs;
    entries_.push_back(retry);
    ++totalRetries_;
    lastFailureReason_ = "LORA_TX_FAILED";
    lastFailurePoleId_ = entry.poleId;
}

void PendingRouteAssignQueue::reportBuildFailure(const DeferredRouteAssignEntry& entry,
                                                 uint32_t nowMs,
                                                 bool retryLater) {
    ++totalBuildFailures_;
    lastFailureReason_ = "BUILD_PACKET_FAILED";
    lastFailurePoleId_ = entry.poleId;
    if (!retryLater) {
        return;
    }
    if (entry.attempts + 1 >= kMaxAttempts) {
        ++totalDroppedMaxRetries_;
        lastFailureReason_ = "BUILD_PACKET_EXHAUSTED";
        return;
    }
    if (entries_.size() >= kMaxEntries) {
        ++totalDroppedCapacity_;
        lastFailureReason_ = "RETRY_QUEUE_FULL";
        return;
    }
    DeferredRouteAssignEntry retry = entry;
    ++retry.attempts;
    retry.nextTryMs = nowMs + kRetryGapMs;
    entries_.push_back(retry);
    ++totalRetries_;
}

void PendingRouteAssignQueue::trackAwaitingAck(uint64_t poleId,
                                               uint32_t routeEpoch,
                                               uint32_t nowMs,
                                               uint8_t priorAckTimeouts,
                                               uint32_t ackTimeoutMs,
                                               uint8_t hopCount,
                                               bool trackNotice,
                                               uint8_t expectedRegState,
                                               uint64_t expectedParentId,
                                               uint32_t bootSessionNonce) {
    if (poleId == 0) {
        return;
    }
    // Keep awaitingAck_ and entries_ mutually exclusive for a given Pole
    for (size_t i = 0; i < entries_.size();) {
        if (entries_[i].poleId == poleId) {
            entries_.erase(entries_.begin() + static_cast<ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
    const uint8_t boundedHops = (hopCount == 0) ? 1 : hopCount;
    for (auto& e : awaitingAck_) {
        if (e.poleId == poleId) {
            e.routeEpoch    = routeEpoch;
            e.ackTimeouts   = priorAckTimeouts;
            e.ackDeadlineMs = nowMs + ackTimeoutMs;
            e.hopCount      = boundedHops;
            e.trackNotice   = trackNotice;
            if (expectedRegState != 0xFF) {
                e.expectedRegState = expectedRegState;
            }
            if (expectedParentId != 0) {
                e.expectedParentId = expectedParentId;
            }
            if (bootSessionNonce != 0) {
                e.bootSessionNonce = bootSessionNonce;
            }
            return;
        }
    }
    if (awaitingAck_.size() >= kMaxEntries) {
        awaitingAck_.erase(awaitingAck_.begin());
    }
    DeferredRouteAssignEntry ackEntry{};
    ackEntry.poleId           = poleId;
    ackEntry.routeEpoch       = routeEpoch;
    ackEntry.queuedAtMs       = nowMs;
    ackEntry.ackTimeouts      = priorAckTimeouts;
    ackEntry.ackDeadlineMs    = nowMs + ackTimeoutMs;
    ackEntry.hopCount         = boundedHops;
    ackEntry.trackNotice      = trackNotice;
    ackEntry.expectedRegState = expectedRegState;
    ackEntry.expectedParentId = expectedParentId;
    ackEntry.bootSessionNonce = bootSessionNonce;
    awaitingAck_.push_back(ackEntry);
}

RouteAckConfirmResult PendingRouteAssignQueue::confirmAckDetailed(uint64_t poleId,
                                                                    uint32_t ackEpoch,
                                                                    DeferredRouteAssignEntry* outConfirmed) {
    for (size_t i = 0; i < awaitingAck_.size(); ++i) {
        if (awaitingAck_[i].poleId == poleId) {
            if (ackEpoch == 0 || awaitingAck_[i].routeEpoch != ackEpoch) {
                ++totalAckEpochMismatch_;
                lastFailureReason_ = "ROUTE_ASSIGN_ACK_EPOCH_MISMATCH";
                lastFailurePoleId_ = poleId;
                return RouteAckConfirmResult::EPOCH_MISMATCH;
            }
            if (outConfirmed) {
                *outConfirmed = awaitingAck_[i];
            }
            awaitingAck_.erase(awaitingAck_.begin() + static_cast<ptrdiff_t>(i));
            ++totalAckConfirmed_;
            return RouteAckConfirmResult::CONFIRMED;
        }
    }
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].poleId == poleId) {
            if (ackEpoch == 0 || entries_[i].routeEpoch != ackEpoch) {
                ++totalAckEpochMismatch_;
                lastFailureReason_ = "ROUTE_ASSIGN_ACK_EPOCH_MISMATCH";
                lastFailurePoleId_ = poleId;
                return RouteAckConfirmResult::EPOCH_MISMATCH;
            }
            if (outConfirmed) {
                *outConfirmed = entries_[i];
            }
            entries_.erase(entries_.begin() + static_cast<ptrdiff_t>(i));
            ++totalAckConfirmed_;
            return RouteAckConfirmResult::CONFIRMED;
        }
    }
    return RouteAckConfirmResult::NOT_FOUND;
}

bool PendingRouteAssignQueue::confirmAck(uint64_t poleId,
                                         uint32_t ackEpoch,
                                         DeferredRouteAssignEntry* outConfirmed) {
    return confirmAckDetailed(poleId, ackEpoch, outConfirmed) == RouteAckConfirmResult::CONFIRMED;
}

void PendingRouteAssignQueue::pollAckTimeouts(uint32_t nowMs,
                                              std::vector<DeferredRouteAssignEntry>& outRequeued,
                                              std::vector<DeferredRouteAssignEntry>& outTimedOut,
                                              uint32_t retryBackoffMs) {
    outRequeued.clear();
    outTimedOut.clear();
    for (size_t i = 0; i < awaitingAck_.size();) {
        if (static_cast<int32_t>(nowMs - awaitingAck_[i].ackDeadlineMs) >= 0) {
            DeferredRouteAssignEntry expired = awaitingAck_[i];
            awaitingAck_.erase(awaitingAck_.begin() + static_cast<ptrdiff_t>(i));
            ++totalAckTimeouts_;
            lastFailurePoleId_ = expired.poleId;
            if (expired.ackTimeouts + 1 < kMaxAckTimeouts &&
                !hasQueued(expired.poleId) &&
                entries_.size() < kMaxEntries) {
                DeferredRouteAssignEntry retry = expired;
                retry.attempts    = 0;
                retry.ackTimeouts = static_cast<uint8_t>(expired.ackTimeouts + 1);
                retry.nextTryMs   = nowMs + retryBackoffMs;
                entries_.push_back(retry);
                ++totalRetries_;
                lastFailureReason_ = "ROUTE_ASSIGN_ACK_RETRY";
                outRequeued.push_back(retry);
            } else {
                lastFailureReason_ = "ROUTE_ASSIGN_ACK_TIMEOUT";
                outTimedOut.push_back(expired);
            }
        } else {
            ++i;
        }
    }
}

void PendingRouteAssignQueue::remove(uint64_t poleId) {
    for (size_t i = 0; i < entries_.size();) {
        if (entries_[i].poleId == poleId) {
            entries_.erase(entries_.begin() + static_cast<ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
    for (size_t i = 0; i < awaitingAck_.size();) {
        if (awaitingAck_[i].poleId == poleId) {
            awaitingAck_.erase(awaitingAck_.begin() + static_cast<ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
}

void PendingRouteAssignQueue::clear() {
    entries_.clear();
    awaitingAck_.clear();
    totalEnqueued_          = 0;
    totalRetries_           = 0;
    totalDroppedCapacity_   = 0;
    totalDroppedMaxRetries_ = 0;
    totalBuildFailures_     = 0;
    totalAckConfirmed_      = 0;
    totalAckEpochMismatch_  = 0;
    totalAckTimeouts_       = 0;
    lastFailureReason_      = "NONE";
    lastFailurePoleId_      = 0;
}

const char* routeAssignTriggerToString(RouteAssignTrigger trigger) {
    switch (trigger) {
        case RouteAssignTrigger::NONE_UNCHANGED_CONFIRMED:    return "NONE_UNCHANGED_CONFIRMED";
        case RouteAssignTrigger::NONE_IN_FLIGHT_UNCHANGED:    return "NONE_IN_FLIGHT_UNCHANGED";
        case RouteAssignTrigger::NONE_COOLDOWN_OR_EXHAUSTED:  return "NONE_COOLDOWN_OR_EXHAUSTED";
        case RouteAssignTrigger::NEW_POLE_INITIAL:            return "NEW_POLE_INITIAL";
        case RouteAssignTrigger::STATE_TRANSITION:            return "STATE_TRANSITION";
        case RouteAssignTrigger::ROUTE_CHANGED:               return "ROUTE_CHANGED";
        case RouteAssignTrigger::UNRESOLVED_CONTROLLED_RETRY: return "UNRESOLVED_CONTROLLED_RETRY";
        case RouteAssignTrigger::ROUTE_LOST_OR_INVALID:       return "ROUTE_LOST_OR_INVALID";
        default:                                              return "UNKNOWN";
    }
}

DiscoveryRouteAssignDecision evaluateDiscoveryRouteAssignDecision(const DiscoveryRouteAssignInput& in) {
    DiscoveryRouteAssignDecision out{};
    if (in.outcome == DiscoveryOutcome::IGNORED_INVALID) {
        return out;
    }

    if (!in.existedBefore || in.outcome == DiscoveryOutcome::NEW_PENDING) {
        if (in.hasActiveTxnInQueue) {
            out.shouldInitiate = false;
            out.trigger        = RouteAssignTrigger::NONE_IN_FLIGHT_UNCHANGED;
            return out;
        }
        out.shouldInitiate   = true;
        out.allocateNewEpoch = true;
        out.trackNotice      = true;
        out.trigger          = RouteAssignTrigger::NEW_POLE_INITIAL;
        return out;
    }

    if (in.currState != PoleRegState::DELETED &&
        (in.routeInvalidOrLost || (in.hadRouteBefore && !in.hasRouteAfter))) {
        out.shouldInitiate     = false;
        out.enterRouteRecovery = true;
        out.trigger            = RouteAssignTrigger::ROUTE_LOST_OR_INVALID;
        return out;
    }

    const bool stateChanged =
        (in.prevState != in.currState) ||
        (in.outcome == DiscoveryOutcome::REDETECTED_DELETED && !in.prevRedetectedAfterDelete) ||
        (in.currAssignStatus == RouteAssignStatus::NONE);

    const bool parentChanged = (in.prevParentId != in.currParentId);
    const bool hopChanged =
        (in.prevHopCount != 0 && in.currHopCount != 0 && in.prevHopCount != in.currHopCount);
    const bool routeChanged =
        (in.hadRouteBefore != in.hasRouteAfter) ||
        (in.hasRouteAfter && in.routeBefore != in.routeAfter) ||
        hopChanged;

    const bool hasConfirmedSnapshot = (in.confirmedRegState != 0xFF);
    const bool differsFromConfirmed = hasConfirmedSnapshot && (
        (static_cast<uint8_t>(in.currState) != in.confirmedRegState) ||
        (in.currParentId != in.confirmedParentId) ||
        (in.confirmedHopCount != 0 && in.currHopCount != 0 && in.currHopCount != in.confirmedHopCount) ||
        (in.hasRouteAfter && !in.confirmedRouteHops.empty() && in.routeAfter != in.confirmedRouteHops));

    if (in.hasActiveTxnInQueue) {
        if (stateChanged ||
            (in.currState != PoleRegState::PENDING && (parentChanged || routeChanged))) {
            out.shouldInitiate   = true;
            out.allocateNewEpoch = true;
            out.trackNotice      = true;
            out.trigger          = stateChanged ? RouteAssignTrigger::STATE_TRANSITION
                                                : RouteAssignTrigger::ROUTE_CHANGED;
            return out;
        }
        out.shouldInitiate = false;
        out.trigger        = RouteAssignTrigger::NONE_IN_FLIGHT_UNCHANGED;
        return out;
    }

    if (stateChanged) {
        out.shouldInitiate   = true;
        out.allocateNewEpoch = true;
        out.trackNotice      = true;
        out.trigger          = RouteAssignTrigger::STATE_TRANSITION;
        return out;
    }

    if (parentChanged || routeChanged || differsFromConfirmed) {
        out.shouldInitiate   = true;
        out.allocateNewEpoch = true;
        out.trackNotice      = true;
        out.trigger          = RouteAssignTrigger::ROUTE_CHANGED;
        return out;
    }

    if (in.pendingRouteAssignUnresolved) {
        const bool cooldownActive =
            (in.cooldownUntilMs != 0) &&
            (static_cast<int32_t>(in.nowMs - in.cooldownUntilMs) < 0);
        if (cooldownActive ||
            in.recoveryCycles >= PendingRouteAssignQueue::kMaxUnresolvedRecoveryCycles) {
            out.shouldInitiate = false;
            out.trigger        = RouteAssignTrigger::NONE_COOLDOWN_OR_EXHAUSTED;
            return out;
        }
        out.shouldInitiate   = true;
        out.allocateNewEpoch = (in.savedRouteEpoch == 0);
        out.reuseEpoch       = in.savedRouteEpoch;
        out.trackNotice      = true;
        out.trigger          = RouteAssignTrigger::UNRESOLVED_CONTROLLED_RETRY;
        return out;
    }

    out.shouldInitiate = false;
    out.trigger        = RouteAssignTrigger::NONE_UNCHANGED_CONFIRMED;
    return out;
}

namespace {

bool isRouteAssignFailureStatus(RouteAssignStatus st) {
    return st == RouteAssignStatus::TIMED_OUT ||
           st == RouteAssignStatus::LOCAL_TX_FAIL ||
           st == RouteAssignStatus::BUILD_FAILED ||
           st == RouteAssignStatus::QUEUE_FULL_REJECTED;
}

} // namespace

bool RouteAssignNoticeTracker::shouldEmit(uint64_t poleId,
                                          uint32_t routeEpoch,
                                          RouteAssignStatus status) {
    return shouldEmitRouteState(poleId, routeEpoch, status, 0xFF, 0, 0);
}

bool RouteAssignNoticeTracker::shouldEmitRouteState(uint64_t poleId,
                                                    uint32_t routeEpoch,
                                                    RouteAssignStatus status,
                                                    uint8_t appliedRegState,
                                                    uint64_t appliedParentId,
                                                    uint8_t hopCount) {
    if (poleId == 0) {
        return false;
    }
    // Never emit intermediate QUEUED / LOCAL_TX_OK statuses as Telegram alerts
    if (status == RouteAssignStatus::NONE ||
        status == RouteAssignStatus::QUEUED ||
        status == RouteAssignStatus::LOCAL_TX_OK) {
        return false;
    }
    const bool isFailure = isRouteAssignFailureStatus(status);
    const bool isActiveConfirmed =
        (status == RouteAssignStatus::DESTINATION_CONFIRMED) &&
        (appliedRegState == static_cast<uint8_t>(PoleRegState::ACTIVE));
    const bool isNonActiveConfirmed =
        (status == RouteAssignStatus::DESTINATION_CONFIRMED) &&
        (appliedRegState != static_cast<uint8_t>(PoleRegState::ACTIVE));

    for (auto& e : entries_) {
        if (e.poleId == poleId) {
            if (e.lastNotifiedEpoch == routeEpoch && e.lastNotifiedStatus == status) {
                ++suppressedCount_;
                return false;
            }
            if (isActiveConfirmed &&
                e.hasConfirmedActive &&
                !e.lastEmittedFailure &&
                e.lastConfirmedRegState == appliedRegState &&
                e.lastConfirmedParentId == appliedParentId &&
                (hopCount == 0 || e.lastConfirmedHopCount == 0 || e.lastConfirmedHopCount == hopCount)) {
                e.lastNotifiedEpoch  = routeEpoch;
                e.lastNotifiedStatus = status;
                ++suppressedCount_;
                return false;
            }
            e.lastNotifiedEpoch  = routeEpoch;
            e.lastNotifiedStatus = status;
            if (isFailure) {
                e.lastEmittedFailure = true;
            } else if (isActiveConfirmed) {
                e.hasConfirmedActive    = true;
                e.lastConfirmedRegState = appliedRegState;
                e.lastConfirmedParentId = appliedParentId;
                e.lastConfirmedHopCount = hopCount;
                e.lastEmittedFailure    = false;
            } else if (isNonActiveConfirmed) {
                // Deleting or un-activating resets prior active route confirmation so
                // future Re-registration with identical parent/hops still notifies admin.
                e.hasConfirmedActive    = false;
                e.lastConfirmedRegState = appliedRegState;
                e.lastConfirmedParentId = 0;
                e.lastConfirmedHopCount = 0;
                e.lastEmittedFailure    = false;
            } else {
                e.lastEmittedFailure = false;
            }
            return true;
        }
    }
    if (entries_.size() >= kMaxTrackedPoles) {
        entries_.erase(entries_.begin());
    }
    Entry entry{};
    entry.poleId             = poleId;
    entry.lastNotifiedEpoch  = routeEpoch;
    entry.lastNotifiedStatus = status;
    entry.lastEmittedFailure = isFailure;
    if (isActiveConfirmed) {
        entry.hasConfirmedActive    = true;
        entry.lastConfirmedRegState = appliedRegState;
        entry.lastConfirmedParentId = appliedParentId;
        entry.lastConfirmedHopCount = hopCount;
    }
    entries_.push_back(entry);
    return true;
}

void RouteAssignNoticeTracker::resetPole(uint64_t poleId) {
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].poleId == poleId) {
            entries_.erase(entries_.begin() + static_cast<ptrdiff_t>(i));
            return;
        }
    }
}

void RouteAssignNoticeTracker::clear() {
    entries_.clear();
    suppressedCount_ = 0;
}

NoticePriority classifyMeshNoticePriority(MeshNoticeType type) {
    switch (type) {
        case MeshNoticeType::CMD_ACK_RESULT:
        case MeshNoticeType::CMD_TIMEOUT_RESULT:
            return NoticePriority::PRIORITY_1_IMMEDIATE;
        case MeshNoticeType::ROUTE_ASSIGN_RESULT:
        case MeshNoticeType::NONE:
            return NoticePriority::PRIORITY_3_BACKGROUND;
        default:
            return NoticePriority::PRIORITY_2_IMPORTANT;
    }
}

namespace {

bool isTerminalCmdNoticeType(MeshNoticeType type) {
    return type == MeshNoticeType::CMD_ACK_RESULT ||
           type == MeshNoticeType::CMD_TIMEOUT_RESULT;
}

bool isCoalesceableNoticeType(MeshNoticeType type) {
    return type == MeshNoticeType::ROUTE_ASSIGN_RESULT ||
           type == MeshNoticeType::NEW_PENDING_POLE ||
           type == MeshNoticeType::REDETECTED_DELETED_POLE ||
           type == MeshNoticeType::POLE_OFFLINE_ALERT ||
           type == MeshNoticeType::POLE_RECOVERY_ALERT;
}

} // namespace

std::string formatConciseRelayResultText(const std::string& poleDisplayName,
                                         const MeshAdminNotice& notice) {
    const std::string label =
        poleDisplayName.empty() ? mesh::formatNodeId(notice.poleId) : poleDisplayName;

    const char* actionWord = "RELAY";
    if (notice.requestedAction == 1) {
        actionWord = "ON";
    } else if (notice.requestedAction == 0) {
        actionWord = "OFF";
    } else if (notice.cmdStatus == CommandStatus::CONFIRMED_ON) {
        actionWord = "ON";
    } else if (notice.cmdStatus == CommandStatus::CONFIRMED_OFF) {
        actionWord = "OFF";
    }

    if (notice.type == MeshNoticeType::CMD_TIMEOUT_RESULT ||
        notice.cmdStatus == CommandStatus::TIMEOUT) {
        return label + " \xe2\x80\x94 " + actionWord + " NOT CONFIRMED (ACK timeout)";
    }

    if (notice.cmdStatus == CommandStatus::CONFIRMED_ON) {
        return label + " \xe2\x80\x94 ON CONFIRMED \xe2\x9c\x85";
    }
    if (notice.cmdStatus == CommandStatus::CONFIRMED_OFF) {
        return label + " \xe2\x80\x94 OFF CONFIRMED \xe2\x9c\x85";
    }

    // Command failed: report concise authoritative GPIO/exec reason in parentheses.
    std::string reason;
    const uint8_t expectedGpio =
        (notice.requestedAction == 1) ? 1U : ((notice.requestedAction == 0) ? 0U : 0xFFU);
    if (notice.execStatus == static_cast<uint8_t>(security::AckExecStatus::GPIO_READBACK_MISMATCH) ||
        (notice.execStatus == static_cast<uint8_t>(security::AckExecStatus::OK) &&
         expectedGpio != 0xFFU && notice.gpioReadback != expectedGpio)) {
        if (notice.gpioReadback == 0U) {
            reason = "GPIO26 readback LOW";
        } else if (notice.gpioReadback == 1U) {
            reason = "GPIO26 readback HIGH";
        } else {
            reason = "GPIO26 readback mismatch";
        }
    } else if (notice.execStatus == static_cast<uint8_t>(security::AckExecStatus::RELAY_UNCONFIGURED)) {
        reason = "relay unconfigured";
    } else if (notice.execStatus == static_cast<uint8_t>(security::AckExecStatus::INVALID_GPIO)) {
        reason = "invalid GPIO";
    } else if (notice.execStatus == static_cast<uint8_t>(security::AckExecStatus::REJECTED_STALE_SEQ)) {
        reason = "stale SEQ";
    } else if (notice.execStatus == static_cast<uint8_t>(security::AckExecStatus::REJECTED_TARGET)) {
        reason = "target mismatch";
    } else if (notice.execStatus == static_cast<uint8_t>(security::AckExecStatus::OK)) {
        if (notice.gpioReadback == 0U && notice.requestedAction == 1U) {
            reason = "GPIO26 readback LOW";
        } else if (notice.gpioReadback == 1U && notice.requestedAction == 0U) {
            reason = "GPIO26 readback HIGH";
        } else {
            reason = "relay state mismatch";
        }
    } else if (std::strstr(notice.detail, "GPIO26 readback LOW") != nullptr) {
        reason = "GPIO26 readback LOW";
    } else if (std::strstr(notice.detail, "GPIO26 readback HIGH") != nullptr) {
        reason = "GPIO26 readback HIGH";
    } else if (std::strstr(notice.detail, "GPIO26 output could not be verified") != nullptr) {
        reason = (notice.gpioReadback == 0U)
                     ? "GPIO26 readback LOW"
                     : ((notice.gpioReadback == 1U) ? "GPIO26 readback HIGH" : "GPIO26 readback mismatch");
    } else if (notice.detail[0] != '\0') {
        reason = notice.detail;
    } else {
        reason = "execution failed";
    }

    return label + " \xe2\x80\x94 " + actionWord + " FAILED \xe2\x9d\x8c (" + reason + ")";
}

size_t PriorityMeshNoticeBuffer::cancelRouteTimeoutsForPole(uint64_t poleId, uint32_t confirmedEpoch) {
    size_t removed = 0;
    for (size_t i = 0; i < items_.size();) {
        if (items_[i].type == MeshNoticeType::ROUTE_ASSIGN_RESULT &&
            items_[i].poleId == poleId &&
            isRouteAssignFailureStatus(items_[i].routeAssignStatus) &&
            (confirmedEpoch == 0 || items_[i].seq == 0 || items_[i].seq <= confirmedEpoch)) {
            items_.erase(items_.begin() + static_cast<ptrdiff_t>(i));
            ++removed;
            ++cancelledCount_;
        } else {
            ++i;
        }
    }
    return removed;
}

bool PriorityMeshNoticeBuffer::push(const MeshAdminNotice& notice) {
    if (notice.type == MeshNoticeType::NONE) {
        return false;
    }

    if (notice.type == MeshNoticeType::ROUTE_ASSIGN_RESULT &&
        notice.routeAssignStatus == RouteAssignStatus::DESTINATION_CONFIRMED) {
        cancelRouteTimeoutsForPole(notice.poleId, notice.seq);
    }

    if (isTerminalCmdNoticeType(notice.type) && notice.commandId != 0) {
        for (auto& existing : items_) {
            if (isTerminalCmdNoticeType(existing.type) &&
                existing.poleId == notice.poleId &&
                existing.commandId == notice.commandId &&
                existing.seq == notice.seq) {
                if (existing.type == MeshNoticeType::CMD_TIMEOUT_RESULT &&
                    notice.type == MeshNoticeType::CMD_ACK_RESULT) {
                    existing = notice;
                }
                ++coalescedCount_;
                return true;
            }
        }
    }

    if (isCoalesceableNoticeType(notice.type)) {
        for (auto& existing : items_) {
            if (existing.type == notice.type && existing.poleId == notice.poleId) {
                if (notice.type == MeshNoticeType::ROUTE_ASSIGN_RESULT &&
                    existing.seq != 0 && notice.seq != 0 && notice.seq < existing.seq) {
                    // Do not overwrite newer epoch update with stale epoch
                    ++coalescedCount_;
                    return true;
                }
                existing = notice;
                ++coalescedCount_;
                return true;
            }
        }
    }

    if (items_.size() >= kCapacity) {
        const NoticePriority newPrio = classifyMeshNoticePriority(notice.type);
        bool evicted = false;
        if (newPrio == NoticePriority::PRIORITY_1_IMMEDIATE ||
            newPrio == NoticePriority::PRIORITY_2_IMPORTANT) {
            // Evict oldest Priority 3 background notice first
            for (size_t i = 0; i < items_.size(); ++i) {
                if (classifyMeshNoticePriority(items_[i].type) == NoticePriority::PRIORITY_3_BACKGROUND) {
                    items_.erase(items_.begin() + static_cast<ptrdiff_t>(i));
                    ++droppedCount_;
                    evicted = true;
                    break;
                }
            }
            if (!evicted && newPrio == NoticePriority::PRIORITY_1_IMMEDIATE) {
                for (size_t i = 0; i < items_.size(); ++i) {
                    if (classifyMeshNoticePriority(items_[i].type) == NoticePriority::PRIORITY_2_IMPORTANT &&
                        items_[i].type != MeshNoticeType::NEW_PENDING_POLE &&
                        items_[i].type != MeshNoticeType::REDETECTED_DELETED_POLE) {
                        items_.erase(items_.begin() + static_cast<ptrdiff_t>(i));
                        ++droppedCount_;
                        evicted = true;
                        break;
                    }
                }
            }
            if (!evicted && newPrio == NoticePriority::PRIORITY_1_IMMEDIATE) {
                for (size_t i = 0; i < items_.size(); ++i) {
                    if (classifyMeshNoticePriority(items_[i].type) == NoticePriority::PRIORITY_2_IMPORTANT) {
                        items_.erase(items_.begin() + static_cast<ptrdiff_t>(i));
                        ++droppedCount_;
                        evicted = true;
                        break;
                    }
                }
            }
        }
        if (!evicted) {
            ++droppedCount_;
            return false;
        }
    }

    items_.push_back(notice);
    ++pushedCount_;
    return true;
}

bool PriorityMeshNoticeBuffer::popNext(MeshAdminNotice& outNotice) {
    if (items_.empty()) {
        return false;
    }
    for (size_t i = 0; i < items_.size(); ++i) {
        if (classifyMeshNoticePriority(items_[i].type) == NoticePriority::PRIORITY_1_IMMEDIATE) {
            outNotice = items_[i];
            items_.erase(items_.begin() + static_cast<ptrdiff_t>(i));
            return true;
        }
    }
    for (size_t i = 0; i < items_.size(); ++i) {
        if (classifyMeshNoticePriority(items_[i].type) == NoticePriority::PRIORITY_2_IMPORTANT) {
            outNotice = items_[i];
            items_.erase(items_.begin() + static_cast<ptrdiff_t>(i));
            return true;
        }
    }
    outNotice = items_.front();
    items_.erase(items_.begin());
    return true;
}

void PriorityMeshNoticeBuffer::clear() {
    items_.clear();
    pushedCount_    = 0;
    droppedCount_   = 0;
    coalescedCount_ = 0;
    cancelledCount_ = 0;
}

size_t PriorityMeshNoticeBuffer::priority1Count() const {
    size_t c = 0;
    for (const auto& item : items_) {
        if (classifyMeshNoticePriority(item.type) == NoticePriority::PRIORITY_1_IMMEDIATE) {
            ++c;
        }
    }
    return c;
}

size_t PriorityMeshNoticeBuffer::priority2Count() const {
    size_t c = 0;
    for (const auto& item : items_) {
        if (classifyMeshNoticePriority(item.type) == NoticePriority::PRIORITY_2_IMPORTANT) {
            ++c;
        }
    }
    return c;
}

size_t PriorityMeshNoticeBuffer::priority3Count() const {
    size_t c = 0;
    for (const auto& item : items_) {
        if (classifyMeshNoticePriority(item.type) == NoticePriority::PRIORITY_3_BACKGROUND) {
            ++c;
        }
    }
    return c;
}

uint32_t TelegramDispatchController::terminalCmdRetryBackoffMs(uint8_t attempts) {
    if (attempts <= 1) {
        return 1000UL;
    }
    if (attempts == 2) {
        return 1500UL;
    }
    return 2000UL;
}

uint32_t TelegramDispatchController::retryBackoffMs(uint8_t attempts) {
    const uint8_t shift = (attempts > 2) ? 2 : attempts;
    const uint32_t ms = 10000UL << shift;
    return (ms > 60000UL) ? 60000UL : ms;
}

bool TelegramDispatchController::wasTerminalCmdAlreadyDelivered(const MeshAdminNotice& notice) const {
    if (notice.commandId == 0) {
        return false;
    }
    for (const auto& k : recentTerminalDelivered_) {
        if (k.poleId == notice.poleId &&
            k.commandId == notice.commandId &&
            k.seq == notice.seq) {
            // Once ACK result delivered, suppress both duplicate ACK and stale TIMEOUT.
            if (k.type == MeshNoticeType::CMD_ACK_RESULT) {
                return true;
            }
            if (k.type == notice.type) {
                return true;
            }
        }
    }
    return false;
}

void TelegramDispatchController::recordTerminalCmdDelivered(const MeshAdminNotice& notice) {
    if (notice.commandId == 0 || !isTerminalCmdNoticeType(notice.type)) {
        return;
    }
    for (auto& k : recentTerminalDelivered_) {
        if (k.poleId == notice.poleId &&
            k.commandId == notice.commandId &&
            k.seq == notice.seq &&
            k.type == notice.type) {
            return;
        }
    }
    if (recentTerminalDelivered_.size() >= kMaxTerminalDedupHistory) {
        recentTerminalDelivered_.erase(recentTerminalDelivered_.begin());
    }
    DeliveredTerminalKey key;
    key.poleId    = notice.poleId;
    key.commandId = notice.commandId;
    key.seq       = notice.seq;
    key.type      = notice.type;
    recentTerminalDelivered_.push_back(key);
}

void TelegramDispatchController::enqueueActionReply(const OutboundActionNotice& reply) {
    if (p1Queue_.size() >= kMaxP1Capacity) {
        ++droppedCount_;
        return;
    }
    p1Queue_.push_back(reply);
}

size_t TelegramDispatchController::cancelRouteTimeoutsForPole(uint64_t poleId, uint32_t confirmedEpoch) {
    size_t removed = 0;
    for (size_t i = 0; i < meshQueue_.size();) {
        if (meshQueue_[i].notice.type == MeshNoticeType::ROUTE_ASSIGN_RESULT &&
            meshQueue_[i].notice.poleId == poleId &&
            isRouteAssignFailureStatus(meshQueue_[i].notice.routeAssignStatus) &&
            (confirmedEpoch == 0 || meshQueue_[i].notice.seq == 0 || meshQueue_[i].notice.seq <= confirmedEpoch)) {
            meshQueue_.erase(meshQueue_.begin() + static_cast<ptrdiff_t>(i));
            ++removed;
            ++cancelledCount_;
        } else {
            ++i;
        }
    }
    return removed;
}

bool TelegramDispatchController::enqueueMeshNoticeChecked(const MeshAdminNotice& notice, uint32_t nowMs) {
    if (notice.type == MeshNoticeType::NONE) {
        return false;
    }

    if (isTerminalCmdNoticeType(notice.type)) {
        if (wasTerminalCmdAlreadyDelivered(notice)) {
            ++coalescedCount_;
            return true;
        }
        if (notice.commandId != 0) {
            for (auto& existing : terminalCmdQueue_) {
                if (existing.notice.poleId == notice.poleId &&
                    existing.notice.commandId == notice.commandId &&
                    existing.notice.seq == notice.seq) {
                    if (existing.notice.type == MeshNoticeType::CMD_TIMEOUT_RESULT &&
                        notice.type == MeshNoticeType::CMD_ACK_RESULT) {
                        existing.notice        = notice;
                        existing.priority      = NoticePriority::PRIORITY_1_IMMEDIATE;
                        existing.nextAttemptMs = nowMs;
                        existing.attempts      = 0;
                    }
                    ++coalescedCount_;
                    return true;
                }
            }
        }
        if (terminalCmdQueue_.size() >= kMaxTerminalCmdCapacity) {
            ++droppedCount_;
            return false;
        }
        QueuedMeshItem item{};
        item.notice = notice;
        if (item.notice.enqueuedAtMs == 0) {
            item.notice.enqueuedAtMs = nowMs;
        }
        item.priority      = NoticePriority::PRIORITY_1_IMMEDIATE;
        item.nextAttemptMs = nowMs;
        item.attempts      = 0;
        terminalCmdQueue_.push_back(item);
        return true;
    }

    if (notice.type == MeshNoticeType::ROUTE_ASSIGN_RESULT &&
        notice.routeAssignStatus == RouteAssignStatus::DESTINATION_CONFIRMED) {
        cancelRouteTimeoutsForPole(notice.poleId, notice.seq);
    }

    if (isCoalesceableNoticeType(notice.type)) {
        for (auto& existing : meshQueue_) {
            if (existing.notice.type == notice.type && existing.notice.poleId == notice.poleId) {
                if (notice.type == MeshNoticeType::ROUTE_ASSIGN_RESULT &&
                    existing.notice.seq != 0 && notice.seq != 0 && notice.seq < existing.notice.seq) {
                    ++coalescedCount_;
                    return true;
                }
                existing.notice        = notice;
                existing.nextAttemptMs = nowMs;
                ++coalescedCount_;
                return true;
            }
        }
    }

    const NoticePriority prio = classifyMeshNoticePriority(notice.type);
    if (meshQueue_.size() >= kMaxP2P3Capacity) {
        bool evicted = false;
        // Prefer evicting Priority 3 background notices before touching Priority 2 alerts
        for (size_t i = 0; i < meshQueue_.size(); ++i) {
            if (meshQueue_[i].priority == NoticePriority::PRIORITY_3_BACKGROUND) {
                meshQueue_.erase(meshQueue_.begin() + static_cast<ptrdiff_t>(i));
                ++droppedCount_;
                evicted = true;
                break;
            }
        }
        if (!evicted && prio == NoticePriority::PRIORITY_2_IMPORTANT) {
            for (size_t i = 0; i < meshQueue_.size(); ++i) {
                if (meshQueue_[i].notice.type != MeshNoticeType::NEW_PENDING_POLE &&
                    meshQueue_[i].notice.type != MeshNoticeType::REDETECTED_DELETED_POLE) {
                    meshQueue_.erase(meshQueue_.begin() + static_cast<ptrdiff_t>(i));
                    ++droppedCount_;
                    evicted = true;
                    break;
                }
            }
        }
        if (!evicted) {
            ++droppedCount_;
            return false;
        }
    }

    QueuedMeshItem item{};
    item.notice = notice;
    if (item.notice.enqueuedAtMs == 0) {
        item.notice.enqueuedAtMs = nowMs;
    }
    item.priority      = prio;
    item.nextAttemptMs = nowMs;
    item.attempts      = 0;
    meshQueue_.push_back(item);
    return true;
}

void TelegramDispatchController::enqueueMeshNotice(const MeshAdminNotice& notice, uint32_t nowMs) {
    (void)enqueueMeshNoticeChecked(notice, nowMs);
}

bool TelegramDispatchController::popNextPriority1(uint32_t nowMs, OutboundActionNotice& outReply) {
    for (size_t i = 0; i < p1Queue_.size(); ++i) {
        if (p1Queue_[i].nextTryMs == 0 || static_cast<int32_t>(nowMs - p1Queue_[i].nextTryMs) >= 0) {
            outReply = p1Queue_[i];
            p1Queue_.erase(p1Queue_.begin() + static_cast<ptrdiff_t>(i));
            return true;
        }
    }
    return false;
}

void TelegramDispatchController::requeuePriority1Failure(const OutboundActionNotice& reply,
                                                         uint32_t nowMs,
                                                         uint8_t maxRetries) {
    ++deliveryFailCount_;
    if (reply.attempts + 1 >= maxRetries) {
        ++droppedCount_;
        return;
    }
    if (p1Queue_.size() >= kMaxP1Capacity) {
        ++droppedCount_;
        return;
    }
    OutboundActionNotice r = reply;
    ++r.attempts;
    r.nextTryMs = nowMs + 2000UL;
    p1Queue_.insert(p1Queue_.begin(), r);
}

bool TelegramDispatchController::popNextTerminalCommandResult(uint32_t nowMs, QueuedMeshItem& outItem) {
    for (size_t i = 0; i < terminalCmdQueue_.size(); ++i) {
        if (static_cast<int32_t>(nowMs - terminalCmdQueue_[i].nextAttemptMs) >= 0) {
            outItem = terminalCmdQueue_[i];
            terminalCmdQueue_.erase(terminalCmdQueue_.begin() + static_cast<ptrdiff_t>(i));
            return true;
        }
    }
    return false;
}

bool TelegramDispatchController::popNextDueMeshNotice(NoticePriority targetPriority,
                                                      uint32_t nowMs,
                                                      QueuedMeshItem& outItem) {
    if (targetPriority == NoticePriority::PRIORITY_1_IMMEDIATE) {
        return popNextTerminalCommandResult(nowMs, outItem);
    }
    for (size_t i = 0; i < meshQueue_.size(); ++i) {
        if (meshQueue_[i].priority == targetPriority &&
            static_cast<int32_t>(nowMs - meshQueue_[i].nextAttemptMs) >= 0) {
            outItem = meshQueue_[i];
            meshQueue_.erase(meshQueue_.begin() + static_cast<ptrdiff_t>(i));
            return true;
        }
    }
    return false;
}

void TelegramDispatchController::recordNoticeDelivered(uint32_t enqueuedAtMs, uint32_t deliveredAtMs) {
    ++deliveredCount_;
    if (enqueuedAtMs != 0 && deliveredAtMs >= enqueuedAtMs) {
        lastLatencyMs_ = deliveredAtMs - enqueuedAtMs;
        if (lastLatencyMs_ > maxLatencyMs_) {
            maxLatencyMs_ = lastLatencyMs_;
        }
    }
}

void TelegramDispatchController::reportMeshNoticeOutcome(const QueuedMeshItem& item,
                                                         bool ok,
                                                         uint32_t sentAtMs,
                                                         uint8_t maxNonCriticalRetries) {
    if (isTerminalCmdNoticeType(item.notice.type)) {
        if (ok) {
            recordNoticeDelivered(item.notice.enqueuedAtMs, sentAtMs);
            recordTerminalCmdDelivered(item.notice);
            return;
        }
        ++deliveryFailCount_;
        if (item.attempts + 1 >= maxNonCriticalRetries) {
            ++droppedCount_;
            return;
        }
        QueuedMeshItem retry = item;
        if (retry.attempts < 250) {
            ++retry.attempts;
        }
        retry.priority      = NoticePriority::PRIORITY_1_IMMEDIATE;
        retry.nextAttemptMs = sentAtMs + terminalCmdRetryBackoffMs(retry.attempts);
        if (terminalCmdQueue_.size() < kMaxTerminalCmdCapacity) {
            if (retry.notice.commandId != 0) {
                for (const auto& existing : terminalCmdQueue_) {
                    if (existing.notice.poleId == retry.notice.poleId &&
                        existing.notice.commandId == retry.notice.commandId &&
                        existing.notice.seq == retry.notice.seq &&
                        existing.notice.type == retry.notice.type) {
                        return;
                    }
                }
            }
            terminalCmdQueue_.push_back(retry);
        } else {
            ++droppedCount_;
        }
        return;
    }

    if (ok) {
        recordNoticeDelivered(item.notice.enqueuedAtMs, sentAtMs);
        return;
    }
    ++deliveryFailCount_;
    const bool keepIndefinitely =
        (item.notice.type == MeshNoticeType::NEW_PENDING_POLE ||
         item.notice.type == MeshNoticeType::REDETECTED_DELETED_POLE);
    if (!keepIndefinitely && item.attempts + 1 >= maxNonCriticalRetries) {
        ++droppedCount_;
        return;
    }
    QueuedMeshItem retry = item;
    if (retry.attempts < 250) {
        ++retry.attempts;
    }
    retry.nextAttemptMs = sentAtMs + retryBackoffMs(retry.attempts);

    if (meshQueue_.size() < kMaxP2P3Capacity) {
        meshQueue_.push_back(retry);
    } else if (retry.priority == NoticePriority::PRIORITY_2_IMPORTANT) {
        // Evict oldest Priority 3 notice so P2 retry is not lost under P3 load
        bool evictedP3 = false;
        for (size_t i = 0; i < meshQueue_.size(); ++i) {
            if (meshQueue_[i].priority == NoticePriority::PRIORITY_3_BACKGROUND) {
                meshQueue_.erase(meshQueue_.begin() + static_cast<ptrdiff_t>(i));
                ++droppedCount_;
                evictedP3 = true;
                break;
            }
        }
        if (evictedP3) {
            meshQueue_.push_back(retry);
        } else {
            ++droppedCount_;
        }
    } else {
        ++droppedCount_;
    }
}

void TelegramDispatchController::clear() {
    p1Queue_.clear();
    terminalCmdQueue_.clear();
    meshQueue_.clear();
    recentTerminalDelivered_.clear();
    droppedCount_      = 0;
    coalescedCount_    = 0;
    cancelledCount_    = 0;
    deliveryFailCount_ = 0;
    deliveredCount_    = 0;
    lastLatencyMs_     = 0;
    maxLatencyMs_      = 0;
}

size_t TelegramDispatchController::p2Depth() const {
    size_t c = 0;
    for (const auto& item : meshQueue_) {
        if (item.priority == NoticePriority::PRIORITY_2_IMPORTANT) {
            ++c;
        }
    }
    return c;
}

size_t TelegramDispatchController::p3Depth() const {
    size_t c = 0;
    for (const auto& item : meshQueue_) {
        if (item.priority == NoticePriority::PRIORITY_3_BACKGROUND) {
            ++c;
        }
    }
    return c;
}

void GatewayRxPipelineStats::recordRejection(const char* reason, uint32_t nowMs) {
    std::snprintf(lastRejectionReason,
                  sizeof(lastRejectionReason),
                  "%s",
                  (reason && reason[0] != '\0') ? reason : "UNKNOWN");
    lastRejectionMs = nowMs;
}

GatewayRawDecodeOutcome decodeAndValidateGatewayFrame(const uint8_t* frame,
                                                      size_t len,
                                                      int16_t rxRssi,
                                                      float rxSnrDb,
                                                      uint32_t nowMs,
                                                      mesh::PacketDeduplicator& dedup,
                                                      GatewayRxPipelineStats& stats,
                                                      mesh::MeshPacket& outPkt) {
    ++stats.rawRxPacketCount;
    stats.rawRxByteCount += static_cast<uint32_t>(len);
    stats.lastRxRssi  = rxRssi;
    stats.lastRxSnrDb = rxSnrDb;

    mesh::PacketDecodeDetail detail{};
    if (!mesh::decodePacketDetailed(frame, len, outPkt, &detail)) {
        ++stats.packetDecodeFailCount;
        switch (detail.status) {
            case mesh::PacketDecodeStatus::WRONG_PROTOCOL_VERSION:
                ++stats.wrongProtocolVersionCount;
                stats.recordRejection("WRONG_PROTOCOL_VERSION", nowMs);
                break;
            case mesh::PacketDecodeStatus::INVALID_MAGIC:
                ++stats.invalidMagicCount;
                stats.recordRejection("INVALID_MAGIC", nowMs);
                break;
            case mesh::PacketDecodeStatus::CRC16_FAIL:
                ++stats.decodeCrc16FailCount;
                stats.recordRejection("PACKET_CRC16_FAIL", nowMs);
                break;
            case mesh::PacketDecodeStatus::NULL_OR_ZERO_LEN:
            case mesh::PacketDecodeStatus::TOO_SHORT:
            case mesh::PacketDecodeStatus::TOO_LONG:
            case mesh::PacketDecodeStatus::WRONG_PAYLOAD_LEN:
            default:
                ++stats.invalidPacketLenCount;
                stats.recordRejection(mesh::packetDecodeStatusToString(detail.status), nowMs);
                break;
        }
        return GatewayRawDecodeOutcome::DECODE_FAILED;
    }

    ++stats.packetDecodeOkCount;
    stats.hasLastRxMsg  = true;
    stats.lastRxMsgType = static_cast<uint8_t>(outPkt.msgType);

    if (outPkt.msgType == mesh::MeshMsgType::GATEWAY_BEACON ||
        outPkt.msgType == mesh::MeshMsgType::POLE_BEACON) {
        return GatewayRawDecodeOutcome::PROTOCOL_REJECTED;
    }

    if (outPkt.originId == 0 || outPkt.originId == mesh::kBroadcastNodeId) {
        ++stats.protocolRejectionCount;
        if (outPkt.msgType == mesh::MeshMsgType::DISCOVERY_REPORT) {
            ++stats.discoveryRejectedCount;
        }
        stats.recordRejection("INVALID_ORIGIN_ID", nowMs);
        return GatewayRawDecodeOutcome::PROTOCOL_REJECTED;
    }

    if (outPkt.nextHopId != mesh::kGatewayNodeId &&
        outPkt.nextHopId != mesh::kBroadcastNodeId) {
        ++stats.protocolRejectionCount;
        if (outPkt.msgType == mesh::MeshMsgType::DISCOVERY_REPORT) {
            ++stats.discoveryRejectedCount;
        }
        stats.recordRejection("NEXT_HOP_NOT_GATEWAY", nowMs);
        return GatewayRawDecodeOutcome::PROTOCOL_REJECTED;
    }

    if (outPkt.hopCount > outPkt.maxHops || outPkt.maxHops == 0) {
        ++stats.protocolRejectionCount;
        if (outPkt.msgType == mesh::MeshMsgType::DISCOVERY_REPORT) {
            ++stats.discoveryRejectedCount;
        }
        stats.recordRejection("INVALID_HOP_BOUNDS", nowMs);
        return GatewayRawDecodeOutcome::PROTOCOL_REJECTED;
    }

    if (dedup.seenAndRecord(outPkt.originId, outPkt.packetId)) {
        ++stats.duplicatePacketCount;
        return GatewayRawDecodeOutcome::DUPLICATE_DROPPED;
    }

    return GatewayRawDecodeOutcome::DECODE_OK;
}

bool processGatewayDiscoveryReport(const mesh::MeshPacket& pkt,
                                   int16_t rxRssi,
                                   float rxSnrDb,
                                   uint32_t nowMs,
                                   PoleRegistry& registry,
                                   GatewayRxPipelineStats& stats,
                                   mesh::DiscoveryReportPayload& outReport,
                                   DiscoveryOutcome& outOutcome,
                                   bool persistOk) {
    outOutcome = DiscoveryOutcome::IGNORED_INVALID;
    if (pkt.msgType != mesh::MeshMsgType::DISCOVERY_REPORT) {
        return false;
    }
    if (pkt.finalDestId != mesh::kGatewayNodeId) {
        ++stats.protocolRejectionCount;
        ++stats.discoveryRejectedCount;
        stats.recordRejection("DISCOVERY_WRONG_DEST", nowMs);
        return false;
    }
    if (!mesh::decodeDiscoveryReport(pkt.payload, pkt.payloadLen, outReport)) {
        ++stats.discoveryRejectedCount;
        stats.recordRejection("DISCOVERY_PAYLOAD_DECODE_FAIL", nowMs);
        return false;
    }
    if (outReport.poleId != pkt.originId || outReport.poleId <= mesh::kGatewayNodeId) {
        ++stats.protocolRejectionCount;
        ++stats.discoveryRejectedCount;
        stats.recordRejection("DISCOVERY_ORIGIN_MISMATCH", nowMs);
        return false;
    }

    ++stats.discoveryRxCount;
    stats.hasLastDiscovery    = true;
    stats.lastDiscoveryPoleId = outReport.poleId;
    stats.lastDiscoveryRssi   = rxRssi;
    stats.lastDiscoverySnrDb  = rxSnrDb;
    stats.lastDiscoveryMs     = nowMs;

    if (outReport.hopCount == 1 && outReport.selectedParentId == mesh::kGatewayNodeId) {
        outReport.parentRssi = rxRssi;
        long snrScaled = static_cast<long>(rxSnrDb * 4.0f);
        if (snrScaled < -128L) snrScaled = -128L;
        if (snrScaled > 127L) snrScaled = 127L;
        outReport.parentSnrX4 = static_cast<int8_t>(snrScaled);
    }

    outOutcome = registry.onDiscoveryReport(outReport, nowMs);
    if (outOutcome == DiscoveryOutcome::IGNORED_INVALID) {
        ++stats.discoveryRejectedCount;
        ++stats.registryUpdateFailCount;
        stats.recordRejection("REGISTRY_IGNORED_INVALID", nowMs);
        return false;
    }

    switch (outOutcome) {
        case DiscoveryOutcome::NEW_PENDING:        ++stats.discoveryNewPendingCount; break;
        case DiscoveryOutcome::UPDATED_PENDING:    ++stats.discoveryUpdatedPendingCount; break;
        case DiscoveryOutcome::UPDATED_ACTIVE:     ++stats.discoveryUpdatedActiveCount; break;
        case DiscoveryOutcome::REDETECTED_DELETED: ++stats.discoveryRedetectedDeletedCount; break;
        default: break;
    }

    ++stats.discoveryAcceptedCount;
    if (persistOk) {
        ++stats.registryUpdateOkCount;
    } else {
        ++stats.registryUpdateFailCount;
        stats.recordRejection("REGISTRY_PERSIST_FAILED", nowMs);
    }
    return true;
}

} // namespace mscb
