#include "ota_protocol.h"

#include <cctype>
#include <cstdio>
#include <cstring>

namespace mscb {
namespace ota {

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

constexpr uint32_t kSha256K[64] = {
    0x428a2f98UL,0x71374491UL,0xb5c0fbcfUL,0xe9b5dba5UL,0x3956c25bUL,0x59f111f1UL,0x923f82a4UL,0xab1c5ed5UL,
    0xd807aa98UL,0x12835b01UL,0x243185beUL,0x550c7dc3UL,0x72be5d74UL,0x80deb1feUL,0x9bdc06a7UL,0xc19bf174UL,
    0xe49b69c1UL,0xefbe4786UL,0x0fc19dc6UL,0x240ca1ccUL,0x2de92c6fUL,0x4a7484aaUL,0x5cb0a9dcUL,0x76f988daUL,
    0x983e5152UL,0xa831c66dUL,0xb00327c8UL,0xbf597fc7UL,0xc6e00bf3UL,0xd5a79147UL,0x06ca6351UL,0x14292967UL,
    0x27b70a85UL,0x2e1b2138UL,0x4d2c6dfcUL,0x53380d13UL,0x650a7354UL,0x766a0abbUL,0x81c2c92eUL,0x92722c85UL,
    0xa2bfe8a1UL,0xa81a664bUL,0xc24b8b70UL,0xc76c51a3UL,0xd192e819UL,0xd6990624UL,0xf40e3585UL,0x106aa070UL,
    0x19a4c116UL,0x1e376c08UL,0x2748774cUL,0x34b0bcb5UL,0x391c0cb3UL,0x4ed8aa4aUL,0x5b9cca4fUL,0x682e6ff3UL,
    0x748f82eeUL,0x78a5636fUL,0x84c87814UL,0x8cc70208UL,0x90befffaUL,0xa4506cebUL,0xbef9a3f7UL,0xc67178f2UL
};

inline uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32 - n));
}

} // namespace

bool validateEspFirmwareHeader(const uint8_t* header,
                               size_t len,
                               OtaTargetChip expectedChip,
                               std::string& outError) {
    // esp_image_header_t is 24 bytes: [0]=0xE9 magic, [12..13]=chip_id LE
    if (!header || len < 24) {
        outError = "Firmware image shorter than 24-byte ESP32 header.";
        return false;
    }
    if (header[0] != kEspImageMagic) {
        outError = "Invalid ESP image magic byte (expected 0xE9).";
        return false;
    }
    const uint16_t chipId = readU16Le(header + 12);
    const uint16_t wantChip = (expectedChip == OtaTargetChip::ESP32S3_GW)
        ? kChipIdEsp32S3
        : kChipIdEsp32;
    if (chipId != wantChip) {
        char buf[96];
        std::snprintf(buf, sizeof(buf),
                      "Wrong MCU target in firmware header (got chip_id=0x%04X, expected 0x%04X).",
                      chipId, wantChip);
        outError = buf;
        return false;
    }
    return true;
}

