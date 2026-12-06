#pragma once

/**
 * @file ota_protocol.h
 * @brief Phase 5 LoRa Multi-Hop OTA framing, ESP32/ESP32-S3 image header & SHA-256
 *        validation, chunk bitmap missing-chunk detection, and campaign tracking.
 */

#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>

#include "lora_radio_config.h"
#include "mesh_protocol.h"
#include "secure_mesh.h"

namespace mscb {
namespace ota {

constexpr size_t   kOtaChunkBytes      = 64;     // Fits inside 8-hop RouteEnvelope <= 176B
constexpr size_t   kSha256Bytes        = 32;
constexpr size_t   kMaxPoleOtaBytes    = 1310720; // 1.25 MB (esp32dev ota_0/ota_1 partition size)
constexpr size_t   kMaxGatewayOtaBytes = 3342336; // 3.19 MB (esp32s3 default_8MB ota_0/ota_1)
constexpr uint16_t kMaxOtaChunks       = static_cast<uint16_t>((kMaxPoleOtaBytes + kOtaChunkBytes - 1) / kOtaChunkBytes);
constexpr uint8_t  kEspImageMagic      = 0xE9;
constexpr uint16_t kChipIdEsp32        = 0x0000;
constexpr uint16_t kChipIdEsp32S3      = 0x0009;

enum class OtaTargetChip : uint8_t {
    ESP32_POLE    = 0,
    ESP32S3_GW    = 1
};

enum class OtaPoleStatusCode : uint8_t {
    META_ACK             = 1,
    MISSING_CHUNK_REQ    = 2,
    READY_TO_REBOOT      = 3,
    INSTALLED_VERIFIED   = 4,
    REJECTED_TARGET      = 5,
    REJECTED_SECURITY    = 6,
    FAILED_BAD_IMAGE     = 7,
    FAILED_HASH_MISMATCH = 8,
    FAILED_FLASH_WRITE   = 9,
    ROLLBACK_DETECTED    = 10,
    CHUNK_ACK            = 11
};

struct OtaMetaPlain {
    uint64_t targetPoleId = 0;
    uint32_t sessionId    = 0;
    uint32_t totalBytes   = 0;
    uint16_t totalChunks  = 0;
    uint8_t  chunkSize    = kOtaChunkBytes;
    uint8_t  sha256[kSha256Bytes]{};
};

struct OtaChunkWire {
    uint32_t sessionId  = 0;
    uint16_t chunkIndex = 0;
    uint8_t  dataLen    = 0;
    uint16_t chunkCrc16 = 0;
    uint8_t  data[kOtaChunkBytes]{};
};

struct OtaStatusPlain {
    uint64_t poleId          = 0;
    uint32_t sessionId       = 0;
    uint8_t  statusCode      = 0;
    uint16_t nextMissingChunk = 0;
    uint16_t receivedChunks  = 0;
    uint16_t totalChunks     = 0;
    uint8_t  hopCount        = 0;
};

enum class OtaVerifyAckStatus : uint8_t {
    CONFIRMED = 1
};

struct OtaVerifyAckPlain {
    uint64_t targetPoleId = 0;
    uint32_t sessionId    = 0;
    uint8_t  ackStatus    = static_cast<uint8_t>(OtaVerifyAckStatus::CONFIRMED);
};

// ESP32 / ESP32-S3 binary image header sanity check (checks 0xE9 magic & chip_id at offset 12..13)
bool validateEspFirmwareHeader(const uint8_t* header,
                               size_t len,
                               OtaTargetChip expectedChip,
                               std::string& outError);

bool parseSha256Hex(const std::string& hex, uint8_t out[kSha256Bytes]);
std::string toSha256Hex(const uint8_t hash[kSha256Bytes]);

// AES-128-GCM sealed OTA metadata & status codecs
bool sealOtaMeta(security::SecureMeshCodec& codec,
                 const OtaMetaPlain& meta,
                 uint64_t originId,
                 uint64_t finalDestId,
                 uint8_t* outBuf,
                 size_t maxOut,
                 uint8_t& outLen);

bool openOtaMeta(const security::SecureMeshCodec& codec,
                 const uint8_t* inBuf,
                 size_t inLen,
                 uint64_t originId,
                 uint64_t finalDestId,
                 OtaMetaPlain& outMeta);

bool encodeOtaChunk(const OtaChunkWire& chunk, uint8_t* outBuf, size_t maxOut, uint8_t& outLen);
bool decodeOtaChunk(const uint8_t* inBuf, size_t inLen, OtaChunkWire& outChunk);

bool sealOtaStatus(security::SecureMeshCodec& codec,
                   const OtaStatusPlain& st,
                   uint64_t originId,
                   uint64_t finalDestId,
                   uint8_t* outBuf,
                   size_t maxOut,
                   uint8_t& outLen);

bool openOtaStatus(const security::SecureMeshCodec& codec,
                   const uint8_t* inBuf,
                   size_t inLen,
                   uint64_t originId,
                   uint64_t finalDestId,
                   OtaStatusPlain& outSt);

bool sealOtaVerifyAck(security::SecureMeshCodec& codec,
                      const OtaVerifyAckPlain& ack,
                      uint64_t originId,
                      uint64_t finalDestId,
                      uint8_t* outBuf,
                      size_t maxOut,
                      uint8_t& outLen);

bool openOtaVerifyAck(const security::SecureMeshCodec& codec,
                      const uint8_t* inBuf,
                      size_t inLen,
                      uint64_t originId,
                      uint64_t finalDestId,
                      OtaVerifyAckPlain& outAck);

// Portable SHA-256 incremental hasher (mbedTLS on ESP32/S3, RFC 6234 SHA-256 on native test)
class Sha256Hasher {
public:
    Sha256Hasher();
    ~Sha256Hasher();
    void reset();
    void update(const uint8_t* data, size_t len);
    void finish(uint8_t outHash[kSha256Bytes]);

private:
    uint32_t state_[8]{};
    uint64_t totalBits_ = 0;
    uint8_t  buffer_[64]{};
    size_t   bufLen_ = 0;
    void*    nativeCtx_ = nullptr; // unused placeholder for ABI simplicity
    void processBlock(const uint8_t block[64]);
};

// Tracks per-chunk reception & identifies exact missing chunks for reliable LoRa retransmission
class OtaChunkTracker {
public:
    bool init(uint32_t sessionId, uint32_t totalBytes, uint16_t totalChunks, uint8_t chunkSize);
    void reset();

