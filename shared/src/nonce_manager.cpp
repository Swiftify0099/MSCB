#include "nonce_manager.h"

#include <cstring>
#include "ota_protocol.h"

#if !defined(MSCB_NATIVE_TEST)
#include <Preferences.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#elif defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace mscb {
namespace security {

namespace {

void writeU16Le(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}

void writeU32Le(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

void writeU48Le(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 6; ++i) {
        p[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFF);
    }
}

void writeU64Le(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFF);
    }
}

uint16_t readU16Le(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t readU32Le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t readU64Le(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= (static_cast<uint64_t>(p[i]) << (8 * i));
    }
    return v;
}

uint32_t computeCrc32(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFUL;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            const uint32_t mask = (crc & 1UL) ? 0xEDB88320UL : 0UL;
            crc = (crc >> 1) ^ mask;
        }
    }
    return ~crc;
}

#if !defined(MSCB_NATIVE_TEST)
struct LockBox {
    SemaphoreHandle_t sem = nullptr;
};
#elif defined(_WIN32)
struct LockBox {
    CRITICAL_SECTION cs{};
};
#else
struct LockBox {
    pthread_mutex_t mtx{};
};
#endif

} // namespace

void computeMeshKeyDigest(const uint8_t key[16], uint8_t outDigest[kNonceKeyDigestBytes]) {
    if (!outDigest) return;
    if (!key) {
        std::memset(outDigest, 0, kNonceKeyDigestBytes);
        return;
    }
    static const uint8_t kDomainSep[] = "MSCB-MESH-KEY-ID-V1";
    ota::Sha256Hasher hasher;
    hasher.update(kDomainSep, sizeof(kDomainSep) - 1);
    hasher.update(key, 16);
    uint8_t full[ota::kSha256Bytes];
    hasher.finish(full);
    std::memcpy(outDigest, full, kNonceKeyDigestBytes);
}

bool serializeNonceRecord(const NonceSlotRecord& rec, uint8_t outBuf[kNonceRecordBytes]) {
    if (!outBuf) return false;
    writeU32Le(outBuf + 0, rec.magic);
    writeU16Le(outBuf + 4, rec.version);
    writeU16Le(outBuf + 6, rec.flags);
    writeU64Le(outBuf + 8, rec.senderId);
    std::memcpy(outBuf + 16, rec.keyDigest, kNonceKeyDigestBytes);
    writeU64Le(outBuf + 32, rec.generation);
    writeU64Le(outBuf + 40, rec.highWaterCounter);
    const uint32_t crc = computeCrc32(outBuf, 48);
    writeU32Le(outBuf + 48, crc);
    return true;
}

bool deserializeNonceRecord(const uint8_t* buf, size_t len, NonceSlotRecord& outRec) {
    if (!buf || len != kNonceRecordBytes) {
        return false;
    }
    const uint32_t magic   = readU32Le(buf + 0);
    const uint16_t version = readU16Le(buf + 4);
    const uint16_t flags   = readU16Le(buf + 6);
    const uint64_t sender  = readU64Le(buf + 8);
    const uint64_t gen     = readU64Le(buf + 32);
    const uint64_t hw      = readU64Le(buf + 40);
    const uint32_t storedCrc   = readU32Le(buf + 48);
    const uint32_t computedCrc = computeCrc32(buf, 48);

    if (magic != kNonceRecordMagic || version != kNonceRecordVersion || storedCrc != computedCrc) {
        return false;
    }
    if (sender == 0 || sender > kMaxNonceSenderId) {
        return false;
    }
    if (gen == 0 || hw == 0 || hw > kMaxNonceCounter) {
        return false;
    }

    outRec.magic            = magic;
    outRec.version          = version;
    outRec.flags            = flags;
    outRec.senderId         = sender;
    std::memcpy(outRec.keyDigest, buf + 16, kNonceKeyDigestBytes);
    outRec.generation       = gen;
    outRec.highWaterCounter = hw;
    outRec.crc32            = storedCrc;
    return true;
}

#if defined(MSCB_NATIVE_TEST)

