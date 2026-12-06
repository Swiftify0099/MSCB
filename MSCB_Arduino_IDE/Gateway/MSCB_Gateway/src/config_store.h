#pragma once

/**
 * @file config_store.h
 * @brief Persistent NVS (Preferences) configuration and credential validation.
 *
 * Stores Gateway identity, Wi-Fi credentials, Telegram Bot Token, and
 * Authorized Admin Chat ID in ESP32 NVS. Never logs raw passwords or tokens.
 */

#include <stddef.h>
#include <stdint.h>

#if !defined(MSCB_NATIVE_TEST)
#include <Arduino.h>
#include <Preferences.h>
#endif

#include <string>
#include "nonce_manager.h"

namespace mscb {

struct ValidationResult {
    bool ok;
    char error[96];
};

struct GatewayConfig {
    std::string gatewayId;
    std::string wifiSsid;
    std::string wifiPassword;
    std::string telegramBotToken;
    std::string telegramAdminChatId;
    std::string meshAesKeyHex;
    uint32_t    meshBootEpoch = 1;
    uint32_t    meshKeyRevision = 0;
    int32_t     tzOffsetSec = 19800;
    std::string gwOtaUrl;
    std::string poleOtaUrl;
    bool        gwOtaPendingVerify = false;
    uint32_t    gwOtaTargetPartAddr = 0;
    bool        gwOtaRolledBack = false;

    bool hasWifiCredentials() const { return !wifiSsid.empty(); }
    bool hasTelegramCredentials() const {
        return !telegramBotToken.empty() && !telegramAdminChatId.empty();
    }
    bool hasMeshKey() const { return meshAesKeyHex.size() == 32; }
};

// Pure validation & redaction helpers (unit-tested on host and used on ESP32-S3)
ValidationResult validateWifiSsid(const std::string& ssid);
ValidationResult validateWifiPassword(const std::string& password);
ValidationResult validateBotToken(const std::string& token);
ValidationResult validateAdminChatId(const std::string& chatId);
ValidationResult validateMeshKeyHex(const std::string& hexKey);
std::string redactSecret(const std::string& secret);

#if !defined(MSCB_NATIVE_TEST)
using ShowConfigDiagCallback = void (*)(void* ctx);

class ConfigStore {
public:
    void setNonceStore(security::INonceStore* store) { nonceStore_ = store; }
    void setShowConfigDiagCallback(ShowConfigDiagCallback cb, void* ctx) {
        showConfigDiagCb_  = cb;
        showConfigDiagCtx_ = ctx;
    }
    bool begin();
    const GatewayConfig& get() const { return config_; }

    bool saveWifiCredentials(const std::string& ssid, const std::string& password);
    bool saveWifiSsid(const std::string& ssid);
    bool saveWifiPassword(const std::string& password);
    bool saveTelegramBotToken(const std::string& token);
    bool saveTelegramAdminChatId(const std::string& chatId);
    bool saveGatewayId(const std::string& gatewayId);
    bool saveMeshKeyHex(const std::string& hexKey);
    bool saveTzOffsetSec(int32_t offsetSec);
    bool saveGwOtaUrl(const std::string& url);
    bool savePoleOtaUrl(const std::string& url);
    bool saveGwOtaPendingVerify(bool pending);
    bool saveGwOtaPendingState(bool pending, uint32_t targetPartAddr);
    bool saveGwOtaRolledBack(bool rolledBack);

    // Non-blocking serial provisioning CLI (for initial bench provisioning without hardcoding secrets)
    void pollSerialProvisioning();

private:
    GatewayConfig config_{};
    security::INonceStore* nonceStore_ = nullptr;
    ShowConfigDiagCallback showConfigDiagCb_ = nullptr;
    void* showConfigDiagCtx_ = nullptr;
    String serialBuf_;

    std::string deriveDefaultGatewayId() const;
    void handleSerialLine(const String& line);
};
#endif

} // namespace mscb
