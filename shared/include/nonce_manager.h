#pragma once

/**
 * @file nonce_manager.h
 * @brief Reboot-safe, fail-closed, thread-safe AES-GCM 96-bit nonce allocator.
 *
 * Nonce layout (12 bytes = 96 bits):
 *   - Bytes [0..5]  : 48-bit validated senderId (1 = Gateway, 48-bit MAC >= 2 = Pole)
 *   - Bytes [6..11] : 48-bit strictly monotonic persistent counter (1 .. 2^48 - 1)
 *
 * Persistence uses a two-slot ping-pong record with CRC32 integrity validation,
 * 128-bit cryptographic key fingerprint (SHA-256 prefix, never plaintext key),
 * monotonic generation numbers, block reservation, and readback verification.
 */

#include <stddef.h>
#include <stdint.h>

namespace mscb {
namespace security {

constexpr size_t   kNonceBytes            = 12;
constexpr size_t   kNonceKeyDigestBytes   = 16;
constexpr size_t   kNonceRecordBytes      = 52;
constexpr uint32_t kNonceRecordMagic      = 0x4D534E43UL; // "MSNC"
constexpr uint16_t kNonceRecordVersion    = 1;
constexpr uint64_t kMaxNonceSenderId      = 0x0000FFFFFFFFFFFFULL;
constexpr uint64_t kMaxNonceCounter       = 0x0000FFFFFFFFFFFFULL;
constexpr uint64_t kDefaultNonceBlockSize = 64;

enum class NonceManagerStatus : uint8_t {
    UNINITIALIZED = 0,
    READY,
    NVS_UNAVAILABLE,
    WRITE_FAILED,
    READBACK_MISMATCH,
    CORRUPT_STATE,
    MISSING_STATE_FOR_EXISTING_KEY,
    KEY_IDENTITY_MISMATCH,
    SAME_KEY_REPROVISION_BLOCKED,
    INVALID_SENDER_ID,
    COUNTER_EXHAUSTED
};

enum class NonceSlotStatus : uint8_t {
    EMPTY    = 0,
    PRESENT  = 1,
    IO_ERROR = 2
};

struct NonceSlotRecord {
    uint32_t magic            = kNonceRecordMagic;
    uint16_t version          = kNonceRecordVersion;
    uint16_t flags            = 0;
    uint64_t senderId         = 0;
    uint8_t  keyDigest[kNonceKeyDigestBytes]{};
    uint64_t generation       = 0;
    uint64_t highWaterCounter = 0;
    uint32_t crc32            = 0;
};

void computeMeshKeyDigest(const uint8_t key[16], uint8_t outDigest[kNonceKeyDigestBytes]);
bool serializeNonceRecord(const NonceSlotRecord& rec, uint8_t outBuf[kNonceRecordBytes]);
bool deserializeNonceRecord(const uint8_t* buf, size_t len, NonceSlotRecord& outRec);

class INonceStore {
public:
    virtual ~INonceStore() = default;
    virtual NonceSlotStatus readSlot(uint8_t slotIndex, uint8_t* outBuf, size_t maxLen, size_t& outLen) = 0;
    virtual bool writeAndVerifySlot(uint8_t slotIndex, const uint8_t* data, size_t len) = 0;
};

#if defined(MSCB_NATIVE_TEST)
class MemoryNonceStore final : public INonceStore {
public:
    uint8_t  slots[2][kNonceRecordBytes]{};
    size_t   slotLen[2]{};
    bool     slotPresent[2]{};
    bool     ioErrorRead     = false;
    bool     failWrite       = false;
    bool     corruptReadback = false;
    uint32_t writeCount      = 0;

    NonceSlotStatus readSlot(uint8_t slotIndex, uint8_t* outBuf, size_t maxLen, size_t& outLen) override;
    bool writeAndVerifySlot(uint8_t slotIndex, const uint8_t* data, size_t len) override;

    void corruptSlot(uint8_t slotIndex);
    void wipeAll();
};
#else
class Esp32NonceStore final : public INonceStore {
public:
    explicit Esp32NonceStore(const char* nvsNamespace);

    NonceSlotStatus readSlot(uint8_t slotIndex, uint8_t* outBuf, size_t maxLen, size_t& outLen) override;
    bool writeAndVerifySlot(uint8_t slotIndex, const uint8_t* data, size_t len) override;

private:
    const char* nvsNamespace_;
};
#endif

class NonceManager {
public:
    NonceManager();
    ~NonceManager();

    NonceManager(const NonceManager&) = delete;
    NonceManager& operator=(const NonceManager&) = delete;

    void setStore(INonceStore* store);
    void setBlockSize(uint64_t blockSize);
    uint64_t blockSize() const { return blockSize_; }

    // Initialize using an existing persisted key: requires valid matching NVS counter state.
    // Fails closed if counter state is missing, corrupted, key-mismatched, or exhausted.
    bool initExistingKey(uint64_t senderId, const uint8_t key[16]);

    // Provision a new key (initial bootstrap or key rotation).
    // If previousKeyOrNull matches the new key, refuses to reset counters and preserves
    // existing monotonic state (or fails closed if state is missing/corrupted).
    bool provisionNewKey(uint64_t senderId, const uint8_t key[16], const uint8_t* previousKeyOrNull = nullptr);

    void reset();

    bool allocateNonce(uint64_t expectedSenderId, uint8_t outIv[kNonceBytes]);

    bool isReady() const;
    NonceManagerStatus status() const;
    uint64_t senderId() const;
    uint64_t nextCounter() const;
    uint64_t reservedHighWater() const;
    uint64_t generation() const;

    static const char* statusToString(NonceManagerStatus st);

private:
    INonceStore*       store_       = nullptr;
    uint64_t           blockSize_   = kDefaultNonceBlockSize;
    bool               ready_       = false;
    NonceManagerStatus status_      = NonceManagerStatus::UNINITIALIZED;
    uint64_t           senderId_    = 0;
    uint8_t            keyDigest_[kNonceKeyDigestBytes]{};
    uint8_t            activeSlot_  = 0;
    uint64_t           generation_  = 0;
    uint64_t           nextCounter_ = 0;
    uint64_t           reservedEnd_ = 0;
    void*              lockImpl_    = nullptr;

    void lock() const;
    void unlock() const;

    bool isValidSenderId(uint64_t id) const {
        return id >= 1 && id <= kMaxNonceSenderId;
    }

    bool loadSlotsLocked(NonceSlotRecord& outBest,
                         uint8_t& outBestSlot,
                         bool& outHasValid,
                         uint64_t& outMaxGen);
    bool initExistingKeyLocked(uint64_t senderId, const uint8_t key[16]);
    bool writeAndVerifySlotLocked(uint8_t targetSlot, const NonceSlotRecord& rec);
    bool reserveNextBlockLocked();
};

} // namespace security
} // namespace mscb
