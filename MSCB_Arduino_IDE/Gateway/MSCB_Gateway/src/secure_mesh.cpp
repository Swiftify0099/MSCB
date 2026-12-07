#include "secure_mesh.h"

#include <cctype>
#include <cstdio>
#include <cstring>

#if !defined(MSCB_NATIVE_TEST)
#if defined(__has_include) && __has_include("mbedtls/gcm.h")
#include "mbedtls/gcm.h"
#define MSCB_USE_LEGACY_MBEDTLS_GCM 1
#elif defined(__has_include) && __has_include("psa/crypto.h")
#include "psa/crypto.h"
#include <vector>
#define MSCB_USE_PSA_GCM 1
#else
#error "No ESP32 AES-GCM header found (expected mbedtls/gcm.h or psa/crypto.h)"
#endif
#endif

namespace mscb {
namespace security {

namespace {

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

#if defined(MSCB_NATIVE_TEST)
// Standard NIST FIPS-197 AES-128 + SP 800-38D GCM for host unit testing only.
// ESP32 / ESP32-S3 targets compile against Espressif's mbedTLS `mbedtls_gcm_*`.

constexpr uint8_t kSbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

constexpr uint8_t kRcon[11] = {0x00,0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36};

uint8_t xtime(uint8_t x) {
    return static_cast<uint8_t>((x << 1) ^ ((x & 0x80) ? 0x1b : 0x00));
}

void aes128KeyExpand(const uint8_t key[16], uint8_t rk[176]) {
    std::memcpy(rk, key, 16);
    for (int i = 4; i < 44; ++i) {
        uint8_t t[4];
        std::memcpy(t, rk + (i - 1) * 4, 4);
        if (i % 4 == 0) {
            const uint8_t tmp = t[0];
            t[0] = static_cast<uint8_t>(kSbox[t[1]] ^ kRcon[i / 4]);
            t[1] = kSbox[t[2]];
            t[2] = kSbox[t[3]];
            t[3] = kSbox[tmp];
        }
        for (int j = 0; j < 4; ++j) {
            rk[i * 4 + j] = static_cast<uint8_t>(rk[(i - 4) * 4 + j] ^ t[j]);
        }
    }
}

void aes128EncryptBlock(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    for (int i = 0; i < 16; ++i) s[i] = static_cast<uint8_t>(in[i] ^ rk[i]);

    for (int round = 1; round <= 10; ++round) {
        for (int i = 0; i < 16; ++i) s[i] = kSbox[s[i]];

        uint8_t t[16];
        // ShiftRows
        t[0]=s[0];  t[1]=s[5];  t[2]=s[10]; t[3]=s[15];
        t[4]=s[4];  t[5]=s[9];  t[6]=s[14]; t[7]=s[3];
        t[8]=s[8];  t[9]=s[13]; t[10]=s[2]; t[11]=s[7];
        t[12]=s[12];t[13]=s[1]; t[14]=s[6]; t[15]=s[11];

        if (round < 10) {
            for (int c = 0; c < 4; ++c) {
                const uint8_t a0 = t[c*4+0], a1 = t[c*4+1], a2 = t[c*4+2], a3 = t[c*4+3];
                const uint8_t u = static_cast<uint8_t>(a0 ^ a1 ^ a2 ^ a3);
                s[c*4+0] = static_cast<uint8_t>(a0 ^ u ^ xtime(static_cast<uint8_t>(a0 ^ a1)));
                s[c*4+1] = static_cast<uint8_t>(a1 ^ u ^ xtime(static_cast<uint8_t>(a1 ^ a2)));
                s[c*4+2] = static_cast<uint8_t>(a2 ^ u ^ xtime(static_cast<uint8_t>(a2 ^ a3)));
                s[c*4+3] = static_cast<uint8_t>(a3 ^ u ^ xtime(static_cast<uint8_t>(a3 ^ a0)));
            }
        } else {
            std::memcpy(s, t, 16);
        }
        for (int i = 0; i < 16; ++i) s[i] ^= rk[round * 16 + i];
    }
    std::memcpy(out, s, 16);
}

void gf128Mul(const uint8_t X[16], const uint8_t Y[16], uint8_t Z[16]) {
    uint8_t V[16];
    std::memset(Z, 0, 16);
    std::memcpy(V, Y, 16);

    for (int i = 0; i < 16; ++i) {
        for (int bit = 7; bit >= 0; --bit) {
            if ((X[i] >> bit) & 1) {
                for (int k = 0; k < 16; ++k) Z[k] ^= V[k];
            }
            const bool lsb = (V[15] & 1) != 0;
            for (int k = 15; k > 0; --k) {
                V[k] = static_cast<uint8_t>((V[k] >> 1) | ((V[k - 1] & 1) << 7));
            }
            V[0] >>= 1;
            if (lsb) V[0] ^= 0xE1;
        }
    }
}

void ghashBlock(const uint8_t H[16], uint8_t state[16], const uint8_t block[16]) {
    for (int i = 0; i < 16; ++i) state[i] ^= block[i];
    uint8_t tmp[16];
    gf128Mul(state, H, tmp);
    std::memcpy(state, tmp, 16);
}

void ghashPadAndFeed(const uint8_t H[16], uint8_t state[16], const uint8_t* data, size_t len) {
    size_t off = 0;
    while (off + 16 <= len) {
        ghashBlock(H, state, data + off);
        off += 16;
    }
    if (off < len) {
        uint8_t blk[16]{};
        std::memcpy(blk, data + off, len - off);
        ghashBlock(H, state, blk);
    }
}

void writeU64Be(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<uint8_t>((v >> (56 - 8 * i)) & 0xFF);
    }
}

void inc32Be(uint8_t j[16]) {
    for (int i = 15; i >= 12; --i) {
        if (++j[i] != 0) break;
    }
}
#endif // MSCB_NATIVE_TEST

} // namespace

bool parseHexKey128(const std::string& hexStr, uint8_t outKey[kAes128KeyBytes]) {
    if (!outKey || hexStr.size() != kAes128KeyBytes * 2) {
        return false;
    }
    for (size_t i = 0; i < kAes128KeyBytes; ++i) {
        const char hi = hexStr[i * 2];
        const char lo = hexStr[i * 2 + 1];
        if (!std::isxdigit(static_cast<unsigned char>(hi)) ||
            !std::isxdigit(static_cast<unsigned char>(lo))) {
            return false;
        }
        auto nib = [](char c) -> uint8_t {
            if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
            if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(c - 'a' + 10);
            return static_cast<uint8_t>(c - 'A' + 10);
        };
        outKey[i] = static_cast<uint8_t>((nib(hi) << 4) | nib(lo));
    }
    return true;
}

std::string toHexKey128(const uint8_t key[kAes128KeyBytes]) {
    if (!key) return "";
    std::string out;
    out.reserve(kAes128KeyBytes * 2);
    for (size_t i = 0; i < kAes128KeyBytes; ++i) {
        char buf[4];
        std::snprintf(buf, sizeof(buf), "%02X", key[i]);
        out += buf;
    }
    return out;
}

std::string computeKeyFingerprint(const uint8_t key[kAes128KeyBytes]) {
    if (!key) return "NONE";
    uint8_t digest[kNonceKeyDigestBytes]{};
    computeMeshKeyDigest(key, digest);
    std::string out;
    out.reserve(16);
    for (size_t i = 0; i < 8; ++i) {
        char buf[4];
        std::snprintf(buf, sizeof(buf), "%02X", digest[i]);
        out += buf;
    }
    std::memset(digest, 0, sizeof(digest));
    return out;
}

std::string computeKeyFingerprintFromHex(const std::string& hexStr) {
    uint8_t key[kAes128KeyBytes]{};
    if (!parseHexKey128(hexStr, key)) {
        return "NONE";
    }
    const std::string fp = computeKeyFingerprint(key);
    std::memset(key, 0, sizeof(key));
    return fp;
}

void buildMeshAad(mesh::MeshMsgType msgType,
                  uint64_t originId,
                  uint64_t finalDestId,
                  uint8_t outAad[kAadBytes]) {
    outAad[0] = static_cast<uint8_t>(msgType);
    writeU64Le(outAad + 1, originId);
    writeU64Le(outAad + 9, finalDestId);
}

void SecureMeshCodec::setNonceStore(INonceStore* store) {
    nonceMgr_.setStore(store);
}

void SecureMeshCodec::setNonceBlockSize(uint64_t blockSize) {
    nonceMgr_.setBlockSize(blockSize);
}

bool SecureMeshCodec::setKey(const uint8_t key[kAes128KeyBytes]) {
    if (!key) return false;
    std::memcpy(key_, key, kAes128KeyBytes);
    keyConfigured_ = true;
    return true;
}

bool SecureMeshCodec::setKeyHex(const std::string& hexKey) {
    uint8_t parsed[kAes128KeyBytes];
    if (!parseHexKey128(hexKey, parsed)) {
        return false;
    }
    return setKey(parsed);
}

bool SecureMeshCodec::activateExistingKey(const uint8_t key[kAes128KeyBytes], uint64_t senderId) {
    clearKey();
    if (!key) return false;
    if (!nonceMgr_.initExistingKey(senderId, key)) {
        return false;
    }
    std::memcpy(key_, key, kAes128KeyBytes);
    keyConfigured_ = true;
    return true;
}

bool SecureMeshCodec::activateExistingKeyHex(const std::string& hexKey, uint64_t senderId) {
    uint8_t parsed[kAes128KeyBytes];
    if (!parseHexKey128(hexKey, parsed)) {
        clearKey();
        return false;
    }
    const bool ok = activateExistingKey(parsed, senderId);
    std::memset(parsed, 0, sizeof(parsed));
    return ok;
}

bool SecureMeshCodec::provisionNewKey(const uint8_t key[kAes128KeyBytes],
                                      uint64_t senderId,
                                      const uint8_t* previousKeyOrNull) {
    clearKey();
    if (!key) return false;
    if (!nonceMgr_.provisionNewKey(senderId, key, previousKeyOrNull)) {
        return false;
    }
    std::memcpy(key_, key, kAes128KeyBytes);
    keyConfigured_ = true;
    return true;
}

bool SecureMeshCodec::provisionNewKeyHex(const std::string& hexKey,
                                         uint64_t senderId,
                                         const std::string& previousHexKey) {
    uint8_t parsed[kAes128KeyBytes];
    if (!parseHexKey128(hexKey, parsed)) {
        clearKey();
        return false;
    }
    uint8_t prevParsed[kAes128KeyBytes];
    const uint8_t* prevPtr = nullptr;
    if (!previousHexKey.empty() && parseHexKey128(previousHexKey, prevParsed)) {
        prevPtr = prevParsed;
    }
    const bool ok = provisionNewKey(parsed, senderId, prevPtr);
    std::memset(parsed, 0, sizeof(parsed));
    std::memset(prevParsed, 0, sizeof(prevParsed));
    return ok;
}

void SecureMeshCodec::clearKey() {
    std::memset(key_, 0, sizeof(key_));
    keyConfigured_ = false;
    nonceMgr_.reset();
}

bool SecureMeshCodec::isKeyConfigured() const {
    return keyConfigured_ && nonceMgr_.isReady();
}

std::string SecureMeshCodec::keyFingerprint() const {
    if (!keyConfigured_) {
        return "NONE";
    }
    return computeKeyFingerprint(key_);
}

bool SecureMeshCodec::allocateNonce(uint64_t expectedSenderId, uint8_t outIv[kGcmIvBytes]) {
    if (!keyConfigured_ || !outIv) {
        return false;
    }
    return nonceMgr_.allocateNonce(expectedSenderId, outIv);
}

bool SecureMeshCodec::encryptGcm(const uint8_t iv[kGcmIvBytes],
                                 const uint8_t* aad,
                                 size_t aadLen,
                                 const uint8_t* plain,
                                 size_t plainLen,
                                 uint8_t* cipherOut,
                                 uint8_t tagOut[kGcmTagBytes]) const {
    if (!keyConfigured_ || !iv || !tagOut) return false;
    if (plainLen > 0 && (!plain || !cipherOut)) return false;

#if !defined(MSCB_NATIVE_TEST)
#if defined(MSCB_USE_LEGACY_MBEDTLS_GCM)
    mbedtls_gcm_context ctx;
    mbedtls_gcm_init(&ctx);
    int rc = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, key_, 128);
    if (rc == 0) {
        rc = mbedtls_gcm_crypt_and_tag(&ctx,
                                       MBEDTLS_GCM_ENCRYPT,
                                       plainLen,
                                       iv,
                                       kGcmIvBytes,
                                       aad,
                                       aadLen,
                                       plain,
                                       cipherOut,
                                       kGcmTagBytes,
                                       tagOut);
    }
    mbedtls_gcm_free(&ctx);
    return rc == 0;
#elif defined(MSCB_USE_PSA_GCM)
    if (psa_crypto_init() != PSA_SUCCESS) {
        return false;
    }
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attr, 128);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_ENCRYPT);
    psa_set_key_algorithm(&attr, PSA_ALG_GCM);

    mbedtls_svc_key_id_t keyId = MBEDTLS_SVC_KEY_ID_INIT;
    if (psa_import_key(&attr, key_, kAes128KeyBytes, &keyId) != PSA_SUCCESS) {
        psa_reset_key_attributes(&attr);
        return false;
    }
    psa_reset_key_attributes(&attr);

    std::vector<uint8_t> combined(plainLen + kGcmTagBytes, 0);
    size_t outLen = 0;
    const psa_status_t st = psa_aead_encrypt(
        keyId,
        PSA_ALG_GCM,
        iv,
        kGcmIvBytes,
        aad,
        aadLen,
        plain,
        plainLen,
        combined.data(),
        combined.size(),
        &outLen);
    psa_destroy_key(keyId);
    if (st != PSA_SUCCESS || outLen != plainLen + kGcmTagBytes) {
        return false;
    }
    if (plainLen > 0) {
        std::memcpy(cipherOut, combined.data(), plainLen);
    }
    std::memcpy(tagOut, combined.data() + plainLen, kGcmTagBytes);
    return true;
