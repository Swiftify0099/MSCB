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
    PoleOtaReceiver();

    void setFlashWriter(IPoleFlashWriter* writer);

    OtaReceiverStepResult onMeta(uint64_t selfId, const ota::OtaMetaPlain& meta);
    OtaReceiverStepResult onChunk(uint64_t selfId, const ota::OtaChunkWire& chunk);

    bool isActive() const { return active_; }
    uint32_t sessionId() const { return meta_.sessionId; }
    uint16_t expectedNextChunk() const { return expectedNextChunk_; }
    const ota::OtaChunkTracker& tracker() const { return tracker_; }

private:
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
    bool     missingAlertedForIdx_ = false;
    uint16_t missingAlertedIdx_    = 0;

    void resetSession();
};

} // namespace pole
} // namespace mscb