bool parseSha256Hex(const std::string& hex, uint8_t out[kSha256Bytes]) {
    if (!out || hex.size() != kSha256Bytes * 2) {
        return false;
    }
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < kSha256Bytes; ++i) {
        const int hi = nib(hex[i * 2]);
        const int lo = nib(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

std::string toSha256Hex(const uint8_t hash[kSha256Bytes]) {
    if (!hash) return "";
    std::string out;
    out.reserve(kSha256Bytes * 2);
    for (size_t i = 0; i < kSha256Bytes; ++i) {
        char buf[4];
        std::snprintf(buf, sizeof(buf), "%02x", hash[i]);
        out += buf;
    }
    return out;
}

bool sealOtaMeta(security::SecureMeshCodec& codec,
                 const OtaMetaPlain& meta,
                 uint64_t originId,
                 uint64_t finalDestId,
                 uint8_t* outBuf,
                 size_t maxOut,
                 uint8_t& outLen) {
    constexpr size_t kPlainLen = 51; // 8 + 4 + 4 + 2 + 1 + 32
    constexpr size_t kTotalLen = security::kGcmIvBytes + kPlainLen + security::kGcmTagBytes; // 79
    if (!outBuf || maxOut < kTotalLen || !codec.isKeyConfigured()) {
        return false;
    }
    uint8_t plain[kPlainLen];
    writeU64Le(plain + 0, meta.targetPoleId);
    writeU32Le(plain + 8, meta.sessionId);
    writeU32Le(plain + 12, meta.totalBytes);
    writeU16Le(plain + 16, meta.totalChunks);
    plain[18] = meta.chunkSize;
    std::memcpy(plain + 19, meta.sha256, kSha256Bytes);

    // Build deterministic unique IV from codec nonce via encryptGcm using a stack counter
    static uint32_t sMetaNonce = 1;
    uint8_t iv[security::kGcmIvBytes]{};
    writeU32Le(iv + 0, static_cast<uint32_t>(originId & 0xFFFFFFFFULL));
    writeU32Le(iv + 4, meta.sessionId);
    writeU32Le(iv + 8, sMetaNonce++);

    uint8_t aad[security::kAadBytes];
    security::buildMeshAad(mesh::MeshMsgType::OTA_META, originId, finalDestId, aad);

    std::memcpy(outBuf, iv, security::kGcmIvBytes);
    if (!codec.encryptGcm(iv, aad, sizeof(aad), plain, kPlainLen,
                          outBuf + security::kGcmIvBytes,
                          outBuf + security::kGcmIvBytes + kPlainLen)) {
        return false;
    }
    outLen = static_cast<uint8_t>(kTotalLen);
    return true;
}

bool openOtaMeta(const security::SecureMeshCodec& codec,
                 const uint8_t* inBuf,
                 size_t inLen,
                 uint64_t originId,
                 uint64_t finalDestId,
                 OtaMetaPlain& outMeta) {
    constexpr size_t kPlainLen = 51;
    constexpr size_t kTotalLen = security::kGcmIvBytes + kPlainLen + security::kGcmTagBytes;
    if (!inBuf || inLen != kTotalLen || !codec.isKeyConfigured()) {
        return false;
    }
    uint8_t aad[security::kAadBytes];
    security::buildMeshAad(mesh::MeshMsgType::OTA_META, originId, finalDestId, aad);

    uint8_t plain[kPlainLen];
    if (!codec.decryptGcm(inBuf, aad, sizeof(aad),
                          inBuf + security::kGcmIvBytes, kPlainLen,
                          inBuf + security::kGcmIvBytes + kPlainLen, plain)) {
        return false;
    }
    outMeta.targetPoleId = readU64Le(plain + 0);
    outMeta.sessionId    = readU32Le(plain + 8);
    outMeta.totalBytes   = readU32Le(plain + 12);
    outMeta.totalChunks  = readU16Le(plain + 16);
    outMeta.chunkSize    = plain[18];
    std::memcpy(outMeta.sha256, plain + 19, kSha256Bytes);
    return true;
}

bool encodeOtaChunk(const OtaChunkWire& chunk, uint8_t* outBuf, size_t maxOut, uint8_t& outLen) {
    if (!outBuf || chunk.dataLen == 0 || chunk.dataLen > kOtaChunkBytes) {
        return false;
    }
    const size_t needed = 9 + chunk.dataLen;
    if (maxOut < needed) {
        return false;
    }
    writeU32Le(outBuf + 0, chunk.sessionId);
    writeU16Le(outBuf + 4, chunk.chunkIndex);
    outBuf[6] = chunk.dataLen;
    const uint16_t crc = mesh::computeCrc16Ccitt(chunk.data, chunk.dataLen);
    writeU16Le(outBuf + 7, crc);
    std::memcpy(outBuf + 9, chunk.data, chunk.dataLen);
    outLen = static_cast<uint8_t>(needed);
    return true;
}

bool decodeOtaChunk(const uint8_t* inBuf, size_t inLen, OtaChunkWire& outChunk) {
    if (!inBuf || inLen < 10) {
        return false;
    }
    const uint8_t dataLen = inBuf[6];
    if (dataLen == 0 || dataLen > kOtaChunkBytes || inLen != static_cast<size_t>(9 + dataLen)) {
        return false;
    }
    const uint16_t expectedCrc = readU16Le(inBuf + 7);
    const uint16_t actualCrc   = mesh::computeCrc16Ccitt(inBuf + 9, dataLen);
    if (expectedCrc != actualCrc) {
        return false;
    }
    outChunk.sessionId  = readU32Le(inBuf + 0);
    outChunk.chunkIndex = readU16Le(inBuf + 4);
    outChunk.dataLen    = dataLen;
    outChunk.chunkCrc16 = expectedCrc;
    std::memcpy(outChunk.data, inBuf + 9, dataLen);
    return true;
}

bool sealOtaStatus(security::SecureMeshCodec& codec,
                   const OtaStatusPlain& st,
                   uint64_t originId,
                   uint64_t finalDestId,
                   uint8_t* outBuf,
                   size_t maxOut,
                   uint8_t& outLen) {
    constexpr size_t kPlainLen = 20; // 8 + 4 + 1 + 2 + 2 + 2 + 1
    constexpr size_t kTotalLen = security::kGcmIvBytes + kPlainLen + security::kGcmTagBytes; // 48
    if (!outBuf || maxOut < kTotalLen || !codec.isKeyConfigured()) {
        return false;
    }
    uint8_t plain[kPlainLen];
    writeU64Le(plain + 0, st.poleId);
    writeU32Le(plain + 8, st.sessionId);
    plain[12] = st.statusCode;
    writeU16Le(plain + 13, st.nextMissingChunk);
    writeU16Le(plain + 15, st.receivedChunks);
    writeU16Le(plain + 17, st.totalChunks);
    plain[19] = st.hopCount;

    static uint32_t sStNonce = 1;
    uint8_t iv[security::kGcmIvBytes]{};
    writeU32Le(iv + 0, static_cast<uint32_t>(originId & 0xFFFFFFFFULL));
    writeU32Le(iv + 4, st.sessionId);
    writeU32Le(iv + 8, 0x80000000UL | (sStNonce++));

    uint8_t aad[security::kAadBytes];
    security::buildMeshAad(mesh::MeshMsgType::OTA_STATUS, originId, finalDestId, aad);

    std::memcpy(outBuf, iv, security::kGcmIvBytes);
    if (!codec.encryptGcm(iv, aad, sizeof(aad), plain, kPlainLen,
                          outBuf + security::kGcmIvBytes,
                          outBuf + security::kGcmIvBytes + kPlainLen)) {
        return false;
    }
    outLen = static_cast<uint8_t>(kTotalLen);
    return true;
}

bool openOtaStatus(const security::SecureMeshCodec& codec,
                   const uint8_t* inBuf,
                   size_t inLen,
                   uint64_t originId,
                   uint64_t finalDestId,
                   OtaStatusPlain& outSt) {
    constexpr size_t kPlainLen = 20;
    constexpr size_t kTotalLen = security::kGcmIvBytes + kPlainLen + security::kGcmTagBytes;
    if (!inBuf || inLen != kTotalLen || !codec.isKeyConfigured()) {
        return false;
    }
    uint8_t aad[security::kAadBytes];
    security::buildMeshAad(mesh::MeshMsgType::OTA_STATUS, originId, finalDestId, aad);
    uint8_t plain[kPlainLen];
    if (!codec.decryptGcm(inBuf, aad, sizeof(aad),
                          inBuf + security::kGcmIvBytes, kPlainLen,
                          inBuf + security::kGcmIvBytes + kPlainLen, plain)) {
        return false;
    }
    outSt.poleId           = readU64Le(plain + 0);
    outSt.sessionId        = readU32Le(plain + 8);
    outSt.statusCode       = plain[12];
    outSt.nextMissingChunk = readU16Le(plain + 13);
    outSt.receivedChunks   = readU16Le(plain + 15);
    outSt.totalChunks      = readU16Le(plain + 17);
    outSt.hopCount         = plain[19];
    return true;
}

// ---------------- SHA-256 (RFC 6234) ----------------

Sha256Hasher::Sha256Hasher() {
    reset();
}

Sha256Hasher::~Sha256Hasher() = default;

void Sha256Hasher::reset() {
    state_[0] = 0x6a09e667UL;
    state_[1] = 0xbb67ae85UL;
    state_[2] = 0x3c6ef372UL;
    state_[3] = 0xa54ff53aUL;
    state_[4] = 0x510e527fUL;
    state_[5] = 0x9b05688cUL;
    state_[6] = 0x1f83d9abUL;
    state_[7] = 0x5be0cd19UL;
    totalBits_ = 0;
    bufLen_ = 0;
}

void Sha256Hasher::processBlock(const uint8_t block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
               (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
               (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
               static_cast<uint32_t>(block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
    uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];

    for (int i = 0; i < 64; ++i) {
        const uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t t1 = h + S1 + ch + kSha256K[i] + w[i];
        const uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = S0 + maj;

        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    state_[0] += a; state_[1] += b; state_[2] += c; state_[3] += d;
    state_[4] += e; state_[5] += f; state_[6] += g; state_[7] += h;
}

void Sha256Hasher::update(const uint8_t* data, size_t len) {
    if (!data || len == 0) return;
    totalBits_ += static_cast<uint64_t>(len) * 8ULL;

    size_t off = 0;
    if (bufLen_ > 0) {
        const size_t take = (len < (64 - bufLen_)) ? len : (64 - bufLen_);
        std::memcpy(buffer_ + bufLen_, data, take);
        bufLen_ += take;
        off += take;
        if (bufLen_ == 64) {
            processBlock(buffer_);
            bufLen_ = 0;
        }
    }
    while (off + 64 <= len) {
        processBlock(data + off);
        off += 64;
    }
    if (off < len) {
        bufLen_ = len - off;
        std::memcpy(buffer_, data + off, bufLen_);
    }
}

void Sha256Hasher::finish(uint8_t outHash[kSha256Bytes]) {
    buffer_[bufLen_++] = 0x80;
    if (bufLen_ > 56) {
        while (bufLen_ < 64) buffer_[bufLen_++] = 0;
        processBlock(buffer_);
        bufLen_ = 0;
    }
    while (bufLen_ < 56) buffer_[bufLen_++] = 0;
    for (int i = 0; i < 8; ++i) {
        buffer_[56 + i] = static_cast<uint8_t>((totalBits_ >> (56 - 8 * i)) & 0xFF);
    }
    processBlock(buffer_);
    for (int i = 0; i < 8; ++i) {
        outHash[i * 4 + 0] = static_cast<uint8_t>((state_[i] >> 24) & 0xFF);
        outHash[i * 4 + 1] = static_cast<uint8_t>((state_[i] >> 16) & 0xFF);
        outHash[i * 4 + 2] = static_cast<uint8_t>((state_[i] >> 8) & 0xFF);
        outHash[i * 4 + 3] = static_cast<uint8_t>(state_[i] & 0xFF);
    }
}

// ---------------- OtaChunkTracker ----------------

bool OtaChunkTracker::init(uint32_t sessionId, uint32_t totalBytes, uint16_t totalChunks, uint8_t chunkSize) {
    if (sessionId == 0 || totalBytes == 0 || totalBytes > kMaxPoleOtaBytes ||
        totalChunks == 0 || totalChunks > kMaxOtaChunks || chunkSize == 0) {
        return false;
    }
    active_        = true;
    sessionId_     = sessionId;
    totalBytes_    = totalBytes;
    totalChunks_   = totalChunks;
    receivedCount_ = 0;
    chunkSize_     = chunkSize;
    bitmap_.assign((totalChunks + 7) / 8, 0);
    return true;
}

void OtaChunkTracker::reset() {
    active_ = false;
    sessionId_ = 0;
    totalBytes_ = 0;
    totalChunks_ = 0;
    receivedCount_ = 0;
    bitmap_.clear();
}

bool OtaChunkTracker::isChunkReceived(uint16_t index) const {
    if (!active_ || index >= totalChunks_) return false;
    return (bitmap_[index / 8] & (1U << (index % 8))) != 0;
}

bool OtaChunkTracker::markChunkReceived(uint16_t index) {
    if (!active_ || index >= totalChunks_) return false;
    const uint8_t mask = static_cast<uint8_t>(1U << (index % 8));
    if ((bitmap_[index / 8] & mask) == 0) {
        bitmap_[index / 8] |= mask;
        ++receivedCount_;
        return true;
    }
    return false;
}

bool OtaChunkTracker::findNextMissing(uint16_t& outIndex) const {
    if (!active_) return false;
    for (uint16_t i = 0; i < totalChunks_; ++i) {
        if (!isChunkReceived(i)) {
            outIndex = i;
            return true;
        }
    }
    return false;
}

// ---------------- OtaCampaignManager ----------------

bool OtaCampaignManager::startCampaign(const std::vector<OtaPoleJob>& targets,
                                       uint32_t totalBytes,
                                       uint16_t totalChunks,
                                       const uint8_t sha256[kSha256Bytes],
                                       uint32_t nowMs) {
    if (targets.empty() || totalBytes == 0 || totalChunks == 0 || !sha256) {
        return false;
    }
    jobs_ = targets;
    activeIdx_ = 0;
    stagedTotalBytes_ = totalBytes;
    stagedTotalChunks_ = totalChunks;
    std::memcpy(stagedSha256_, sha256, kSha256Bytes);

    for (size_t i = 0; i < jobs_.size(); ++i) {
        jobs_[i].sessionId       = nextSessionId_++;
        jobs_[i].totalChunks     = totalChunks;
        jobs_[i].confirmedChunks = 0;
        jobs_[i].nextChunkToSend = 0;
        jobs_[i].retries         = 0;
        jobs_[i].lastActivityMs  = nowMs;
        jobs_[i].state           = (i == 0) ? OtaJobState::SENDING_META : OtaJobState::QUEUED;
        jobs_[i].detail          = (i == 0) ? "Sending OTA metadata" : "Queued in campaign";
    }
    return true;
}

void OtaCampaignManager::abortCampaign(const std::string& reason) {
    for (auto& j : jobs_) {
        if (j.state != OtaJobState::CONFIRMED_UPDATED &&
            j.state != OtaJobState::FAILED &&
            j.state != OtaJobState::UNREACHABLE) {
            j.state = OtaJobState::FAILED;
            j.detail = reason;
        }
    }
}

bool OtaCampaignManager::isRunning() const {
    for (const auto& j : jobs_) {
        if (j.state == OtaJobState::QUEUED ||
            j.state == OtaJobState::SENDING_META ||
            j.state == OtaJobState::TRANSFERRING_CHUNKS ||
            j.state == OtaJobState::AWAITING_FINAL_VERIFY) {
            return true;
        }
    }
    return false;
}

OtaPoleJob* OtaCampaignManager::currentActiveJob() {
    while (activeIdx_ < jobs_.size()) {
        const auto st = jobs_[activeIdx_].state;
        if (st == OtaJobState::SENDING_META ||
            st == OtaJobState::TRANSFERRING_CHUNKS ||
            st == OtaJobState::AWAITING_FINAL_VERIFY ||
            st == OtaJobState::QUEUED) {
            if (st == OtaJobState::QUEUED) {
                jobs_[activeIdx_].state = OtaJobState::SENDING_META;
            }
            return &jobs_[activeIdx_];
        }
        ++activeIdx_;
    }
    return nullptr;
}

void OtaCampaignManager::advanceToNextJob(uint32_t nowMs) {
    ++activeIdx_;
    if (activeIdx_ < jobs_.size() && jobs_[activeIdx_].state == OtaJobState::QUEUED) {
        jobs_[activeIdx_].state = OtaJobState::SENDING_META;
        jobs_[activeIdx_].retries = 0;
        jobs_[activeIdx_].lastActivityMs = nowMs;
        jobs_[activeIdx_].detail = "Sending OTA metadata";
    }
}

bool OtaCampaignManager::handlePoleStatus(const OtaStatusPlain& st,
                                          uint32_t nowMs,
                                          std::string& outSummaryEvent) {
    OtaPoleJob* matched = nullptr;
    for (auto& j : jobs_) {
        if (j.poleId == st.poleId && j.sessionId == st.sessionId) {
            matched = &j;
            break;
        }
    }
    if (!matched) {
        return false;
    }

    matched->lastActivityMs = nowMs;
    matched->retries = 0;
    matched->confirmedChunks = st.receivedChunks;

    const auto code = static_cast<OtaPoleStatusCode>(st.statusCode);
    switch (code) {
        case OtaPoleStatusCode::META_ACK:
            matched->state = OtaJobState::TRANSFERRING_CHUNKS;
            matched->nextChunkToSend = st.nextMissingChunk;
            matched->detail = "Metadata accepted; transferring chunks";
            return true;

        case OtaPoleStatusCode::MISSING_CHUNK_REQ:
            matched->state = OtaJobState::TRANSFERRING_CHUNKS;
            matched->nextChunkToSend = st.nextMissingChunk;
            matched->detail = "Retransmitting missing chunk #" + std::to_string(st.nextMissingChunk);
            return true;

        case OtaPoleStatusCode::READY_TO_REBOOT:
            matched->state = OtaJobState::AWAITING_FINAL_VERIFY;
            matched->confirmedChunks = matched->totalChunks;
            matched->detail = "SHA-256 verified; Pole rebooting to verify";
            outSummaryEvent = matched->poleName + ": firmware verified, rebooting to confirm...";
            return true;

        case OtaPoleStatusCode::INSTALLED_VERIFIED:
            matched->state = OtaJobState::CONFIRMED_UPDATED;
            matched->confirmedChunks = matched->totalChunks;
            matched->detail = "OTA Installed & Post-Reboot Verified";
            outSummaryEvent = matched->poleName + ": OTA CONFIRMED & verified after reboot.";
            advanceToNextJob(nowMs);
            return true;

        case OtaPoleStatusCode::FAILED_HASH_MISMATCH:
        case OtaPoleStatusCode::FAILED_BAD_IMAGE:
        case OtaPoleStatusCode::FAILED_FLASH_WRITE:
        case OtaPoleStatusCode::REJECTED_TARGET:
        case OtaPoleStatusCode::REJECTED_SECURITY:
        case OtaPoleStatusCode::ROLLBACK_DETECTED:
            matched->state = OtaJobState::FAILED;
            matched->detail = "Pole rejected/failed OTA (code=" + std::to_string(st.statusCode) + ")";
            outSummaryEvent = matched->poleName + ": " + matched->detail;
            advanceToNextJob(nowMs);
            return true;

        default:
            return false;
    }
}

std::vector<OtaPoleJob> OtaCampaignManager::checkTimeouts(uint32_t nowMs) {
    std::vector<OtaPoleJob> finishedErrors;
    OtaPoleJob* job = currentActiveJob();
    if (!job) return finishedErrors;

    const uint32_t limitMs = (job->state == OtaJobState::AWAITING_FINAL_VERIFY)
        ? kRebootVerifyTimeoutMs
        : kStepTimeoutMs;

    if (nowMs - job->lastActivityMs < limitMs) {
        return finishedErrors;
    }

    job->lastActivityMs = nowMs;
    if (job->state == OtaJobState::AWAITING_FINAL_VERIFY) {
        job->state = OtaJobState::FAILED;
        job->detail = "Post-reboot OTA verification timed out (possible rollback)";
        finishedErrors.push_back(*job);
        advanceToNextJob(nowMs);
        return finishedErrors;
    }

    if (++job->retries >= kMaxRetriesPerStep) {
        job->state = OtaJobState::UNREACHABLE;
        job->detail = "Pole unreachable / OTA transfer stalled";
        finishedErrors.push_back(*job);
        advanceToNextJob(nowMs);
    }
    return finishedErrors;
}

const char* OtaCampaignManager::jobStateToString(OtaJobState st) {
    switch (st) {
        case OtaJobState::QUEUED:                return "Queued";
        case OtaJobState::SENDING_META:          return "Sending Metadata";
        case OtaJobState::TRANSFERRING_CHUNKS:   return "Transferring Chunks";
        case OtaJobState::AWAITING_FINAL_VERIFY: return "Awaiting Reboot Verification";
        case OtaJobState::CONFIRMED_UPDATED:     return "Confirmed Updated";
        case OtaJobState::UNREACHABLE:           return "Unreachable";
        case OtaJobState::FAILED:
        default:                                 return "Failed";
    }
}

} // namespace ota
} // namespace mscb