NonceSlotStatus MemoryNonceStore::readSlot(uint8_t slotIndex, uint8_t* outBuf, size_t maxLen, size_t& outLen) {
    outLen = 0;
    if (ioErrorRead || slotIndex > 1 || !outBuf) {
        return NonceSlotStatus::IO_ERROR;
    }
    if (!slotPresent[slotIndex]) {
        return NonceSlotStatus::EMPTY;
    }
    const size_t copyLen = (slotLen[slotIndex] <= maxLen) ? slotLen[slotIndex] : 0;
    if (copyLen > 0) {
        std::memcpy(outBuf, slots[slotIndex], copyLen);
    }
    outLen = copyLen;
    return NonceSlotStatus::PRESENT;
}

bool MemoryNonceStore::writeAndVerifySlot(uint8_t slotIndex, const uint8_t* data, size_t len) {
    if (failWrite || slotIndex > 1 || !data || len != kNonceRecordBytes) {
        return false;
    }
    std::memcpy(slots[slotIndex], data, len);
    slotLen[slotIndex]     = len;
    slotPresent[slotIndex] = true;
    ++writeCount;

    if (corruptReadback) {
        // Flip a counter byte after simulated write while pretending write succeeded
        slots[slotIndex][40] ^= 0xFF;
    }
    return true;
}

void MemoryNonceStore::corruptSlot(uint8_t slotIndex) {
    if (slotIndex > 1) return;
    slotPresent[slotIndex] = true;
    slotLen[slotIndex]     = kNonceRecordBytes;
    slots[slotIndex][10]  ^= 0xA5;
}

void MemoryNonceStore::wipeAll() {
    std::memset(slots, 0, sizeof(slots));
    slotLen[0]     = 0;
    slotLen[1]     = 0;
    slotPresent[0] = false;
    slotPresent[1] = false;
}

#else

namespace {
constexpr char kSlotKey0[] = "nc_0";
constexpr char kSlotKey1[] = "nc_1";
} // namespace

Esp32NonceStore::Esp32NonceStore(const char* nvsNamespace)
    : nvsNamespace_(nvsNamespace) {}

NonceSlotStatus Esp32NonceStore::readSlot(uint8_t slotIndex, uint8_t* outBuf, size_t maxLen, size_t& outLen) {
    outLen = 0;
    if (!nvsNamespace_ || slotIndex > 1 || !outBuf || maxLen < kNonceRecordBytes) {
        return NonceSlotStatus::IO_ERROR;
    }
    Preferences prefs;
    if (!prefs.begin(nvsNamespace_, false)) {
        return NonceSlotStatus::IO_ERROR;
    }
    const char* key = (slotIndex == 0) ? kSlotKey0 : kSlotKey1;
    if (!prefs.isKey(key)) {
        prefs.end();
        return NonceSlotStatus::EMPTY;
    }
    const size_t len = prefs.getBytesLength(key);
    if (len == 0 || len > maxLen) {
        prefs.end();
        outLen = 0;
        return NonceSlotStatus::PRESENT; // Triggers CORRUPT_STATE via length mismatch
    }
    const size_t got = prefs.getBytes(key, outBuf, len);
    prefs.end();
    outLen = got;
    return NonceSlotStatus::PRESENT;
}

bool Esp32NonceStore::writeAndVerifySlot(uint8_t slotIndex, const uint8_t* data, size_t len) {
    if (!nvsNamespace_ || slotIndex > 1 || !data || len != kNonceRecordBytes) {
        return false;
    }
    Preferences prefs;
    if (!prefs.begin(nvsNamespace_, false)) {
        return false;
    }
    const char* key = (slotIndex == 0) ? kSlotKey0 : kSlotKey1;
    const size_t written = prefs.putBytes(key, data, len);
    uint8_t verifyBuf[kNonceRecordBytes]{};
    const size_t readLen = prefs.getBytes(key, verifyBuf, sizeof(verifyBuf));
    prefs.end();
    return (written == len) && (readLen == len) && (std::memcmp(data, verifyBuf, len) == 0);
}

#endif

NonceManager::NonceManager() {
    auto* box = new LockBox();
#if !defined(MSCB_NATIVE_TEST)
    box->sem = xSemaphoreCreateMutex();
#elif defined(_WIN32)
    InitializeCriticalSection(&box->cs);
#else
    pthread_mutex_init(&box->mtx, nullptr);
#endif
    lockImpl_ = box;
}

