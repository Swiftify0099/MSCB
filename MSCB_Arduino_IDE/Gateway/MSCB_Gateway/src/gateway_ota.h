#pragma once

/**
 * @file gateway_ota.h
 * @brief ESP32-S3 Gateway self-OTA updater (with chip_id & SHA-256 verification
 *        plus post-reboot rollback confirmation) and Pole firmware LittleFS stager.
 */

#include <stddef.h>
#include <stdint.h>
#include <string>

#include "config_store.h"
#include "ota_boot_validator.h"
#include "ota_protocol.h"

namespace mscb {

struct StagedPoleFirmwareInfo {
    bool     ready       = false;
    uint32_t totalBytes  = 0;
    uint16_t totalChunks = 0;
    uint8_t  sha256[ota::kSha256Bytes]{};
    std::string sha256Hex;
};

struct GatewayOtaResult {
    bool ok            = false;
    bool rebootPending = false;
    uint32_t totalBytes = 0;
    std::string sha256Hex;
    std::string message;
};

class GatewayOtaManager {
public:
    explicit GatewayOtaManager(ConfigStore& configStore);

    void begin();
    ota::OtaBootState beginBootValidation(uint32_t nowMs);
    ota::OtaBootState evaluateLocalBootHealth(const ota::OtaLocalHealthChecks& checks, uint32_t nowMs);
    const ota::OtaBootValidator& bootValidator() const { return bootValidator_; }
    ota::OtaBootValidator& bootValidator() { return bootValidator_; }
    bool confirmBootIfPending(std::string& outConfirmedNotice);

    // Downloads, validates (ESP32-S3 0xE9/0x0009 + optional SHA-256), and flashes Gateway OTA
    GatewayOtaResult performGatewayOta(const std::string& url,
                                       const std::string& expectedSha256Hex,
                                       bool isTelegramDocumentUrl);

    // Downloads, validates (ESP32 0xE9/0x0000 + optional SHA-256), and stages Pole .bin in LittleFS
    GatewayOtaResult stagePoleFirmware(const std::string& url,
                                       const std::string& expectedSha256Hex,
                                       bool isTelegramDocumentUrl);

    StagedPoleFirmwareInfo stagedPoleInfo() const { return stagedPole_; }
    bool readStagedPoleChunk(uint16_t chunkIndex, uint8_t* outBuf, size_t maxBuf, uint8_t& outLen) const;

private:
    ConfigStore& configStore_;
    StagedPoleFirmwareInfo stagedPole_{};
#if !defined(MSCB_NATIVE_TEST)
    ota::Esp32OtaBootPlatform bootPlatform_{};
    ota::OtaBootValidator bootValidator_{&bootPlatform_};
#else
    ota::OtaBootValidator bootValidator_{};
#endif

    void loadStagedPoleMetadata();
    bool saveStagedPoleMetadata(const StagedPoleFirmwareInfo& info);
};

} // namespace mscb