#endif
#else
    uint8_t rk[176];
    aes128KeyExpand(key_, rk);

    uint8_t zero[16]{};
    uint8_t H[16]{};
    aes128EncryptBlock(rk, zero, H);

    uint8_t j0[16]{};
    std::memcpy(j0, iv, kGcmIvBytes);
    j0[15] = 1;

    uint8_t ctr[16];
    std::memcpy(ctr, j0, 16);
    for (size_t off = 0; off < plainLen; off += 16) {
        inc32Be(ctr);
        uint8_t ks[16];
        aes128EncryptBlock(rk, ctr, ks);
        const size_t n = (plainLen - off < 16) ? (plainLen - off) : 16;
        for (size_t i = 0; i < n; ++i) {
            cipherOut[off + i] = static_cast<uint8_t>(plain[off + i] ^ ks[i]);
        }
    }

    uint8_t ghash[16]{};
    if (aadLen > 0 && aad) {
        ghashPadAndFeed(H, ghash, aad, aadLen);
    }
    if (plainLen > 0) {
        ghashPadAndFeed(H, ghash, cipherOut, plainLen);
    }
    uint8_t lenBlk[16];
    writeU64Be(lenBlk + 0, static_cast<uint64_t>(aadLen) * 8ULL);
    writeU64Be(lenBlk + 8, static_cast<uint64_t>(plainLen) * 8ULL);
    ghashBlock(H, ghash, lenBlk);

    uint8_t s0[16];
    aes128EncryptBlock(rk, j0, s0);
    for (int i = 0; i < 16; ++i) {
        tagOut[i] = static_cast<uint8_t>(ghash[i] ^ s0[i]);
    }
    return true;