NonceManager::~NonceManager() {
    auto* box = static_cast<LockBox*>(lockImpl_);
    if (box) {
#if !defined(MSCB_NATIVE_TEST)
        if (box->sem) vSemaphoreDelete(box->sem);
#elif defined(_WIN32)
        DeleteCriticalSection(&box->cs);
#else
        pthread_mutex_destroy(&box->mtx);
#endif
        delete box;
        lockImpl_ = nullptr;
    }
}

void NonceManager::lock() const {
    auto* box = static_cast<LockBox*>(lockImpl_);
    if (!box) return;
#if !defined(MSCB_NATIVE_TEST)
    if (box->sem) xSemaphoreTake(box->sem, portMAX_DELAY);
#elif defined(_WIN32)
    EnterCriticalSection(&box->cs);
#else
    pthread_mutex_lock(&box->mtx);
#endif
}

void NonceManager::unlock() const {
    auto* box = static_cast<LockBox*>(lockImpl_);
    if (!box) return;
#if !defined(MSCB_NATIVE_TEST)
    if (box->sem) xSemaphoreGive(box->sem);
#elif defined(_WIN32)
    LeaveCriticalSection(&box->cs);
#else
    pthread_mutex_unlock(&box->mtx);
#endif
}

void NonceManager::setStore(INonceStore* store) {
    lock();
    store_ = store;
    if (!store_) {
        ready_  = false;
        status_ = NonceManagerStatus::NVS_UNAVAILABLE;
    }
    unlock();
}

void NonceManager::setBlockSize(uint64_t blockSize) {
    lock();
    blockSize_ = (blockSize >= 1) ? blockSize : kDefaultNonceBlockSize;
    unlock();
}

void NonceManager::reset() {
    lock();
    ready_       = false;
    status_      = NonceManagerStatus::UNINITIALIZED;
    senderId_    = 0;
    std::memset(keyDigest_, 0, sizeof(keyDigest_));
    activeSlot_  = 0;
    generation_  = 0;
    nextCounter_ = 0;
    reservedEnd_ = 0;
    unlock();
}

bool NonceManager::loadSlotsLocked(NonceSlotRecord& outBest,
                                   uint8_t& outBestSlot,
                                   bool& outHasValid,
                                   uint64_t& outMaxGen) {
    outHasValid = false;
    outBestSlot = 0;
    outMaxGen   = 0;

    if (!store_) {
        status_ = NonceManagerStatus::NVS_UNAVAILABLE;
        return false;
    }

    for (uint8_t idx = 0; idx < 2; ++idx) {
        uint8_t buf[kNonceRecordBytes]{};
        size_t len = 0;
        const NonceSlotStatus st = store_->readSlot(idx, buf, sizeof(buf), len);
        if (st == NonceSlotStatus::IO_ERROR) {
            status_ = NonceManagerStatus::NVS_UNAVAILABLE;
            return false;
        }
        if (st == NonceSlotStatus::EMPTY) {
            continue;
        }
        NonceSlotRecord rec;
        if (!deserializeNonceRecord(buf, len, rec)) {
            status_ = NonceManagerStatus::CORRUPT_STATE;
            return false;
        }
        if (!outHasValid || rec.generation > outBest.generation) {
            outBest     = rec;
            outBestSlot = idx;
            outHasValid = true;
        }
        if (rec.generation > outMaxGen) {
            outMaxGen = rec.generation;
        }
    }
    return true;
}

