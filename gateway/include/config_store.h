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

ValidationResult validateWifiSsid(const std::string& ssid);
ValidationResult validateWifiPassword(const std::string& password);
ValidationResult validateBotToken(const std::string& token);
ValidationResult validateAdminChatId(const std::string& chatId);
ValidationResult validateMeshKeyHex(const std::string& hexKey);
std::string redactSecret(const std::string& secret);

struct GatewayConfig {
    std::string gatewayId;
    std::string wifiSsid;
    std::string wifiPassword;
    std::string telegramBotToken;
    std::string telegramAdminChatId;
    std::string meshAesKeyHex;
    bool        hasCorruptMeshKey = false;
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
    bool hasMeshKey() const { return validateMeshKeyHex(meshAesKeyHex).ok; }
};

using ShowConfigDiagCallback = void (*)(void* ctx);
using MeshKeySyncCallback = void (*)(void* ctx,
                                     bool& outReady,
                                     security::NonceManagerStatus& outStatus,
                                     std::string& outFingerprint);
using SerialOutputCallback = void (*)(const std::string& line, void* ctx);
using SerialCommandExtraHandler = bool (*)(const std::string& line, void* ctx);

enum class SerialParseEvent : uint8_t {
    NONE = 0,
    COMMAND_READY,
    LINE_OVERFLOW
};

class SerialLineParser {
public:
    static constexpr size_t kMaxLineBytes = 256;

    SerialParseEvent feedChar(char ch, std::string& outLine);
    void reset();

    size_t bufferedLength() const { return buffer_.size(); }
    bool isOverflowed() const { return overflowed_; }

private:
    std::string buffer_;
    bool overflowed_ = false;
};

std::string classifySerialCommandVerb(const std::string& trimmedLine);
std::string formatSerialParserDiagnostic(const std::string& trimmedLine);
std::string formatSerialOverflowDiagnostic(size_t maxLen);

struct GatewayRuntimeDiagSnapshot {
    std::string gatewayId;
    std::string firmwareVersion;
    bool        configStoreOk = false;
    bool        poleRegistryOk = false;
    uint32_t    registryActiveCount = 0;
    uint32_t    registryPendingCount = 0;
    uint32_t    registryDeletedCount = 0;
    uint32_t    registryPersistFailCount = 0;
    bool        registryLastPersistOk = true;
    std::string loraState = "INIT_FAILED";
    std::string loraDetail;
    bool        loraReady = false;
    bool        keyPresent = false;
    bool        keyCorrupt = false;
    std::string keyFingerprint = "NONE";
    bool        nonceManagerReady = false;
    std::string nonceFailureReason = "UNINITIALIZED";
    bool        secReady = false;
    std::string otaBootState = "UNINITIALIZED";
    std::string otaImageState = "UNKNOWN";
    std::string otaFailureReason = "NONE";
    std::string localHealthState = "DEGRADED";
    bool        telegramServiceOk = false;
    bool        telegramApiVerified = false;
    bool        wifiConnected = false;
    uint32_t    beaconTxCount = 0;
    uint32_t    discoveryRxCount = 0;
    uint32_t    discoveryFailCount = 0;
    uint32_t    newPendingCount = 0;
    uint32_t    tgNoticeOkCount = 0;
    uint32_t    tgNoticeFailCount = 0;
    uint32_t    cmdTxCount = 0;
    uint32_t    cmdRetryCount = 0;
    uint32_t    cmdTimeoutCount = 0;
    uint32_t    ackRxCount = 0;
    uint32_t    ackAuthFailCount = 0;
    uint32_t    ackUnmatchedCount = 0;
};

std::string formatProvisionConfigLine(const GatewayConfig& cfg);
std::string formatGatewayConfigLine(const GatewayRuntimeDiagSnapshot& snap);
std::string formatGatewayMeshDiagLine(const GatewayRuntimeDiagSnapshot& snap);
std::string formatGatewayCmdLine(uint64_t targetPoleId,
                                 uint32_t commandId,
                                 uint32_t seq,
                                 const std::string& statusStr,
                                 uint8_t attemptCount,
                                 uint8_t maxAttempts,
                                 uint32_t poleTxCount,
                                 uint32_t poleAckCount,
                                 uint32_t poleTimeoutCount,
                                 const std::string& detail);