#endif
}

bool SecureMeshCodec::decryptGcm(const uint8_t iv[kGcmIvBytes],
                                 const uint8_t* aad,
                                 size_t aadLen,
                                 const uint8_t* cipher,
                                 size_t cipherLen,
                                 const uint8_t tag[kGcmTagBytes],
                                 uint8_t* plainOut) const {
    if (!keyConfigured_ || !iv || !tag) return false;
    if (cipherLen > 0 && (!cipher || !plainOut)) return false;

#if !defined(MSCB_NATIVE_TEST)
#if defined(MSCB_USE_LEGACY_MBEDTLS_GCM)
    mbedtls_gcm_context ctx;
    mbedtls_gcm_init(&ctx);
    int rc = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, key_, 128);
    if (rc == 0) {
        rc = mbedtls_gcm_auth_decrypt(&ctx,
                                      cipherLen,
                                      iv,
                                      kGcmIvBytes,
                                      aad,
                                      aadLen,
                                      tag,
                                      kGcmTagBytes,
                                      cipher,
                                      plainOut);
    }
    mbedtls_gcm_free(&ctx);
    return rc == 0;
#elif defined(MSCB_USE_PSA_GCM)
    if (psa_crypto_init() != PSA_SUCCESS) {
        return false;
    }
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attr, 128);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attr, PSA_ALG_GCM);

    mbedtls_svc_key_id_t keyId = MBEDTLS_SVC_KEY_ID_INIT;
    if (psa_import_key(&attr, key_, kAes128KeyBytes, &keyId) != PSA_SUCCESS) {
        psa_reset_key_attributes(&attr);
        return false;
    }
    psa_reset_key_attributes(&attr);

    std::vector<uint8_t> combined(cipherLen + kGcmTagBytes, 0);
    if (cipherLen > 0) {
        std::memcpy(combined.data(), cipher, cipherLen);
    }
    std::memcpy(combined.data() + cipherLen, tag, kGcmTagBytes);

    uint8_t dummyPlain = 0;
    uint8_t* outPtr = (cipherLen > 0) ? plainOut : &dummyPlain;
    size_t outLen = 0;
    const psa_status_t st = psa_aead_decrypt(
        keyId,
        PSA_ALG_GCM,
        iv,
        kGcmIvBytes,
        aad,
        aadLen,
        combined.data(),
        combined.size(),
        outPtr,
        cipherLen,
        &outLen);
    psa_destroy_key(keyId);
    return (st == PSA_SUCCESS) && (outLen == cipherLen);