bool NonceManager::writeAndVerifySlotLocked(uint8_t targetSlot, const NonceSlotRecord& rec) {
    if (!store_) {
        status_ = NonceManagerStatus::NVS_UNAVAILABLE;
        return false;
    }
    uint8_t wire[kNonceRecordBytes];
    if (!serializeNonceRecord(rec, wire)) {
        status_ = NonceManagerStatus::WRITE_FAILED;
        return false;
    }
    if (!store_->writeAndVerifySlot(targetSlot, wire, sizeof(wire))) {
        status_ = NonceManagerStatus::WRITE_FAILED;
        return false;
    }

    uint8_t rb[kNonceRecordBytes]{};
    size_t rbLen = 0;
    const NonceSlotStatus rbSt = store_->readSlot(targetSlot, rb, sizeof(rb), rbLen);
    if (rbSt != NonceSlotStatus::PRESENT || rbLen != sizeof(wire) ||
        std::memcmp(wire, rb, sizeof(wire)) != 0) {
        status_ = NonceManagerStatus::READBACK_MISMATCH;
        return false;
    }

    NonceSlotRecord parsed;
    if (!deserializeNonceRecord(rb, rbLen, parsed) ||
        parsed.senderId != rec.senderId ||
        parsed.generation != rec.generation ||
        parsed.highWaterCounter != rec.highWaterCounter ||
        std::memcmp(parsed.keyDigest, rec.keyDigest, kNonceKeyDigestBytes) != 0) {
        status_ = NonceManagerStatus::READBACK_MISMATCH;
        return false;
    }
    return true;
}

bool NonceManager::reserveNextBlockLocked() {
    if (reservedEnd_ >= kMaxNonceCounter) {
        status_ = NonceManagerStatus::COUNTER_EXHAUSTED;
        return false;
    }

    const uint64_t remaining = kMaxNonceCounter - reservedEnd_;
    const uint64_t step      = (blockSize_ <= remaining) ? blockSize_ : remaining;
    const uint64_t newStart  = reservedEnd_ + 1;
    const uint64_t newEnd    = reservedEnd_ + step;
    const uint64_t newGen    = generation_ + 1;
    const uint8_t  nextSlot  = (activeSlot_ == 0) ? 1 : 0;

    NonceSlotRecord rec;
    rec.magic            = kNonceRecordMagic;
    rec.version          = kNonceRecordVersion;
    rec.flags            = 0;
    rec.senderId         = senderId_;
    std::memcpy(rec.keyDigest, keyDigest_, kNonceKeyDigestBytes);
    rec.generation       = newGen;
    rec.highWaterCounter = newEnd;

    if (!writeAndVerifySlotLocked(nextSlot, rec)) {
        return false;
    }

    activeSlot_  = nextSlot;
    generation_  = newGen;
    nextCounter_ = newStart;
    reservedEnd_ = newEnd;
    return true;
}

bool NonceManager::initExistingKeyLocked(uint64_t senderId, const uint8_t key[16]) {
    ready_ = false;
    if (!store_) {
        status_ = NonceManagerStatus::NVS_UNAVAILABLE;
        return false;
    }
    if (!key) {
        status_ = NonceManagerStatus::KEY_IDENTITY_MISMATCH;
        return false;
    }
    if (!isValidSenderId(senderId)) {
        status_ = NonceManagerStatus::INVALID_SENDER_ID;
        return false;
    }

    uint8_t digest[kNonceKeyDigestBytes];
    computeMeshKeyDigest(key, digest);

    NonceSlotRecord best;
    uint8_t bestSlot = 0;
    bool hasValid = false;
    uint64_t maxGen = 0;
    if (!loadSlotsLocked(best, bestSlot, hasValid, maxGen)) {
        return false; // status_ set to NVS_UNAVAILABLE or CORRUPT_STATE
    }
    if (!hasValid) {
        // Existing key with missing persistent counter state MUST fail closed
        status_ = NonceManagerStatus::MISSING_STATE_FOR_EXISTING_KEY;
        return false;
    }
    if (best.senderId != senderId) {
        status_ = NonceManagerStatus::INVALID_SENDER_ID;
        return false;
    }
    if (std::memcmp(best.keyDigest, digest, kNonceKeyDigestBytes) != 0) {
        status_ = NonceManagerStatus::KEY_IDENTITY_MISMATCH;
        return false;
    }
    if (best.highWaterCounter >= kMaxNonceCounter) {
        status_ = NonceManagerStatus::COUNTER_EXHAUSTED;
        return false;
    }

    senderId_    = senderId;
    std::memcpy(keyDigest_, digest, kNonceKeyDigestBytes);
    activeSlot_  = bestSlot;
    generation_  = best.generation;
    reservedEnd_ = best.highWaterCounter;
    nextCounter_ = best.highWaterCounter + 1;

    if (!reserveNextBlockLocked()) {
        return false;
    }

    ready_  = true;
    status_ = NonceManagerStatus::READY;
    return true;
}

