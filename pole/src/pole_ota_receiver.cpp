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
    missingAlertedForIdx_ = false;
    missingAlertedIdx_ = 0;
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

    if (active_ && meta_.sessionId == meta.sessionId) {
        // Idempotent metadata retry: report current next missing chunk
        res.status.statusCode       = static_cast<uint8_t>(ota::OtaPoleStatusCode::META_ACK);
        res.status.nextMissingChunk = expectedNextChunk_;
        res.status.receivedChunks   = tracker_.receivedCount();
        res.status.totalChunks      = tracker_.totalChunks();
        return res;
    }

    resetSession();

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
    if (!active_ || chunk.sessionId != meta_.sessionId) {
        return res;
    }

    // Duplicate of an already-written chunk -> ignore silently
    if (chunk.chunkIndex < expectedNextChunk_) {
        return res;
    }

    // Out-of-order arrival means `expectedNextChunk_` was missed over LoRa!
    if (chunk.chunkIndex > expectedNextChunk_) {
        if (!missingAlertedForIdx_ || missingAlertedIdx_ != expectedNextChunk_) {
            missingAlertedForIdx_ = true;
            missingAlertedIdx_    = expectedNextChunk_;
            res.sendStatus               = true;
            res.status.poleId            = selfId;
            res.status.sessionId         = meta_.sessionId;
            res.status.statusCode        = static_cast<uint8_t>(ota::OtaPoleStatusCode::MISSING_CHUNK_REQ);
            res.status.nextMissingChunk  = expectedNextChunk_;
            res.status.receivedChunks    = tracker_.receivedCount();
            res.status.totalChunks       = meta_.totalChunks;
        }
        return res;
    }

    // Exact expected sequential chunk (`chunk.chunkIndex == expectedNextChunk_`)
    missingAlertedForIdx_ = false;

    if (bytesWritten_ + chunk.dataLen > meta_.totalBytes) {
        resetSession();
        res.sendStatus        = true;
        res.status.poleId     = selfId;
        res.status.sessionId  = chunk.sessionId;
        res.status.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::FAILED_BAD_IMAGE);
        return res;
    }

    // Collect and validate the 24-byte ESP32 image header as early as possible
    if (headerCollected_ < sizeof(firstHeader_)) {
        const size_t need = sizeof(firstHeader_) - headerCollected_;
        const size_t copyN = (chunk.dataLen < need) ? chunk.dataLen : need;
        std::memcpy(firstHeader_ + headerCollected_, chunk.data, copyN);
        headerCollected_ += copyN;

        if (headerCollected_ == sizeof(firstHeader_)) {
            std::string hdrErr;
            if (!ota::validateEspFirmwareHeader(firstHeader_, sizeof(firstHeader_),
                                                ota::OtaTargetChip::ESP32_POLE, hdrErr)) {
                const uint32_t sid = meta_.sessionId;
                resetSession();
                res.sendStatus        = true;
                res.status.poleId     = selfId;
                res.status.sessionId  = sid;
                res.status.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::FAILED_BAD_IMAGE);
                return res;
            }
        }
    }

    if (!writer_->writeChunk(chunk.data, chunk.dataLen)) {
        const uint32_t sid = meta_.sessionId;
        resetSession();
        res.sendStatus        = true;
        res.status.poleId     = selfId;
        res.status.sessionId  = sid;
        res.status.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::FAILED_FLASH_WRITE);
        return res;
    }

    hasher_.update(chunk.data, chunk.dataLen);
    tracker_.markChunkReceived(chunk.chunkIndex);
    bytesWritten_ += chunk.dataLen;
    ++expectedNextChunk_;

    // Finalize and verify SHA-256 when all chunks have been written
    if (tracker_.isComplete()) {
        res.sendStatus          = true;
        res.status.poleId       = selfId;
        res.status.sessionId    = meta_.sessionId;
        res.status.receivedChunks = tracker_.receivedCount();
        res.status.totalChunks  = meta_.totalChunks;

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

        active_ = false;
        res.status.statusCode = static_cast<uint8_t>(ota::OtaPoleStatusCode::READY_TO_REBOOT);
        res.rebootReady = true;
    }

    return res;
}

} // namespace pole
} // namespace mscb