#endif
#else
    uint8_t rk[176];
    aes128KeyExpand(key_, rk);

    uint8_t zero[16]{};
    uint8_t H[16]{};
    aes128EncryptBlock(rk, zero, H);

    uint8_t j0[16]{};
    std::memcpy(j0, iv, kGcmIvBytes);
    j0[15] = 1;

    uint8_t ghash[16]{};
    if (aadLen > 0 && aad) {
        ghashPadAndFeed(H, ghash, aad, aadLen);
    }
    if (cipherLen > 0) {
        ghashPadAndFeed(H, ghash, cipher, cipherLen);
    }
    uint8_t lenBlk[16];
    writeU64Be(lenBlk + 0, static_cast<uint64_t>(aadLen) * 8ULL);
    writeU64Be(lenBlk + 8, static_cast<uint64_t>(cipherLen) * 8ULL);
    ghashBlock(H, ghash, lenBlk);

    uint8_t s0[16];
    aes128EncryptBlock(rk, j0, s0);
    uint8_t expectedTag[16];
    for (int i = 0; i < 16; ++i) {
        expectedTag[i] = static_cast<uint8_t>(ghash[i] ^ s0[i]);
    }

    // Constant-time tag comparison
    uint8_t diff = 0;
    for (int i = 0; i < 16; ++i) {
        diff |= static_cast<uint8_t>(expectedTag[i] ^ tag[i]);
    }
    if (diff != 0) {
        return false;
    }

    uint8_t ctr[16];
    std::memcpy(ctr, j0, 16);
    for (size_t off = 0; off < cipherLen; off += 16) {
        inc32Be(ctr);
        uint8_t ks[16];
        aes128EncryptBlock(rk, ctr, ks);
        const size_t n = (cipherLen - off < 16) ? (cipherLen - off) : 16;
        for (size_t i = 0; i < n; ++i) {
            plainOut[off + i] = static_cast<uint8_t>(cipher[off + i] ^ ks[i]);
        }
    }
    return true;