bool NonceManager::initExistingKey(uint64_t senderId, const uint8_t key[16]) {
    lock();
    const bool ok = initExistingKeyLocked(senderId, key);
    unlock();
    return ok;
}

bool NonceManager::provisionNewKey(uint64_t senderId,
                                   const uint8_t key[16],
                                   const uint8_t* previousKeyOrNull) {
    lock();
    ready_ = false;
    if (!store_) {
        status_ = NonceManagerStatus::NVS_UNAVAILABLE;
        unlock();
        return false;
    }
    if (!key) {
        status_ = NonceManagerStatus::KEY_IDENTITY_MISMATCH;
        unlock();
        return false;
    }
    if (!isValidSenderId(senderId)) {
        status_ = NonceManagerStatus::INVALID_SENDER_ID;
        unlock();
        return false;
    }

    uint8_t newDigest[kNonceKeyDigestBytes];
    computeMeshKeyDigest(key, newDigest);

    if (previousKeyOrNull) {
        uint8_t prevDigest[kNonceKeyDigestBytes];
        computeMeshKeyDigest(previousKeyOrNull, prevDigest);
        if (std::memcmp(newDigest, prevDigest, kNonceKeyDigestBytes) == 0) {
            // Re-provisioning the exact same key must NEVER reset the counter
            const bool ok = initExistingKeyLocked(senderId, key);
            if (!ok && status_ == NonceManagerStatus::MISSING_STATE_FOR_EXISTING_KEY) {
                status_ = NonceManagerStatus::SAME_KEY_REPROVISION_BLOCKED;
            }
            unlock();
            return ok;
        }
    }

    bool hadCorruptSlot = false;
    NonceSlotRecord best;
    uint8_t bestSlot = 0;
    bool hasValid = false;
    uint64_t maxGen = 0;
    for (uint8_t idx = 0; idx < 2; ++idx) {
        uint8_t buf[kNonceRecordBytes]{};
        size_t len = 0;
        const NonceSlotStatus st = store_->readSlot(idx, buf, sizeof(buf), len);
        if (st == NonceSlotStatus::IO_ERROR) {
            status_ = NonceManagerStatus::NVS_UNAVAILABLE;
            unlock();
            return false;
        }
        if (st == NonceSlotStatus::EMPTY) {
            continue;
        }
        NonceSlotRecord parsed;
        if (!deserializeNonceRecord(buf, len, parsed)) {
            hadCorruptSlot = true;
            continue;
        }
        if (!hasValid || parsed.generation > best.generation) {
            best     = parsed;
            bestSlot = idx;
            hasValid = true;
        }
        if (parsed.generation > maxGen) {
            maxGen = parsed.generation;
        }
    }

    if (hadCorruptSlot && !previousKeyOrNull) {
        status_ = NonceManagerStatus::CORRUPT_STATE;
        unlock();
        return false;
    }

    if (hasValid && std::memcmp(best.keyDigest, newDigest, kNonceKeyDigestBytes) == 0) {
        if (hadCorruptSlot) {
            status_ = NonceManagerStatus::CORRUPT_STATE;
            unlock();
            return false;
        }
        // Store already holds valid state for this exact key: continue monotonically, never reset
        const bool ok = initExistingKeyLocked(senderId, key);
        unlock();
        return ok;
    }

    const uint64_t initialEnd = (blockSize_ <= kMaxNonceCounter) ? blockSize_ : kMaxNonceCounter;
    uint64_t newGen     = maxGen + 1;
    uint8_t  targetSlot = hasValid ? ((bestSlot == 0) ? 1 : 0) : 0;

    NonceSlotRecord rec;
    rec.magic            = kNonceRecordMagic;
    rec.version          = kNonceRecordVersion;
    rec.flags            = 0;
    rec.senderId         = senderId;
    std::memcpy(rec.keyDigest, newDigest, kNonceKeyDigestBytes);
    rec.generation       = newGen;
    rec.highWaterCounter = initialEnd;

    if (hadCorruptSlot) {
        // Clean both slots during verified key-rotation recovery so no corrupt slot remains
        if (!writeAndVerifySlotLocked(0, rec)) {
            unlock();
            return false;
        }
        newGen = maxGen + 2;
        rec.generation = newGen;
        targetSlot = 1;
        if (!writeAndVerifySlotLocked(1, rec)) {
            unlock();
            return false;
        }
    } else if (!writeAndVerifySlotLocked(targetSlot, rec)) {
        unlock();
        return false;
    }

    senderId_    = senderId;
    std::memcpy(keyDigest_, newDigest, kNonceKeyDigestBytes);
    activeSlot_  = targetSlot;
    generation_  = newGen;
    nextCounter_ = 1;
    reservedEnd_ = initialEnd;
    ready_       = true;
    status_      = NonceManagerStatus::READY;
    unlock();
    return true;
}

