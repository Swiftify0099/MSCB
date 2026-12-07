#include "gateway_reliability.h"

namespace mscb {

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

bool PendingRouteAssignQueue::enqueue(uint64_t poleId, uint32_t nowMs, uint32_t routeEpoch) {
    if (poleId == 0) {
        return false;
    }
    for (auto& e : entries_) {
        if (e.poleId == poleId) {
            e.queuedAtMs = nowMs;
            e.nextTryMs  = nowMs;
            e.attempts   = 0;
            if (routeEpoch != 0) {
                e.routeEpoch = routeEpoch;
            }
            return true;
        }
    }
    if (entries_.size() >= kMaxEntries) {
        ++totalDroppedCapacity_;
        lastFailureReason_ = "QUEUE_FULL";
        lastFailurePoleId_ = poleId;
        return false;
    }
    DeferredRouteAssignEntry e{};
    e.poleId     = poleId;
    e.routeEpoch = routeEpoch;
    e.queuedAtMs = nowMs;
    e.nextTryMs  = nowMs;
    e.attempts   = 0;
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
                                               uint32_t ackTimeoutMs) {
    if (poleId == 0) {
        return;
    }
    for (auto& e : awaitingAck_) {
        if (e.poleId == poleId) {
            e.routeEpoch    = routeEpoch;
            e.ackTimeouts   = priorAckTimeouts;
            e.ackDeadlineMs = nowMs + ackTimeoutMs;
            return;
        }
    }
    if (awaitingAck_.size() >= kMaxEntries) {
        awaitingAck_.erase(awaitingAck_.begin());
    }
    DeferredRouteAssignEntry ackEntry{};
    ackEntry.poleId        = poleId;
    ackEntry.routeEpoch    = routeEpoch;
    ackEntry.queuedAtMs    = nowMs;
    ackEntry.ackTimeouts   = priorAckTimeouts;
    ackEntry.ackDeadlineMs = nowMs + ackTimeoutMs;
    awaitingAck_.push_back(ackEntry);
}

bool PendingRouteAssignQueue::confirmAck(uint64_t poleId,
                                         uint32_t ackEpoch,
                                         DeferredRouteAssignEntry* outConfirmed) {
    for (size_t i = 0; i < awaitingAck_.size(); ++i) {
        if (awaitingAck_[i].poleId == poleId) {
            if (awaitingAck_[i].routeEpoch != 0 && ackEpoch != 0 && ackEpoch < awaitingAck_[i].routeEpoch) {
                return false;
            }
            if (outConfirmed) {
                *outConfirmed = awaitingAck_[i];
            }
            awaitingAck_.erase(awaitingAck_.begin() + static_cast<ptrdiff_t>(i));
            ++totalAckConfirmed_;
            return true;
        }
    }
    return false;
}

void PendingRouteAssignQueue::pollAckTimeouts(uint32_t nowMs,
                                              std::vector<DeferredRouteAssignEntry>& outRequeued,
                                              std::vector<DeferredRouteAssignEntry>& outTimedOut) {
    outRequeued.clear();
    outTimedOut.clear();
    for (size_t i = 0; i < awaitingAck_.size();) {
        if (static_cast<int32_t>(nowMs - awaitingAck_[i].ackDeadlineMs) >= 0) {
            DeferredRouteAssignEntry expired = awaitingAck_[i];
            awaitingAck_.erase(awaitingAck_.begin() + static_cast<ptrdiff_t>(i));
            ++totalAckTimeouts_;
            lastFailurePoleId_ = expired.poleId;
            if (expired.ackTimeouts + 1 < kMaxAckTimeouts && entries_.size() < kMaxEntries) {
                DeferredRouteAssignEntry retry = expired;
                retry.attempts    = 0;
                retry.ackTimeouts = static_cast<uint8_t>(expired.ackTimeouts + 1);
                retry.nextTryMs   = nowMs;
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
    totalAckTimeouts_       = 0;
    lastFailureReason_      = "NONE";
    lastFailurePoleId_      = 0;
}

} // namespace mscb