#endif
}

bool SecureMeshCodec::sealRelayCommand(const RelayCommandPlain& cmd,
                                       uint64_t originId,
                                       uint64_t finalDestId,
                                       uint8_t* outBuf,
                                       size_t maxOut,
                                       uint8_t& outLen) {
    constexpr size_t kPlainLen = 18;
    constexpr size_t kTotalLen = kGcmIvBytes + kPlainLen + kGcmTagBytes; // 46 bytes
    if (!outBuf || maxOut < kTotalLen || !keyConfigured_) {
        return false;
    }

    uint8_t plain[kPlainLen];
    writeU64Le(plain + 0, cmd.targetPoleId);
    writeU32Le(plain + 8, cmd.commandId);
    writeU32Le(plain + 12, cmd.seq);
    plain[16] = cmd.action;
    plain[17] = cmd.scope;

    uint8_t iv[kGcmIvBytes];
    if (!allocateNonce(originId, iv)) {
        return false;
    }

    uint8_t aad[kAadBytes];
    buildMeshAad(mesh::MeshMsgType::RELAY_CMD, originId, finalDestId, aad);

    uint8_t* cipherDst = outBuf + kGcmIvBytes;
    uint8_t* tagDst    = outBuf + kGcmIvBytes + kPlainLen;
    std::memcpy(outBuf, iv, kGcmIvBytes);
    if (!encryptGcm(iv, aad, sizeof(aad), plain, kPlainLen, cipherDst, tagDst)) {
        return false;
    }
    outLen = static_cast<uint8_t>(kTotalLen);
    return true;
}