bool NonceManager::allocateNonce(uint64_t expectedSenderId, uint8_t outIv[kNonceBytes]) {
    if (!outIv) {
        return false;
    }
    lock();
    if (!ready_ || status_ != NonceManagerStatus::READY || !store_) {
        unlock();
        return false;
    }
    if (!isValidSenderId(expectedSenderId) || expectedSenderId != senderId_) {
        unlock();
        return false;
    }

    if (nextCounter_ > reservedEnd_) {
        if (!reserveNextBlockLocked()) {
            ready_ = false;
            unlock();
            return false;
        }
    }

    if (nextCounter_ == 0 || nextCounter_ > reservedEnd_ || nextCounter_ > kMaxNonceCounter) {
        ready_  = false;
        status_ = NonceManagerStatus::COUNTER_EXHAUSTED;
        unlock();
        return false;
    }

    const uint64_t ctr = nextCounter_++;
    writeU48Le(outIv + 0, senderId_);
    writeU48Le(outIv + 6, ctr);
    unlock();
    return true;
}

bool NonceManager::isReady() const {
    lock();
    const bool r = ready_;
    unlock();
    return r;
}

NonceManagerStatus NonceManager::status() const {
    lock();
    const NonceManagerStatus st = status_;
    unlock();
    return st;
}

uint64_t NonceManager::senderId() const {
    lock();
    const uint64_t id = senderId_;
    unlock();
    return id;
}

uint64_t NonceManager::nextCounter() const {
    lock();
    const uint64_t c = nextCounter_;
    unlock();
    return c;
}

uint64_t NonceManager::reservedHighWater() const {
    lock();
    const uint64_t hw = reservedEnd_;
    unlock();
    return hw;
}

uint64_t NonceManager::generation() const {
    lock();
    const uint64_t g = generation_;
    unlock();
    return g;
}

const char* NonceManager::statusToString(NonceManagerStatus st) {
    switch (st) {
        case NonceManagerStatus::UNINITIALIZED:                  return "UNINITIALIZED";
        case NonceManagerStatus::READY:                          return "READY";
        case NonceManagerStatus::NVS_UNAVAILABLE:                return "NVS_UNAVAILABLE";
        case NonceManagerStatus::WRITE_FAILED:                   return "WRITE_FAILED";
        case NonceManagerStatus::READBACK_MISMATCH:              return "READBACK_MISMATCH";
        case NonceManagerStatus::CORRUPT_STATE:                  return "CORRUPT_STATE";
        case NonceManagerStatus::MISSING_STATE_FOR_EXISTING_KEY: return "MISSING_STATE_FOR_EXISTING_KEY";
        case NonceManagerStatus::KEY_IDENTITY_MISMATCH:          return "KEY_IDENTITY_MISMATCH";
        case NonceManagerStatus::SAME_KEY_REPROVISION_BLOCKED:   return "SAME_KEY_REPROVISION_BLOCKED";
        case NonceManagerStatus::INVALID_SENDER_ID:              return "INVALID_SENDER_ID";
        case NonceManagerStatus::COUNTER_EXHAUSTED:              return "COUNTER_EXHAUSTED";
        default:                                                 return "UNKNOWN";
    }
}

} // namespace security
} // namespace mscb
