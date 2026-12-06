#include "pole_ota_receiver.h"

#include <cstring>

#if !defined(MSCB_NATIVE_TEST)
#include <Update.h>
#endif

namespace mscb {
namespace pole {

#if defined(MSCB_NATIVE_TEST)
bool MemoryFlashWriter::begin(size_t totalBytes) {
    buffer_.clear();
    buffer_.reserve(totalBytes);
    expectedSize_ = totalBytes;
    committed_ = false;
    aborted_ = false;
    return true;
}

bool MemoryFlashWriter::writeChunk(const uint8_t* data, size_t len) {
    if (!data || len == 0 || buffer_.size() + len > expectedSize_) {
        return false;
    }
    buffer_.insert(buffer_.end(), data, data + len);
    return true;
}

bool MemoryFlashWriter::endCommit() {
    if (buffer_.size() != expectedSize_) {
        return false;
    }
    committed_ = true;
    return true;
}

void MemoryFlashWriter::abort() {
    buffer_.clear();
    committed_ = false;
    aborted_ = true;
}
#else
bool Esp32UpdateFlashWriter::begin(size_t totalBytes) {
    active_ = Update.begin(totalBytes, U_FLASH);
    return active_;
}

bool Esp32UpdateFlashWriter::writeChunk(const uint8_t* data, size_t len) {
    if (!active_ || !data || len == 0) return false;
    return Update.write(const_cast<uint8_t*>(data), len) == len;
}

bool Esp32UpdateFlashWriter::endCommit() {
    if (!active_) return false;
    const bool ok = Update.end(false);
    active_ = false;
    return ok;
}

void Esp32UpdateFlashWriter::abort() {
    if (active_) {
        Update.abort();
        active_ = false;
    }
}
#endif

PoleOtaReceiver::PoleOtaReceiver() {
    writer_ = &defaultWriter_;
}

void PoleOtaReceiver::setFlashWriter(IPoleFlashWriter* writer) {
    writer_ = writer ? writer : &defaultWriter_;
}

void PoleOtaReceiver::resetSession() {
    if (active_ && writer_) {
        writer_->abort();
    }
    active_ = false;
    meta_ = ota::OtaMetaPlain{};
    tracker_.reset();
    hasher_.reset();
    expectedNextChunk_ = 0;
    bytesWritten_ = 0;
    headerCollected_ = 0;
    for (size_t i = 0; i < kReorderBufferSlots; ++i) {
        reorderSlots_[i].occupied = false;
    }
    for (size_t i = 0; i < kRecentHistorySlots; ++i) {
        recentHistory_[i].valid = false;
    }
    recentHistoryCursor_ = 0;
}

void PoleOtaReceiver::recordCommittedChunk(uint16_t chunkIdx, uint8_t dataLen, uint16_t crc16) {
    recentHistory_[recentHistoryCursor_].valid      = true;
    recentHistory_[recentHistoryCursor_].chunkIndex = chunkIdx;
    recentHistory_[recentHistoryCursor_].dataLen    = dataLen;
    recentHistory_[recentHistoryCursor_].crc16      = crc16;
    recentHistoryCursor_ = (recentHistoryCursor_ + 1) % kRecentHistorySlots;
}

bool PoleOtaReceiver::checkCommittedConflict(uint16_t chunkIdx, uint8_t dataLen, uint16_t crc16) const {
    for (size_t i = 0; i < kRecentHistorySlots; ++i) {
        const auto& rec = recentHistory_[i];
        if (rec.valid && rec.chunkIndex == chunkIdx) {
            return (rec.dataLen != dataLen) || (rec.crc16 != crc16);
        }
    }
    return false;
}

bool PoleOtaReceiver::commitSequentialChunk(uint64_t selfId,
                                            uint16_t chunkIndex,
                                            const uint8_t* data,
                                            uint8_t dataLen,
                                            uint16_t crc16,
                                            OtaReceiverStepResult& outErrRes) {
    if (bytesWritten_ + dataLen > meta_.totalBytes) {
        const uint32_t sid = meta_.sessionId;
        resetSession();
        outErrRes.sendStatus        = true;
        outErrRes.status.poleId     = selfId;
        outErrRes.status.sessionId  = sid;
        outErrRes.status.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::FAILED_BAD_IMAGE);
        return false;
    }