bool SecureMeshCodec::openRelayCommand(const uint8_t* inBuf,
                                       size_t inLen,
                                       uint64_t originId,
                                       uint64_t finalDestId,
                                       RelayCommandPlain& outCmd) const {
    constexpr size_t kPlainLen = 18;
    constexpr size_t kTotalLen = kGcmIvBytes + kPlainLen + kGcmTagBytes;
    if (!inBuf || inLen != kTotalLen || !keyConfigured_) {
        return false;
    }

    uint8_t aad[kAadBytes];
    buildMeshAad(mesh::MeshMsgType::RELAY_CMD, originId, finalDestId, aad);

    uint8_t plain[kPlainLen];
    if (!decryptGcm(inBuf,
                    aad,
                    sizeof(aad),
                    inBuf + kGcmIvBytes,
                    kPlainLen,
                    inBuf + kGcmIvBytes + kPlainLen,
                    plain)) {
        return false;
    }

    outCmd.targetPoleId = readU64Le(plain + 0);
    outCmd.commandId    = readU32Le(plain + 8);
    outCmd.seq          = readU32Le(plain + 12);
    outCmd.action       = plain[16];
    outCmd.scope        = plain[17];
    return true;
}

bool SecureMeshCodec::sealRelayAck(const RelayAckPlain& ack,
                                   uint64_t originId,
                                   uint64_t finalDestId,
                                   uint8_t* outBuf,
                                   size_t maxOut,
                                   uint8_t& outLen) {
    constexpr size_t kPlainLen = 24;
    constexpr size_t kTotalLen = kGcmIvBytes + kPlainLen + kGcmTagBytes; // 52 bytes
    if (!outBuf || maxOut < kTotalLen || !keyConfigured_) {
        return false;
    }

    uint8_t plain[kPlainLen];
    writeU64Le(plain + 0, ack.poleId);
    writeU32Le(plain + 8, ack.commandId);
    writeU32Le(plain + 12, ack.seq);
    plain[16] = ack.execStatus;
    plain[17] = ack.actualRelayState;
    plain[18] = ack.gpioReadback;
    plain[19] = ack.hopCount;
    writeU32Le(plain + 20, ack.lastExecSeq);

    uint8_t iv[kGcmIvBytes];
    if (!allocateNonce(originId, iv)) {
        return false;
    }

    uint8_t aad[kAadBytes];
    buildMeshAad(mesh::MeshMsgType::RELAY_ACK, originId, finalDestId, aad);

    uint8_t* cipherDst = outBuf + kGcmIvBytes;
    uint8_t* tagDst    = outBuf + kGcmIvBytes + kPlainLen;
    std::memcpy(outBuf, iv, kGcmIvBytes);
    if (!encryptGcm(iv, aad, sizeof(aad), plain, kPlainLen, cipherDst, tagDst)) {
        return false;
    }
    outLen = static_cast<uint8_t>(kTotalLen);
    return true;
}

