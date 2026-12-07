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

bool PendingRouteAssignQueue::enqueue(uint64_t poleId, uint32_t nowMs) {
    if (poleId == 0) {
        return false;
    }
    for (auto& e : entries_) {
        if (e.poleId == poleId) {
            e.queuedAtMs = nowMs;
            e.nextTryMs  = nowMs;
            e.attempts   = 0;
            return true;
        }
    }
    if (entries_.size() >= kMaxEntries) {
        return false;
    }
    DeferredRouteAssignEntry e{};
    e.poleId     = poleId;
    e.queuedAtMs = nowMs;
    e.nextTryMs  = nowMs;
    e.attempts   = 0;
    entries_.push_back(e);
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
        return;
    }
    if (entries_.size() >= kMaxEntries) {
        return;
    }
    DeferredRouteAssignEntry retry = entry;
    ++retry.attempts;
    retry.nextTryMs = nowMs + kRetryGapMs;
    entries_.push_back(retry);
}

void PendingRouteAssignQueue::remove(uint64_t poleId) {
    for (size_t i = 0; i < entries_.size();) {
        if (entries_[i].poleId == poleId) {
            entries_.erase(entries_.begin() + static_cast<ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
}

void PendingRouteAssignQueue::clear() {
    entries_.clear();
}

} // namespace mscb