    // Collect and validate the 24-byte ESP32 image header as early as possible
    if (headerCollected_ < sizeof(firstHeader_)) {
        const size_t need = sizeof(firstHeader_) - headerCollected_;
        const size_t copyN = (dataLen < need) ? dataLen : need;
        std::memcpy(firstHeader_ + headerCollected_, data, copyN);
        headerCollected_ += copyN;

        if (headerCollected_ == sizeof(firstHeader_)) {
            std::string hdrErr;
            if (!ota::validateEspFirmwareHeader(firstHeader_, sizeof(firstHeader_),
                                                ota::OtaTargetChip::ESP32_POLE, hdrErr)) {
                const uint32_t sid = meta_.sessionId;
                resetSession();
                outErrRes.sendStatus        = true;
                outErrRes.status.poleId     = selfId;
                outErrRes.status.sessionId  = sid;
                outErrRes.status.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::FAILED_BAD_IMAGE);
                return false;
            }
        }
    }

    if (!writer_->writeChunk(data, dataLen)) {
        const uint32_t sid = meta_.sessionId;
        resetSession();
        outErrRes.sendStatus        = true;
        outErrRes.status.poleId     = selfId;
        outErrRes.status.sessionId  = sid;
        outErrRes.status.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::FAILED_FLASH_WRITE);
        return false;
    }

    const uint16_t actualCrc = (crc16 != 0) ? crc16 : mesh::computeCrc16Ccitt(data, dataLen);
    hasher_.update(data, dataLen);
    tracker_.markChunkReceived(chunkIndex);
    recordCommittedChunk(chunkIndex, dataLen, actualCrc);
    bytesWritten_ += dataLen;
    ++expectedNextChunk_;
    return true;
}

OtaReceiverStepResult PoleOtaReceiver::onMeta(uint64_t selfId, const ota::OtaMetaPlain& meta) {
    OtaReceiverStepResult res;
    res.sendStatus = true;
    res.status.poleId    = selfId;
    res.status.sessionId = meta.sessionId;

    if (meta.targetPoleId != selfId) {
        res.status.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::REJECTED_TARGET);
        return res;
    }

    // If this session already committed flash and is awaiting reboot/ACK, re-emit READY_TO_REBOOT
    if (completedSessionId_ != 0 && completedSessionId_ == meta.sessionId) {
        res.status.statusCode     = static_cast<uint8_t>(ota::OtaPoleStatusCode::READY_TO_REBOOT);
        res.status.receivedChunks = completedTotalChunks_;
        res.status.totalChunks    = completedTotalChunks_;
        return res;
    }

    if (active_ && meta_.sessionId == meta.sessionId) {
        if (meta_.totalBytes == meta.totalBytes &&
            meta_.totalChunks == meta.totalChunks &&
            meta_.chunkSize == meta.chunkSize &&
            std::memcmp(meta_.sha256, meta.sha256, ota::kSha256Bytes) == 0) {
            // Idempotent metadata retry: report current next missing chunk
            res.status.statusCode       = static_cast<uint8_t>(ota::OtaPoleStatusCode::META_ACK);
            res.status.nextMissingChunk = expectedNextChunk_;
            res.status.receivedChunks   = tracker_.receivedCount();
            res.status.totalChunks      = tracker_.totalChunks();
            return res;
        }
        resetSession();
        res.status.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::FAILED_BAD_IMAGE);
        return res;
    }

    resetSession();
    completedSessionId_ = 0;

    if (!tracker_.init(meta.sessionId, meta.totalBytes, meta.totalChunks, meta.chunkSize) ||
        meta.chunkSize != ota::kOtaChunkBytes) {
        res.status.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::FAILED_BAD_IMAGE);
        return res;
    }

    if (!writer_->begin(meta.totalBytes)) {
        res.status.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::FAILED_FLASH_WRITE);
        return res;
    }

    active_ = true;
    meta_   = meta;
    hasher_.reset();
    expectedNextChunk_ = 0;
    bytesWritten_      = 0;
    headerCollected_   = 0;

    res.status.statusCode       = static_cast<uint8_t>(ota::OtaPoleStatusCode::META_ACK);
    res.status.nextMissingChunk = 0;
    res.status.receivedChunks   = 0;
    res.status.totalChunks      = meta.totalChunks;
    return res;
}