bool SecureMeshCodec::openRelayAck(const uint8_t* inBuf,
                                   size_t inLen,
                                   uint64_t originId,
                                   uint64_t finalDestId,
                                   RelayAckPlain& outAck) const {
    constexpr size_t kPlainLen = 24;
    constexpr size_t kTotalLen = kGcmIvBytes + kPlainLen + kGcmTagBytes;
    if (!inBuf || inLen != kTotalLen || !keyConfigured_) {
        return false;
    }

    uint8_t aad[kAadBytes];
    buildMeshAad(mesh::MeshMsgType::RELAY_ACK, originId, finalDestId, aad);

    uint8_t plain[kPlainLen];
    if (!decryptGcm(inBuf,
                    aad,
                    sizeof(aad),
                    inBuf + kGcmIvBytes,
                    kPlainLen,
                    inBuf + kGcmIvBytes + kPlainLen,
                    plain)) {
        return false;
    }

    outAck.poleId           = readU64Le(plain + 0);
    outAck.commandId        = readU32Le(plain + 8);
    outAck.seq              = readU32Le(plain + 12);
    outAck.execStatus       = plain[16];
    outAck.actualRelayState = plain[17];
    outAck.gpioReadback     = plain[18];
    outAck.hopCount         = plain[19];
    outAck.lastExecSeq      = readU32Le(plain + 20);
    return true;
}

bool SecureMeshCodec::sealScheduleSet(const ScheduleSetPlain& sched,
                                      uint64_t originId,
                                      uint64_t finalDestId,
                                      uint8_t* outBuf,
                                      size_t maxOut,
                                      uint8_t& outLen) {
    constexpr size_t kPlainLen = 17;
    constexpr size_t kTotalLen = kGcmIvBytes + kPlainLen + kGcmTagBytes; // 45 bytes
    if (!outBuf || maxOut < kTotalLen || !keyConfigured_) {
        return false;
    }
    uint8_t plain[kPlainLen];
    writeU64Le(plain + 0, sched.targetPoleId);
    writeU32Le(plain + 8, sched.scheduleSeq);
    plain[12] = sched.enabled;
    plain[13] = sched.onHour;
    plain[14] = sched.onMinute;
    plain[15] = sched.offHour;
    plain[16] = sched.offMinute;

    uint8_t iv[kGcmIvBytes];
    if (!allocateNonce(originId, iv)) {
        return false;
    }
    uint8_t aad[kAadBytes];
    buildMeshAad(mesh::MeshMsgType::SCHEDULE_SET, originId, finalDestId, aad);

    std::memcpy(outBuf, iv, kGcmIvBytes);
    if (!encryptGcm(iv, aad, sizeof(aad), plain, kPlainLen,
                    outBuf + kGcmIvBytes, outBuf + kGcmIvBytes + kPlainLen)) {
        return false;
    }
    outLen = static_cast<uint8_t>(kTotalLen);
    return true;
}

