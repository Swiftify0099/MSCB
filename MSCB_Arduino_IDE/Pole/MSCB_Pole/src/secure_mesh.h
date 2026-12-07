#pragma once

/**
 * @file secure_mesh.h
 * @brief Authenticated encryption (AES-128-GCM) for Gateway <-> Pole commands and ACKs.
 *
 * - ESP32 / ESP32-S3 targets use Espressif hardware-accelerated mbedTLS (`mbedtls/gcm.h`).
 * - Host `MSCB_NATIVE_TEST` builds use standard NIST FIPS-197 + SP 800-38D AES-128-GCM
 *   verified against official NIST test vectors in `test_phase3`.
 * - Associated Data (AAD) binds `msgType`, `originId`, and `finalDestId` so
 *   intermediate mesh forwarders cannot tamper with destination or authority.
 */

#include <stddef.h>
#include <stdint.h>
#include <string>

#include "mesh_protocol.h"
#include "nonce_manager.h"

namespace mscb {
namespace security {

constexpr size_t kAes128KeyBytes = 16;
constexpr size_t kGcmIvBytes     = 12;
constexpr size_t kGcmTagBytes    = 16;
constexpr size_t kAadBytes       = 17; // msgType(1) + originId(8) + finalDestId(8)

struct RelayCommandPlain {
    uint64_t targetPoleId = 0;
    uint32_t commandId    = 0;
    uint32_t seq          = 0;
    uint8_t  action       = 0; // 1 = ON, 0 = OFF
    uint8_t  scope        = 0; // 0 = INDIVIDUAL, 1 = BRANCH, 2 = ALL
};

struct RelayAckPlain {
    uint64_t poleId           = 0;
    uint32_t commandId        = 0;
    uint32_t seq              = 0;
    uint8_t  execStatus       = 0; // 0=OK, 1=REJECTED_STALE_SEQ, 2=REJECTED_TARGET, 3=RELAY_UNCONFIGURED, 4=INVALID_GPIO
    uint8_t  actualRelayState = 2; // 0=OFF, 1=ON, 2=UNKNOWN
    uint8_t  gpioReadback     = 0xFF;
    uint8_t  hopCount         = 0;
    uint32_t lastExecSeq      = 0; // Pole highestProcessedSeq_ for STALE_SEQ resync
};

struct ScheduleSetPlain {
    uint64_t targetPoleId = 0;
    uint32_t scheduleSeq  = 0;
    uint8_t  enabled      = 0;
    uint8_t  onHour       = 18;
    uint8_t  onMinute     = 0;
    uint8_t  offHour      = 6;
    uint8_t  offMinute    = 0;
};

struct ScheduleAckPlain {
    uint64_t poleId       = 0;
    uint32_t scheduleSeq  = 0;
    uint8_t  status       = 0; // 0=OK, 1=REJECTED_STALE_SEQ, 2=REJECTED_TARGET, 3=INVALID_TIME
    uint8_t  enabled      = 0;
    uint8_t  onHour       = 0;
    uint8_t  onMinute     = 0;
    uint8_t  offHour      = 0;
    uint8_t  offMinute    = 0;
};

enum class AckExecStatus : uint8_t {
    OK                     = 0,
    REJECTED_STALE_SEQ     = 1,
    REJECTED_TARGET        = 2,
    RELAY_UNCONFIGURED     = 3,
    INVALID_GPIO           = 4,
    GPIO_READBACK_MISMATCH = 5
};

enum class RelayOutputState : uint8_t {
    OFF     = 0,
    ON      = 1,
    UNKNOWN = 2
};

bool parseHexKey128(const std::string& hexStr, uint8_t outKey[kAes128KeyBytes]);
std::string toHexKey128(const uint8_t key[kAes128KeyBytes]);
// Safe one-way SHA-256 derived key fingerprint (first 8 bytes / 16 uppercase hex chars; never exposes secret)
std::string computeKeyFingerprint(const uint8_t key[kAes128KeyBytes]);
std::string computeKeyFingerprintFromHex(const std::string& hexStr);

void buildMeshAad(mesh::MeshMsgType msgType,
                  uint64_t originId,
                  uint64_t finalDestId,
                  uint8_t outAad[kAadBytes]);

class SecureMeshCodec {
public:
    SecureMeshCodec() = default;