class GatewaySerialConsole {
public:
    void setConfig(const GatewayConfig* cfg) { config_ = cfg; }
    void setOutputCallback(SerialOutputCallback cb, void* ctx) {
        outCb_  = cb;
        outCtx_ = ctx;
    }
    void setShowConfigDiagCallback(ShowConfigDiagCallback cb, void* ctx) {
        showConfigDiagCb_  = cb;
        showConfigDiagCtx_ = ctx;
    }
    void setShowRelayDiagCallback(ShowConfigDiagCallback cb, void* ctx) {
        showRelayDiagCb_  = cb;
        showRelayDiagCtx_ = ctx;
    }
    void setExtraCommandHandler(SerialCommandExtraHandler fn, void* ctx) {
        extraHandler_    = fn;
        extraHandlerCtx_ = ctx;
    }

    bool pollChar(char ch);
    size_t pollBytes(const char* data, size_t len);
    void dispatchLine(const std::string& trimmedLine);
    void resetParser() { parser_.reset(); }
    const SerialLineParser& parser() const { return parser_; }
    uint32_t commandsProcessed() const { return commandsProcessed_; }
    uint32_t showConfigCount() const { return showConfigCount_; }
    uint32_t overflowCount() const { return overflowCount_; }

private:
    const GatewayConfig*      config_            = nullptr;
    SerialOutputCallback      outCb_             = nullptr;
    void*                     outCtx_            = nullptr;
    ShowConfigDiagCallback    showConfigDiagCb_  = nullptr;
    void*                     showConfigDiagCtx_ = nullptr;
    ShowConfigDiagCallback    showRelayDiagCb_   = nullptr;
    void*                     showRelayDiagCtx_  = nullptr;
    SerialCommandExtraHandler extraHandler_      = nullptr;
    void*                     extraHandlerCtx_   = nullptr;
    SerialLineParser          parser_{};
    uint32_t                  commandsProcessed_ = 0;
    uint32_t                  showConfigCount_   = 0;
    uint32_t                  overflowCount_     = 0;

    void emitLine(const std::string& line) const;
};

#if !defined(MSCB_NATIVE_TEST)

class ConfigStore {
public:
    ConfigStore();
    void setNonceStore(security::INonceStore* store) { nonceStore_ = store; }
    void setShowConfigDiagCallback(ShowConfigDiagCallback cb, void* ctx) {
        serialConsole_.setShowConfigDiagCallback(cb, ctx);
    }
    void setShowRelayDiagCallback(ShowConfigDiagCallback cb, void* ctx) {
        serialConsole_.setShowRelayDiagCallback(cb, ctx);
    }
    void setMeshKeySyncCallback(MeshKeySyncCallback cb, void* ctx) {
        meshKeySyncCb_  = cb;
        meshKeySyncCtx_ = ctx;
    }
    bool begin();
    const GatewayConfig& get() const { return config_; }
    security::NonceManagerStatus lastMeshKeyNonceStatus() const { return lastMeshKeyNonceStatus_; }
    const char* lastMeshKeyError() const { return lastMeshKeyError_; }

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
    MeshKeySyncCallback meshKeySyncCb_ = nullptr;
    void* meshKeySyncCtx_ = nullptr;
    security::NonceManagerStatus lastMeshKeyNonceStatus_ = security::NonceManagerStatus::UNINITIALIZED;
    const char* lastMeshKeyError_ = "NONE";
    GatewaySerialConsole serialConsole_{};

    std::string deriveDefaultGatewayId() const;
    static void serialPrintSink(const std::string& line, void* ctx);
    static bool handleSerialMutationThunk(const std::string& line, void* ctx);
    bool handleSerialMutation(const std::string& trimmedLine);
};
#endif

} // namespace mscb