    bool isChunkReceived(uint16_t index) const;
    bool markChunkReceived(uint16_t index);
    bool findNextMissing(uint16_t& outIndex) const;
    bool isComplete() const { return active_ && receivedCount_ == totalChunks_ && totalChunks_ > 0; }

    uint32_t sessionId() const { return sessionId_; }
    uint32_t totalBytes() const { return totalBytes_; }
    uint16_t totalChunks() const { return totalChunks_; }
    uint16_t receivedCount() const { return receivedCount_; }
    uint8_t  chunkSize() const { return chunkSize_; }

private:
    bool     active_        = false;
    uint32_t sessionId_     = 0;
    uint32_t totalBytes_    = 0;
    uint16_t totalChunks_   = 0;
    uint16_t receivedCount_ = 0;
    uint8_t  chunkSize_     = kOtaChunkBytes;
    std::vector<uint8_t> bitmap_;
};

// LoRa packet airtime & multi-hop OTA pacing helpers derived from shared lora_radio_config.h.
// Returns 0 on invalid radio parameters or wirePacketBytes > kMaxRadioPayloadBytes (255).
bool isValidLoRaRadioConfig(const lora::LoRaRadioConfig& cfg);

uint32_t calculateLoRaAirtimeMs(size_t wirePacketBytes,
                                uint8_t sf = lora::kSpreadingFactor,
                                long bandwidthHz = lora::kSignalBandwidth,
                                uint8_t codingRateDenom = lora::kCodingRateDenom,
                                uint16_t preambleSymbols = lora::kPreambleSymbols,
                                bool implicitHeader = lora::kImplicitHeader,
                                bool crcEnabled = lora::kEnableCrc);

uint32_t calculateLoRaAirtimeMs(size_t wirePacketBytes, const lora::LoRaRadioConfig& cfg);

uint32_t calculateOtaPacketPacingMs(size_t wirePacketBytes,
                                    uint8_t hopCount,
                                    const lora::LoRaRadioConfig& cfg = lora::kActiveRadioConfig);

// Global half-duplex radio TX + multi-hop OTA pacing scheduler shared by Gateway and Pole.
// Blocking LoRa.endPacket() completes local RF TX before LoRa.receive() switches to RX;
// the turnaround guard preserves an RX listening window after each TX completion.
class RadioTxPacer {
public:
    static constexpr uint32_t kDefaultGatewayGuardMs    = 20;
    static constexpr uint32_t kDefaultPoleGuardMs       = 25;
    static constexpr uint32_t kOtaMetaRetryMinSpacingMs = 1200;

