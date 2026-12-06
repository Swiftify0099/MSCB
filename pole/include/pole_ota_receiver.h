#pragma once

/**
 * @file pole_ota_receiver.h
 * @brief Target-Pole reliable OTA receiver: validates AES-GCM metadata,
 *        enforces strict sequential chunking with missing-chunk requests,
 *        verifies ESP32 target header + full SHA-256 before committing flash,
 *        and supports post-reboot confirmation + rollback safety.
 */

#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>

#include "ota_protocol.h"

namespace mscb {
namespace pole {

class IPoleFlashWriter {
public:
    virtual ~IPoleFlashWriter() = default;
    virtual bool begin(size_t totalBytes) = 0;
    virtual bool writeChunk(const uint8_t* data, size_t len) = 0;
    virtual bool endCommit() = 0;
    virtual void abort() = 0;
};

#if defined(MSCB_NATIVE_TEST)
class MemoryFlashWriter : public IPoleFlashWriter {
public:
    bool begin(size_t totalBytes) override;
    bool writeChunk(const uint8_t* data, size_t len) override;
    bool endCommit() override;
    void abort() override;

    bool committed() const { return committed_; }
    bool aborted() const { return aborted_; }
    const std::vector<uint8_t>& image() const { return buffer_; }

private:
    size_t expectedSize_ = 0;
    bool committed_ = false;
    bool aborted_ = false;
    std::vector<uint8_t> buffer_;
};
#else
class Esp32UpdateFlashWriter : public IPoleFlashWriter {
public:
    bool begin(size_t totalBytes) override;
    bool writeChunk(const uint8_t* data, size_t len) override;
    bool endCommit() override;
    void abort() override;

private:
    bool active_ = false;
};
#endif

struct OtaReceiverStepResult {
    bool sendStatus = false;
    ota::OtaStatusPlain status{};
    bool rebootReady = false;
};

class PoleOtaReceiver {
public:
    static constexpr size_t   kReorderBufferSlots = 4;
    static constexpr size_t   kRecentHistorySlots = 64;
    static constexpr uint16_t kAckEveryNChunks    = 4;

    PoleOtaReceiver();

    void setFlashWriter(IPoleFlashWriter* writer);

    OtaReceiverStepResult onMeta(uint64_t selfId, const ota::OtaMetaPlain& meta);
    OtaReceiverStepResult onChunk(uint64_t selfId, const ota::OtaChunkWire& chunk);

    bool isActive() const { return active_; }
    uint32_t sessionId() const { return active_ ? meta_.sessionId : completedSessionId_; }
    uint16_t expectedNextChunk() const { return expectedNextChunk_; }
    uint32_t conflictRejectCount() const { return conflictRejectCount_; }
    const ota::OtaChunkTracker& tracker() const { return tracker_; }

private:
    struct ReorderSlot {
        bool     occupied   = false;
        uint16_t chunkIndex = 0;
        uint8_t  dataLen    = 0;
        uint16_t crc16      = 0;
        uint8_t  data[ota::kOtaChunkBytes]{};
    };

    struct CommittedChunkRecord {
        bool     valid      = false;
        uint16_t chunkIndex = 0;
        uint8_t  dataLen    = 0;
        uint16_t crc16      = 0;
    };

    IPoleFlashWriter* writer_ = nullptr;
#if defined(MSCB_NATIVE_TEST)
    MemoryFlashWriter defaultWriter_;
#else
    Esp32UpdateFlashWriter defaultWriter_;
#endif

    bool active_ = false;
    ota::OtaMetaPlain meta_{};
    ota::OtaChunkTracker tracker_;
    ota::Sha256Hasher hasher_;
    uint16_t expectedNextChunk_ = 0;
    uint32_t bytesWritten_      = 0;
    uint8_t  firstHeader_[24]{};
    size_t   headerCollected_   = 0;

    ReorderSlot reorderSlots_[kReorderBufferSlots]{};
    CommittedChunkRecord recentHistory_[kRecentHistorySlots]{};
    size_t recentHistoryCursor_ = 0;
    uint32_t conflictRejectCount_ = 0;

    uint32_t completedSessionId_     = 0;
    uint16_t completedTotalChunks_   = 0;
    uint16_t completedFinalChunkIdx_ = 0;
    uint8_t  completedFinalChunkLen_ = 0;
    uint16_t completedFinalChunkCrc_ = 0;

    void resetSession();
    void recordCommittedChunk(uint16_t chunkIdx, uint8_t dataLen, uint16_t crc16);
    bool checkCommittedConflict(uint16_t chunkIdx, uint8_t dataLen, uint16_t crc16) const;
    bool commitSequentialChunk(uint64_t selfId,
                               uint16_t chunkIndex,
                               const uint8_t* data,
                               uint8_t dataLen,
                               uint16_t crc16,
                               OtaReceiverStepResult& outErrRes);
};

} // namespace pole
} // namespace mscb