    SecureMeshCodec(const SecureMeshCodec&) = delete;
    SecureMeshCodec& operator=(const SecureMeshCodec&) = delete;

    void setNonceStore(INonceStore* store);
    void setNonceBlockSize(uint64_t blockSize);

    // Low-level key setter for raw NIST SP 800-38D vector tests (does NOT enable seal*() / allocateNonce())
    bool setKey(const uint8_t key[kAes128KeyBytes]);
    bool setKeyHex(const std::string& hexKey);

    // Reboot-safe key activation / provisioning bound to persistent NonceManager
    bool activateExistingKey(const uint8_t key[kAes128KeyBytes], uint64_t senderId);
    bool activateExistingKeyHex(const std::string& hexKey, uint64_t senderId);
    bool provisionNewKey(const uint8_t key[kAes128KeyBytes],
                         uint64_t senderId,
                         const uint8_t* previousKeyOrNull = nullptr);
    bool provisionNewKeyHex(const std::string& hexKey,
                            uint64_t senderId,
                            const std::string& previousHexKey = "");

    void clearKey();
    bool isKeyConfigured() const;
    bool hasRawKey() const { return keyConfigured_; }
    std::string keyFingerprint() const;
    NonceManagerStatus nonceStatus() const { return nonceMgr_.status(); }
    const NonceManager& nonceManager() const { return nonceMgr_; }

    // Central fail-closed nonce allocation shared by all AES-GCM seal*() callers
    bool allocateNonce(uint64_t expectedSenderId, uint8_t outIv[kGcmIvBytes]);

    // Low-level AES-128-GCM primitives (also tested directly against NIST vectors)
    bool encryptGcm(const uint8_t iv[kGcmIvBytes],
                    const uint8_t* aad,
                    size_t aadLen,
                    const uint8_t* plain,
                    size_t plainLen,
                    uint8_t* cipherOut,
                    uint8_t tagOut[kGcmTagBytes]) const;

    bool decryptGcm(const uint8_t iv[kGcmIvBytes],
                    const uint8_t* aad,
                    size_t aadLen,
                    const uint8_t* cipher,
                    size_t cipherLen,
                    const uint8_t tag[kGcmTagBytes],
                    uint8_t* plainOut) const;

    // Sealed command/ACK packet payload helpers: [IV(12)][Ciphertext][Tag(16)]
    bool sealRelayCommand(const RelayCommandPlain& cmd,
                          uint64_t originId,
                          uint64_t finalDestId,
                          uint8_t* outBuf,
                          size_t maxOut,
                          uint8_t& outLen);

    bool openRelayCommand(const uint8_t* inBuf,
                          size_t inLen,
                          uint64_t originId,
                          uint64_t finalDestId,
                          RelayCommandPlain& outCmd) const;

    bool sealRelayAck(const RelayAckPlain& ack,
                      uint64_t originId,
                      uint64_t finalDestId,
                      uint8_t* outBuf,
                      size_t maxOut,
                      uint8_t& outLen);

    bool openRelayAck(const uint8_t* inBuf,
                      size_t inLen,
                      uint64_t originId,
                      uint64_t finalDestId,
                      RelayAckPlain& outAck) const;

    bool sealScheduleSet(const ScheduleSetPlain& sched,
                         uint64_t originId,
                         uint64_t finalDestId,
                         uint8_t* outBuf,
                         size_t maxOut,
                         uint8_t& outLen);

    bool openScheduleSet(const uint8_t* inBuf,
                         size_t inLen,
                         uint64_t originId,
                         uint64_t finalDestId,
                         ScheduleSetPlain& outSched) const;

    bool sealScheduleAck(const ScheduleAckPlain& ack,
                         uint64_t originId,
                         uint64_t finalDestId,
                         uint8_t* outBuf,
                         size_t maxOut,
                         uint8_t& outLen);

    bool openScheduleAck(const uint8_t* inBuf,
                         size_t inLen,
                         uint64_t originId,
                         uint64_t finalDestId,
                         ScheduleAckPlain& outAck) const;

private:
    bool keyConfigured_ = false;
    uint8_t key_[kAes128KeyBytes]{};
    NonceManager nonceMgr_;
};

} // namespace security
} // namespace mscb
