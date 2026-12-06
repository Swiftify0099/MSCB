#include "gateway_ota.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <LittleFS.h>
#include <NetworkClientSecure.h>
#include <UniversalTelegramBot.h>
#include <Update.h>
#include <WiFiClient.h>
#include <esp_ota_ops.h>

namespace mscb {

namespace {
constexpr char kStagedPoleBinPath[]  = "/mscb_pole_ota.bin";
constexpr char kStagedPoleTmpPath[]  = "/mscb_pole_ota.tmp";
constexpr char kStagedPoleMetaPath[] = "/mscb_pole_ota.meta";

bool isHttpOrHttpsUrl(const std::string& url) {
    return url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0;
}

void onPreGatewayRollback(uint32_t sessionId, void* ctx) {
    (void)sessionId;
    auto* cfgStore = static_cast<ConfigStore*>(ctx);
    if (!cfgStore) {
        return;
    }
    cfgStore->saveGwOtaRolledBack(true);
    cfgStore->saveGwOtaPendingState(false, 0);
}
} // namespace

GatewayOtaManager::GatewayOtaManager(ConfigStore& configStore)
    : configStore_(configStore) {}

void GatewayOtaManager::begin() {
    loadStagedPoleMetadata();
}

ota::OtaBootState GatewayOtaManager::beginBootValidation(uint32_t nowMs) {
    bootValidator_.setPreRollbackCallback(&onPreGatewayRollback, &configStore_);
    const auto& cfg = configStore_.get();
    const uint32_t pendingSess = cfg.gwOtaPendingVerify ? 1U : 0U;
    const uint32_t rbSess      = cfg.gwOtaRolledBack ? 1U : 0U;
    const auto st = bootValidator_.begin(nowMs, pendingSess, cfg.gwOtaTargetPartAddr, rbSess);
    if (st == ota::OtaBootState::ROLLED_BACK_RECOVERY) {
        configStore_.saveGwOtaRolledBack(true);
        configStore_.saveGwOtaPendingState(false, 0);
        Serial.println("[GatewayOTA] WARNING: Rollback recovery detected; prior firmware restored.");
    }
    return st;
}

ota::OtaBootState GatewayOtaManager::evaluateLocalBootHealth(const ota::OtaLocalHealthChecks& checks,
                                                             uint32_t nowMs) {
    return bootValidator_.evaluate(checks, nowMs);
}

bool GatewayOtaManager::confirmBootIfPending(std::string& outConfirmedNotice) {
    const auto& cfg = configStore_.get();
    if (cfg.gwOtaRolledBack) {
        configStore_.saveGwOtaRolledBack(false);
        bootValidator_.clearRolledBackSession();
        const esp_partition_t* running = esp_ota_get_running_partition();
        char buf[256];
        snprintf(buf, sizeof(buf),
                 "Gateway OTA Update FAILED & ROLLED BACK\n"
                 "Running Restored Firmware: %s\n"
                 "Active Partition: %s\n"
                 "Gateway configuration and Pole registry preserved.",
                 MSCB_FW_VERSION,
                 running ? running->label : "ota");
        outConfirmedNotice = buf;
        return true;
    }

    if (!cfg.gwOtaPendingVerify) {
        return false;
    }

    if (!bootValidator_.isAppValidForMessaging()) {
        return false;
    }

    if (cfg.gwOtaTargetPartAddr != 0 &&
        bootValidator_.runningPartition().valid &&
        bootValidator_.runningPartition().address != cfg.gwOtaTargetPartAddr) {
        return false;
    }

    if (!configStore_.saveGwOtaPendingState(false, 0)) {
        return false;
    }
    bootValidator_.onGatewayVerifyAcked(1U);

    const esp_partition_t* running = esp_ota_get_running_partition();
    char buf[256];
    snprintf(buf, sizeof(buf),
             "Gateway OTA Update CONFIRMED & Verified\n"
             "Firmware: %s\n"
             "Active Partition: %s\n"
             "Gateway configuration and Pole registry preserved.",
             MSCB_FW_VERSION,
             running ? running->label : "ota");
    outConfirmedNotice = buf;
    return true;
}

void GatewayOtaManager::loadStagedPoleMetadata() {
    stagedPole_ = StagedPoleFirmwareInfo{};
    if (!LittleFS.exists(kStagedPoleBinPath) || !LittleFS.exists(kStagedPoleMetaPath)) {
        return;
    }
    File f = LittleFS.open(kStagedPoleMetaPath, "r");
    if (!f) return;

    StaticJsonDocument<512> doc;
    const auto err = deserializeJson(doc, f);
    f.close();
    if (err) return;

    const uint32_t totalBytes  = doc["bytes"] | 0;
    const uint16_t totalChunks = doc["chunks"] | 0;
    const char* shaHex         = doc["sha256"] | "";

    uint8_t sha[ota::kSha256Bytes];
    if (totalBytes == 0 || totalChunks == 0 || !ota::parseSha256Hex(shaHex, sha)) {
        return;
    }

    File binFile = LittleFS.open(kStagedPoleBinPath, "r");
    if (!binFile || binFile.size() != totalBytes) {
        if (binFile) binFile.close();
        return;
    }
    binFile.close();

    stagedPole_.ready       = true;
    stagedPole_.totalBytes  = totalBytes;
    stagedPole_.totalChunks = totalChunks;
    stagedPole_.sha256Hex   = shaHex;
    memcpy(stagedPole_.sha256, sha, ota::kSha256Bytes);
}

bool GatewayOtaManager::saveStagedPoleMetadata(const StagedPoleFirmwareInfo& info) {
    StaticJsonDocument<512> doc;
    doc["bytes"]  = info.totalBytes;
    doc["chunks"] = info.totalChunks;
    doc["sha256"] = info.sha256Hex.c_str();
    File f = LittleFS.open(kStagedPoleMetaPath, "w");
    if (!f) return false;
    const size_t n = serializeJson(doc, f);
    f.close();
    return n > 0;
}

bool GatewayOtaManager::readStagedPoleChunk(uint16_t chunkIndex,
                                            uint8_t* outBuf,
                                            size_t maxBuf,
                                            uint8_t& outLen) const {
    if (!stagedPole_.ready || !outBuf || chunkIndex >= stagedPole_.totalChunks) {
        return false;
    }
    File f = LittleFS.open(kStagedPoleBinPath, "r");
    if (!f) return false;

    const size_t offset = static_cast<size_t>(chunkIndex) * ota::kOtaChunkBytes;
    if (offset >= stagedPole_.totalBytes || !f.seek(offset)) {
        f.close();
        return false;
    }
    const size_t rem = stagedPole_.totalBytes - offset;
    const size_t want = (rem < ota::kOtaChunkBytes) ? rem : ota::kOtaChunkBytes;
    if (maxBuf < want) {
        f.close();
        return false;
    }
    const size_t got = f.read(outBuf, want);
    f.close();
    if (got != want) return false;
    outLen = static_cast<uint8_t>(got);
    return true;
}

GatewayOtaResult GatewayOtaManager::performGatewayOta(const std::string& url,
                                                      const std::string& expectedSha256Hex,
                                                      bool isTelegramDocumentUrl) {
    GatewayOtaResult res;
    if (bootValidator_.isTrialBoot() && !bootValidator_.isAppValidForMessaging()) {
        res.message = "Gateway boot validation incomplete; cannot start new OTA.";
        return res;
    }
    if (!isHttpOrHttpsUrl(url)) {
        res.message = "Invalid OTA URL (must start with http:// or https://).";
        return res;
    }

    uint8_t expectedSha[ota::kSha256Bytes]{};
    const bool checkSha = !expectedSha256Hex.empty();
    if (checkSha && !ota::parseSha256Hex(expectedSha256Hex, expectedSha)) {
        res.message = "Invalid expected SHA-256 hex (must be 64 hex chars).";
        return res;
    }

    HTTPClient http;
    WiFiClient plainClient;
    NetworkClientSecure secClient;
    const bool isHttps = (url.rfind("https://", 0) == 0);
    if (isHttps) {
        if (isTelegramDocumentUrl) {
            secClient.setCACert(TELEGRAM_CERTIFICATE_ROOT);
        } else {
            // Custom configurable HTTPS URL may use self-signed/LAN certs if no CA configured
            secClient.setInsecure();
        }
        if (!http.begin(secClient, url.c_str())) {
            res.message = "Failed to initialize HTTPS OTA connection.";
            return res;
        }
    } else {
        if (!http.begin(plainClient, url.c_str())) {
            res.message = "Failed to initialize HTTP OTA connection.";
            return res;
        }
    }

    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    http.setTimeout(15000);
    const int code = http.GET();
    if (code != HTTP_CODE_OK) {
        res.message = "Firmware download HTTP error: " + std::to_string(code);
        http.end();
        return res;
    }

    const int contentLen = http.getSize();
    if (contentLen <= 24 || static_cast<size_t>(contentLen) > ota::kMaxGatewayOtaBytes) {
        res.message = "Invalid Gateway firmware size (" + std::to_string(contentLen) + " bytes).";
        http.end();
        return res;
    }

    WiFiClient* stream = http.getStreamPtr();
    if (!stream) {
        res.message = "HTTP stream unavailable.";
        http.end();
        return res;
    }

    uint8_t buf[1024];
    size_t totalRead = 0;
    bool headerChecked = false;
    bool updateBegun = false;
    ota::Sha256Hasher hasher;

    const uint32_t startMs = millis();
    while (http.connected() && totalRead < static_cast<size_t>(contentLen)) {
        const size_t avail = stream->available();
        if (avail == 0) {
            if (millis() - startMs > 120000UL) {
                res.message = "Gateway OTA download timed out.";
                break;
            }
            delay(5);
            continue;
        }
        const size_t toRead = (avail < sizeof(buf)) ? avail : sizeof(buf);
        const int n = stream->readBytes(buf, toRead);
        if (n <= 0) break;

        if (!headerChecked) {
            if (totalRead + static_cast<size_t>(n) < 24) {
                res.message = "Incomplete ESP32-S3 header received.";
                break;
            }
            std::string hdrErr;
            if (!ota::validateEspFirmwareHeader(buf, static_cast<size_t>(n), ota::OtaTargetChip::ESP32S3_GW, hdrErr)) {
                res.message = hdrErr;
                break;
            }
            headerChecked = true;
            if (!Update.begin(static_cast<size_t>(contentLen), U_FLASH)) {
                res.message = "Update.begin() failed (err=" + std::to_string(Update.getError()) + ").";
                break;
            }
            updateBegun = true;
        }

        hasher.update(buf, static_cast<size_t>(n));
        if (Update.write(buf, static_cast<size_t>(n)) != static_cast<size_t>(n)) {
            res.message = "Flash write error (err=" + std::to_string(Update.getError()) + ").";
            break;
        }
        totalRead += static_cast<size_t>(n);
    }
    http.end();

    if (!res.message.empty() || totalRead != static_cast<size_t>(contentLen)) {
        if (updateBegun) Update.abort();
        if (res.message.empty()) res.message = "Incomplete firmware download.";
        return res;
    }

    uint8_t actualSha[ota::kSha256Bytes];
    hasher.finish(actualSha);
    res.sha256Hex = ota::toSha256Hex(actualSha);

    if (checkSha && memcmp(actualSha, expectedSha, ota::kSha256Bytes) != 0) {
        Update.abort();
        res.message = "SHA-256 mismatch! Aborting Gateway update.";
        return res;
    }

    const esp_partition_t* nextPart = esp_ota_get_next_update_partition(nullptr);
    const uint32_t targetPartAddr = nextPart ? nextPart->address : 0;

    if (!Update.end(false)) {
        res.message = "Update.end() validation failed (err=" + std::to_string(Update.getError()) + ").";
        return res;
    }

    if (!configStore_.saveGwOtaPendingState(true, targetPartAddr) ||
        !configStore_.saveGwOtaRolledBack(false)) {
        const esp_partition_t* running = esp_ota_get_running_partition();
        if (running) {
            esp_ota_set_boot_partition(running);
        }
        res.message = "Failed to persist Gateway OTA pending verification state in NVS; reboot aborted.";
        return res;
    }
    res.ok            = true;
    res.rebootPending = true;
    res.totalBytes    = static_cast<uint32_t>(totalRead);
    res.message       = "Gateway ESP32-S3 image verified & written (" +
                        std::to_string(totalRead) + " bytes, SHA-256 " +
                        res.sha256Hex.substr(0, 12) + "...). Rebooting to verify...";
    return res;
}

GatewayOtaResult GatewayOtaManager::stagePoleFirmware(const std::string& url,
                                                      const std::string& expectedSha256Hex,
                                                      bool isTelegramDocumentUrl) {
    GatewayOtaResult res;
    if (!isHttpOrHttpsUrl(url)) {
        res.message = "Invalid Pole firmware URL.";
        return res;
    }

    uint8_t expectedSha[ota::kSha256Bytes]{};
    const bool checkSha = !expectedSha256Hex.empty();
    if (checkSha && !ota::parseSha256Hex(expectedSha256Hex, expectedSha)) {
        res.message = "Invalid expected SHA-256 hex.";
        return res;
    }

    HTTPClient http;
    WiFiClient plainClient;
    NetworkClientSecure secClient;
    const bool isHttps = (url.rfind("https://", 0) == 0);
    if (isHttps) {
        if (isTelegramDocumentUrl) {
            secClient.setCACert(TELEGRAM_CERTIFICATE_ROOT);
        } else {
            secClient.setInsecure();
        }
        if (!http.begin(secClient, url.c_str())) {
            res.message = "Failed to open HTTPS Pole firmware URL.";
            return res;
        }
    } else {
        if (!http.begin(plainClient, url.c_str())) {
            res.message = "Failed to open HTTP Pole firmware URL.";
            return res;
        }
    }

    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    http.setTimeout(15000);
    const int code = http.GET();
    if (code != HTTP_CODE_OK) {
        res.message = "Pole firmware download HTTP error: " + std::to_string(code);
        http.end();
        return res;
    }

    const int contentLen = http.getSize();
    if (contentLen <= 24 || static_cast<size_t>(contentLen) > ota::kMaxPoleOtaBytes) {
        res.message = "Invalid Pole firmware size (" + std::to_string(contentLen) + " bytes).";
        http.end();
        return res;
    }

    File tmp = LittleFS.open(kStagedPoleTmpPath, "w");
    if (!tmp) {
        http.end();
        res.message = "Failed to open LittleFS staging file.";
        return res;
    }

    WiFiClient* stream = http.getStreamPtr();
    uint8_t buf[1024];
    size_t totalRead = 0;
    bool headerChecked = false;
    ota::Sha256Hasher hasher;

    const uint32_t startMs = millis();
    while (http.connected() && totalRead < static_cast<size_t>(contentLen)) {
        const size_t avail = stream->available();
        if (avail == 0) {
            if (millis() - startMs > 120000UL) {
                res.message = "Pole firmware download timed out.";
                break;
            }
            delay(5);
            continue;
        }
        const size_t toRead = (avail < sizeof(buf)) ? avail : sizeof(buf);
        const int n = stream->readBytes(buf, toRead);
        if (n <= 0) break;

        if (!headerChecked) {
            if (totalRead + static_cast<size_t>(n) < 24) {
                res.message = "Incomplete ESP32 Pole header.";
                break;
            }
            std::string hdrErr;
            if (!ota::validateEspFirmwareHeader(buf, static_cast<size_t>(n), ota::OtaTargetChip::ESP32_POLE, hdrErr)) {
                res.message = hdrErr;
                break;
            }
            headerChecked = true;
        }

        hasher.update(buf, static_cast<size_t>(n));
        if (tmp.write(buf, static_cast<size_t>(n)) != static_cast<size_t>(n)) {
            res.message = "LittleFS write failed during staging.";
            break;
        }
        totalRead += static_cast<size_t>(n);
    }
    tmp.close();
    http.end();

    if (!res.message.empty() || totalRead != static_cast<size_t>(contentLen)) {
        LittleFS.remove(kStagedPoleTmpPath);
        if (res.message.empty()) res.message = "Incomplete Pole firmware download.";
        return res;
    }

    uint8_t actualSha[ota::kSha256Bytes];
    hasher.finish(actualSha);
    res.sha256Hex = ota::toSha256Hex(actualSha);

    if (checkSha && memcmp(actualSha, expectedSha, ota::kSha256Bytes) != 0) {
        LittleFS.remove(kStagedPoleTmpPath);
        res.message = "Pole firmware SHA-256 mismatch; staged file discarded.";
        return res;
    }

    if (LittleFS.exists(kStagedPoleBinPath)) {
        LittleFS.remove(kStagedPoleBinPath);
    }
    if (!LittleFS.rename(kStagedPoleTmpPath, kStagedPoleBinPath)) {
        LittleFS.remove(kStagedPoleTmpPath);
        res.message = "Failed to finalize staged Pole firmware in LittleFS.";
        return res;
    }

    StagedPoleFirmwareInfo info;
    info.ready       = true;
    info.totalBytes  = static_cast<uint32_t>(totalRead);
    info.totalChunks = static_cast<uint16_t>((totalRead + ota::kOtaChunkBytes - 1) / ota::kOtaChunkBytes);
    info.sha256Hex   = res.sha256Hex;
    memcpy(info.sha256, actualSha, ota::kSha256Bytes);
    saveStagedPoleMetadata(info);
    stagedPole_ = info;

    res.ok         = true;
    res.totalBytes = info.totalBytes;
    res.message    = "Pole ESP32 firmware staged (" + std::to_string(info.totalBytes) +
                     " bytes, " + std::to_string(info.totalChunks) + " LoRa chunks, SHA-256 " +
                     info.sha256Hex.substr(0, 12) + "...).";
    return res;
}

} // namespace mscb