bool SecureMeshCodec::openScheduleSet(const uint8_t* inBuf,
                                      size_t inLen,
                                      uint64_t originId,
                                      uint64_t finalDestId,
                                      ScheduleSetPlain& outSched) const {
    constexpr size_t kPlainLen = 17;
    constexpr size_t kTotalLen = kGcmIvBytes + kPlainLen + kGcmTagBytes;
    if (!inBuf || inLen != kTotalLen || !keyConfigured_) {
        return false;
    }
    uint8_t aad[kAadBytes];
    buildMeshAad(mesh::MeshMsgType::SCHEDULE_SET, originId, finalDestId, aad);
    uint8_t plain[kPlainLen];
    if (!decryptGcm(inBuf, aad, sizeof(aad),
                    inBuf + kGcmIvBytes, kPlainLen,
                    inBuf + kGcmIvBytes + kPlainLen, plain)) {
        return false;
    }
    outSched.targetPoleId = readU64Le(plain + 0);
    outSched.scheduleSeq  = readU32Le(plain + 8);
    outSched.enabled      = plain[12];
    outSched.onHour       = plain[13];
    outSched.onMinute     = plain[14];
    outSched.offHour      = plain[15];
    outSched.offMinute    = plain[16];
    return true;
}

bool SecureMeshCodec::sealScheduleAck(const ScheduleAckPlain& ack,
                                      uint64_t originId,
                                      uint64_t finalDestId,
                                      uint8_t* outBuf,
                                      size_t maxOut,
                                      uint8_t& outLen) {
    constexpr size_t kPlainLen = 18;
    constexpr size_t kTotalLen = kGcmIvBytes + kPlainLen + kGcmTagBytes; // 46 bytes
    if (!outBuf || maxOut < kTotalLen || !keyConfigured_) {
        return false;
    }
    uint8_t plain[kPlainLen];
    writeU64Le(plain + 0, ack.poleId);
    writeU32Le(plain + 8, ack.scheduleSeq);
    plain[12] = ack.status;
    plain[13] = ack.enabled;
    plain[14] = ack.onHour;
    plain[15] = ack.onMinute;
    plain[16] = ack.offHour;
    plain[17] = ack.offMinute;

    uint8_t iv[kGcmIvBytes];
    if (!allocateNonce(originId, iv)) {
        return false;
    }
    uint8_t aad[kAadBytes];
    buildMeshAad(mesh::MeshMsgType::SCHEDULE_ACK, originId, finalDestId, aad);

    std::memcpy(outBuf, iv, kGcmIvBytes);
    if (!encryptGcm(iv, aad, sizeof(aad), plain, kPlainLen,
                    outBuf + kGcmIvBytes, outBuf + kGcmIvBytes + kPlainLen)) {
        return false;
    }
    outLen = static_cast<uint8_t>(kTotalLen);
    return true;
}

bool SecureMeshCodec::openScheduleAck(const uint8_t* inBuf,
                                      size_t inLen,
                                      uint64_t originId,
                                      uint64_t finalDestId,
                                      ScheduleAckPlain& outAck) const {
    constexpr size_t kPlainLen = 18;
    constexpr size_t kTotalLen = kGcmIvBytes + kPlainLen + kGcmTagBytes;
    if (!inBuf || inLen != kTotalLen || !keyConfigured_) {
        return false;
    }
    uint8_t aad[kAadBytes];
    buildMeshAad(mesh::MeshMsgType::SCHEDULE_ACK, originId, finalDestId, aad);
    uint8_t plain[kPlainLen];
    if (!decryptGcm(inBuf, aad, sizeof(aad),
                    inBuf + kGcmIvBytes, kPlainLen,
                    inBuf + kGcmIvBytes + kPlainLen, plain)) {
        return false;
    }
    outAck.poleId      = readU64Le(plain + 0);
    outAck.scheduleSeq = readU32Le(plain + 8);
    outAck.status      = plain[12];
    outAck.enabled     = plain[13];
    outAck.onHour      = plain[14];
    outAck.onMinute    = plain[15];
    outAck.offHour     = plain[16];
    outAck.offMinute   = plain[17];
    return true;
}

} // namespace security
} // namespace mscb