OtaReceiverStepResult PoleOtaReceiver::onChunk(uint64_t selfId, const ota::OtaChunkWire& chunk) {
    OtaReceiverStepResult res;

    // Duplicate chunk arriving after final image commit (e.g. lost READY_TO_REBOOT)
    if (!active_ && completedSessionId_ != 0 && chunk.sessionId == completedSessionId_) {
        if (chunk.chunkIndex == completedFinalChunkIdx_) {
            const uint16_t incomingCrc = (chunk.chunkCrc16 != 0)
                ? chunk.chunkCrc16
                : mesh::computeCrc16Ccitt(chunk.data, chunk.dataLen);
            if (chunk.dataLen != completedFinalChunkLen_ || incomingCrc != completedFinalChunkCrc_) {
                ++conflictRejectCount_;
                return res;
            }
        }
        if (chunk.chunkIndex < completedTotalChunks_) {
            res.sendStatus            = true;
            res.status.poleId         = selfId;
            res.status.sessionId      = completedSessionId_;
            res.status.statusCode     = static_cast<uint8_t>(ota::OtaPoleStatusCode::READY_TO_REBOOT);
            res.status.receivedChunks = completedTotalChunks_;
            res.status.totalChunks    = completedTotalChunks_;
        }
        return res;
    }

    if (!active_ || chunk.sessionId != meta_.sessionId) {
        return res;
    }

    // Validate chunk index and expected length for non-final vs final chunk
    if (chunk.chunkIndex >= meta_.totalChunks || chunk.dataLen == 0) {
        const uint32_t sid = meta_.sessionId;
        resetSession();
        res.sendStatus        = true;
        res.status.poleId     = selfId;
        res.status.sessionId  = sid;
        res.status.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::FAILED_BAD_IMAGE);
        return res;
    }

    const uint32_t offset = static_cast<uint32_t>(chunk.chunkIndex) * meta_.chunkSize;
    const uint32_t rem    = (offset < meta_.totalBytes) ? (meta_.totalBytes - offset) : 0;
    const uint8_t  expectedLen = static_cast<uint8_t>(rem < meta_.chunkSize ? rem : meta_.chunkSize);
    if (chunk.dataLen != expectedLen) {
        const uint32_t sid = meta_.sessionId;
        resetSession();
        res.sendStatus        = true;
        res.status.poleId     = selfId;
        res.status.sessionId  = sid;
        res.status.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::FAILED_BAD_IMAGE);
        return res;
    }

    const uint16_t incomingCrc = (chunk.chunkCrc16 != 0)
        ? chunk.chunkCrc16
        : mesh::computeCrc16Ccitt(chunk.data, chunk.dataLen);

    // Duplicate of an already-written chunk -> detect conflict or re-ACK cumulatively
    if (chunk.chunkIndex < expectedNextChunk_) {
        if (checkCommittedConflict(chunk.chunkIndex, chunk.dataLen, incomingCrc)) {
            ++conflictRejectCount_;
            const uint32_t sid = meta_.sessionId;
            resetSession();
            res.sendStatus        = true;
            res.status.poleId     = selfId;
            res.status.sessionId  = sid;
            res.status.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::FAILED_BAD_IMAGE);
            return res;
        }
        res.sendStatus               = true;
        res.status.poleId            = selfId;
        res.status.sessionId         = meta_.sessionId;
        res.status.statusCode        = static_cast<uint8_t>(ota::OtaPoleStatusCode::CHUNK_ACK);
        res.status.nextMissingChunk  = expectedNextChunk_;
        res.status.receivedChunks    = tracker_.receivedCount();
        res.status.totalChunks       = meta_.totalChunks;
        return res;
    }

    // Out-of-order arrival: buffer within bounded RAM reorder window & request expectedNextChunk_
    if (chunk.chunkIndex > expectedNextChunk_) {
        if (chunk.chunkIndex < static_cast<uint32_t>(expectedNextChunk_) + kReorderBufferSlots) {
            int freeSlot = -1;
            bool alreadyBuffered = false;
            for (size_t i = 0; i < kReorderBufferSlots; ++i) {
                if (reorderSlots_[i].occupied && reorderSlots_[i].chunkIndex == chunk.chunkIndex) {
                    alreadyBuffered = true;
                    if (reorderSlots_[i].dataLen != chunk.dataLen ||
                        reorderSlots_[i].crc16 != incomingCrc ||
                        std::memcmp(reorderSlots_[i].data, chunk.data, chunk.dataLen) != 0) {
                        ++conflictRejectCount_;
                        const uint32_t sid = meta_.sessionId;
                        resetSession();
                        res.sendStatus        = true;
                        res.status.poleId     = selfId;
                        res.status.sessionId  = sid;
                        res.status.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::FAILED_BAD_IMAGE);
                        return res;
                    }
                    break;
                }
                if (!reorderSlots_[i].occupied && freeSlot < 0) {
                    freeSlot = static_cast<int>(i);
                }
            }
            if (!alreadyBuffered && freeSlot >= 0) {
                ReorderSlot& slot = reorderSlots_[freeSlot];
                slot.occupied   = true;
                slot.chunkIndex = chunk.chunkIndex;
                slot.dataLen    = chunk.dataLen;
                slot.crc16      = incomingCrc;
                std::memcpy(slot.data, chunk.data, chunk.dataLen);
            }
        }

        res.sendStatus               = true;
        res.status.poleId            = selfId;
        res.status.sessionId         = meta_.sessionId;
        res.status.statusCode        = static_cast<uint8_t>(ota::OtaPoleStatusCode::MISSING_CHUNK_REQ);
        res.status.nextMissingChunk  = expectedNextChunk_;
        res.status.receivedChunks    = tracker_.receivedCount();
        res.status.totalChunks       = meta_.totalChunks;
        return res;
    }

    // Exact expected sequential chunk (`chunk.chunkIndex == expectedNextChunk_`)
    uint16_t lastCommittedIdx = chunk.chunkIndex;
    uint8_t  lastCommittedLen = chunk.dataLen;
    uint16_t lastCommittedCrc = incomingCrc;

    if (!commitSequentialChunk(selfId, chunk.chunkIndex, chunk.data, chunk.dataLen, incomingCrc, res)) {
        return res;
    }

    // Drain any contiguous out-of-order buffered chunks in strict sequential order
    uint16_t drainedCount = 0;
    bool progressed = true;
    while (progressed) {
        progressed = false;
        for (size_t i = 0; i < kReorderBufferSlots; ++i) {
            if (reorderSlots_[i].occupied && reorderSlots_[i].chunkIndex == expectedNextChunk_) {
                ReorderSlot copy = reorderSlots_[i];
                reorderSlots_[i].occupied = false;
                if (!commitSequentialChunk(selfId, copy.chunkIndex, copy.data, copy.dataLen, copy.crc16, res)) {
                    return res;
                }
                lastCommittedIdx = copy.chunkIndex;
                lastCommittedLen = copy.dataLen;
                lastCommittedCrc = copy.crc16;
                ++drainedCount;
                progressed = true;
                break;
            }
        }
    }

    // Finalize and verify SHA-256 ONLY when all expected chunks & bytes have been written
    if (tracker_.isComplete()) {
        res.sendStatus            = true;
        res.status.poleId         = selfId;
        res.status.sessionId      = meta_.sessionId;
        res.status.receivedChunks = tracker_.receivedCount();
        res.status.totalChunks    = meta_.totalChunks;

        if (bytesWritten_ != meta_.totalBytes || headerCollected_ < sizeof(firstHeader_)) {
            resetSession();
            res.status.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::FAILED_BAD_IMAGE);
            return res;
        }

        uint8_t actualSha[ota::kSha256Bytes];
        hasher_.finish(actualSha);
        if (std::memcmp(actualSha, meta_.sha256, ota::kSha256Bytes) != 0) {
            resetSession();
            res.status.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::FAILED_HASH_MISMATCH);
            return res;
        }

        if (!writer_->endCommit()) {
            resetSession();
            res.status.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::FAILED_FLASH_WRITE);
            return res;
        }

        completedSessionId_     = meta_.sessionId;
        completedTotalChunks_   = meta_.totalChunks;
        completedFinalChunkIdx_ = lastCommittedIdx;
        completedFinalChunkLen_ = lastCommittedLen;
        completedFinalChunkCrc_ = lastCommittedCrc;

        active_ = false;
        res.status.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::READY_TO_REBOOT);
        res.rebootReady = true;
        return res;
    }

    if ((expectedNextChunk_ % kAckEveryNChunks == 0) || (drainedCount > 0)) {
        res.sendStatus               = true;
        res.status.poleId            = selfId;
        res.status.sessionId         = meta_.sessionId;
        res.status.statusCode        = static_cast<uint8_t>(ota::OtaPoleStatusCode::CHUNK_ACK);
        res.status.nextMissingChunk  = expectedNextChunk_;
        res.status.receivedChunks    = tracker_.receivedCount();
        res.status.totalChunks       = meta_.totalChunks;
    }

    return res;
}

} // namespace pole
} // namespace mscb