    explicit RadioTxPacer(uint32_t turnaroundGuardMs = kDefaultGatewayGuardMs,
                          const lora::LoRaRadioConfig& radioCfg = lora::kActiveRadioConfig);

    const lora::LoRaRadioConfig& radioConfig() const { return radioCfg_; }
    uint32_t turnaroundGuardMs() const { return turnaroundGuardMs_; }
    uint32_t nextRadioTxAllowedMs() const { return nextRadioTxAllowedMs_; }
    uint32_t nextOtaTxAllowedMs() const { return nextOtaTxAllowedMs_; }

    bool canTransmitRadio(uint32_t nowMs) const;
    bool canTransmitOta(uint32_t nowMs) const;

    uint32_t onRadioTxComplete(size_t wirePacketBytes, uint32_t txDoneMs);
    uint32_t onOtaTxComplete(size_t wirePacketBytes,
                             uint8_t hopCount,
                             bool isMetaPacket,
                             uint32_t txDoneMs);

private:
    uint32_t turnaroundGuardMs_ = kDefaultGatewayGuardMs;
    lora::LoRaRadioConfig radioCfg_{};
    uint32_t nextRadioTxAllowedMs_ = 0;
    uint32_t nextOtaTxAllowedMs_   = 0;
    bool     hasRadioDeadline_     = false;
    bool     hasOtaDeadline_       = false;
};

// Gateway-side multi-Pole OTA campaign state tracker (Individual or All Active Poles)
enum class OtaJobState : uint8_t {
    QUEUED = 0,
    SENDING_META,
    TRANSFERRING_CHUNKS,
    AWAITING_FINAL_VERIFY,
    CONFIRMED_UPDATED,
    FAILED,
    UNREACHABLE
};

struct OtaPoleJob {
    uint64_t poleId        = 0;
    std::string poleName;
    bool     isIndirect    = false;
    uint32_t sessionId     = 0;
    OtaJobState state      = OtaJobState::QUEUED;
    uint16_t totalChunks     = 0;
    uint16_t confirmedChunks = 0;
    uint16_t ackedUpTo       = 0;
    uint16_t nextChunkToSend = 0;
    uint16_t highWaterSent   = 0;
    uint8_t  retries         = 0;
    uint32_t lastActivityMs  = 0;
    bool     timedOutAwaitingVerify = false;
    bool     routePaused     = false;
    std::vector<uint16_t> selectiveResendQueue;
    std::string detail;
};

class OtaCampaignManager {
public:
    static constexpr uint8_t  kMaxRetriesPerStep     = 5;
    static constexpr uint16_t kOtaWindowSize         = 4;
    static constexpr uint32_t kStepTimeoutMs         = 4000;
    static constexpr uint32_t kIndirectStepTimeoutMs = 6000;
    static constexpr uint32_t kRebootVerifyTimeoutMs = 45000;

    void seedSessionBase(uint32_t nextBase);
    uint32_t nextSessionId() const { return nextSessionId_; }

    bool startCampaign(const std::vector<OtaPoleJob>& targets,
                       uint32_t totalBytes,
                       uint16_t totalChunks,
                       const uint8_t sha256[kSha256Bytes],
                       uint32_t nowMs);

    void abortCampaign(const std::string& reason);
    bool isRunning() const;

    OtaPoleJob* currentActiveJob();
    const std::vector<OtaPoleJob>& jobs() const { return jobs_; }
    const uint8_t* stagedSha256() const { return stagedSha256_; }
    uint32_t stagedTotalBytes() const { return stagedTotalBytes_; }
    uint16_t stagedTotalChunks() const { return stagedTotalChunks_; }

    bool peekNextChunkToSend(uint16_t& outChunkIdx) const;
    void markChunkTransmitted(uint16_t chunkIdx, uint32_t nowMs);
    void noteRouteUnavailable(uint32_t nowMs);

    void advanceToNextJob(uint32_t nowMs);
    bool handlePoleStatus(const OtaStatusPlain& st, uint32_t nowMs, std::string& outSummaryEvent);
    std::vector<OtaPoleJob> checkTimeouts(uint32_t nowMs);

    static const char* jobStateToString(OtaJobState st);

private:
    std::vector<OtaPoleJob> jobs_;
    size_t   activeIdx_        = 0;
    uint32_t nextSessionId_    = 100;
    uint32_t stagedTotalBytes_ = 0;
    uint16_t stagedTotalChunks_ = 0;
    uint8_t  stagedSha256_[kSha256Bytes]{};
};

} // namespace ota
} // namespace mscb
