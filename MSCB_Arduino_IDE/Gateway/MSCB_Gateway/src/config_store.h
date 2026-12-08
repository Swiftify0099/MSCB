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
#include "gateway_reliability.h"
#include "mesh_protocol.h"
#include "nonce_manager.h"
#include "sx1278_rx_diag.h"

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
    std::string wifiCredSource = "UNSET";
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

    // Phase 4 Gateway LoRa stage-wise diagnostic fields
    bool        normalLoopActive = false;
    uint32_t    meshPollCount = 0;
    long        radioFrequencyHz = 0;
    uint8_t     radioSpreadingFactor = 0;
    long        radioBandwidthHz = 0;
    uint8_t     radioCodingRateDenom = 0;
    uint16_t    radioPreambleSymbols = 0;
    bool        radioCrcEnabled = false;
    uint8_t     radioTxPowerDbm = 0;
    uint8_t     radioSyncWord = 0;
    bool        radioImplicitHeader = false;
    int8_t      pinNss = -1;
    int8_t      pinRst = -1;
    int8_t      pinDio0 = -1;
    int8_t      pinSck = -1;
    int8_t      pinMiso = -1;
    int8_t      pinMosi = -1;
    uint32_t    beaconAttemptCount = 0;
    uint32_t    beaconEncodeOkCount = 0;
    uint32_t    beaconTxFailCount = 0;
    uint32_t    beaconBlockedPacerCount = 0;
    uint32_t    beaconLastSeq = 0;
    std::string beaconSchedulerState = "NOT_SCHEDULED";
    std::string beaconLastTxResult = "NOT_SCHEDULED";
    uint32_t    beaconLastTxMs = 0;
    uint32_t    meshTxCount = 0;
    uint32_t    meshRxCount = 0;
    uint32_t    packetDecodeOkCount = 0;
    uint32_t    packetDecodeFailCount = 0;
    uint32_t    wrongProtocolVersionCount = 0;
    uint8_t     protocolVersion = mesh::kProtocolVersion;
    lora::Sx1278RxDiagState sx1278{};
    std::string lastFailureReason = "NOT_SCHEDULED";
    std::string lastRadioTxDetail = "NONE";

    // Route-assign & priority Telegram diagnostic fields
    uint32_t    routeAssignSentCount = 0;
    uint32_t    routeAssignAckRxCount = 0;
    uint32_t    routeAssignTimeoutCount = 0;
    uint32_t    routeAssignAckMismatchCount = 0;
    uint32_t    routeAssignDuplicateSuppressedCount = 0;
    uint32_t    routeAssignRecoveryCount = 0;
    uint32_t    routeAssignQueueDepth = 0;
    uint32_t    routeAssignAwaitingAckCount = 0;
    uint32_t    routeNoticeSuppressedCount = 0;
    uint32_t    meshNoticeBufferDepth = 0;
    uint32_t    meshNoticeCoalescedCount = 0;
    uint32_t    meshNoticeCancelledCount = 0;
    uint32_t    meshNoticeDroppedCount = 0;
    uint32_t    tgP1QueueDepth = 0;
    uint32_t    tgP2QueueDepth = 0;
    uint32_t    tgP3QueueDepth = 0;
    uint32_t    tgNoticeCoalescedCount = 0;
    uint32_t    tgNoticeCancelledCount = 0;
    uint32_t    tgNoticeDroppedCount = 0;
    uint32_t    tgDeliveryFailCount = 0;
    uint32_t    tgLastNoticeLatencyMs = 0;
    uint32_t    tgMaxNoticeLatencyMs = 0;
    uint32_t    tgPollDurationMs = 0;
    uint32_t    tgGetUpdatesDelayMs = 0;
    uint32_t    tgMaxGetUpdatesDelayMs = 0;
    uint32_t    tgNoticeDispatchDurationMs = 0;
    uint32_t    tgMaxNoticeDispatchDurationMs = 0;

    // Boot/Reset/Brownout session correlation & extended LoRa/ACK diagnostics
    std::string bootSessionId = "B0-00000000";
    std::string resetReason = "UNKNOWN";
    bool        brownoutDetected = false;
    uint32_t    bootEpoch = 0;
    uint32_t    interruptedRouteAssignCount = 0;
    uint32_t    invalidPacketLenCount = 0;
    uint32_t    decodeInvalidMagicCount = 0;
    uint32_t    decodeCrc16FailCount = 0;
    uint32_t    duplicatePacketCount = 0;
    uint32_t    authFailCount = 0;
    uint32_t    txFailCount = 0;
    int16_t     lastRxRssi = -127;
    float       lastRxSnrDb = 0.0f;
    uint32_t    routeAssignAckStaleCount = 0;
    uint32_t    routeAssignAckDuplicateCount = 0;
    uint32_t    routeAssignAckMalformedCount = 0;

    // Extended Gateway RX / Protocol / Discovery diagnostics (Phase 2 & 9)
    uint32_t    rawRxPacketCount = 0;
    uint32_t    rawRxByteCount = 0;
    uint32_t    protocolRejectionCount = 0;
    uint32_t    discoveryAcceptedCount = 0;
    uint32_t    discoveryRejectedCount = 0;
    uint32_t    discoveryNewPendingCount = 0;
    uint32_t    discoveryUpdatedPendingCount = 0;
    uint32_t    discoveryUpdatedActiveCount = 0;
    uint32_t    discoveryRedetectedDeletedCount = 0;
    uint32_t    registryUpdateOkCount = 0;
    uint32_t    registryUpdateFailCount = 0;
    bool        hasLastDiscovery = false;
    uint64_t    lastDiscoveryPoleId = 0;
    int16_t     lastDiscoveryRssi = -127;
    float       lastDiscoverySnrDb = 0.0f;
    uint32_t    lastDiscoveryMs = 0;
    bool        hasLastRxMsg = false;
    uint8_t     lastRxMsgType = 0;
    std::string lastRejectionReason = "NONE";
    uint32_t    lastRejectionMs = 0;
};

enum class GatewayBeaconStage : uint8_t {
    NOT_SCHEDULED = 0,
    BLOCKED_BOOT_VALIDATION,
    RADIO_NOT_READY,
    BLOCKED_TX_PACER,
    PACKET_ENCODE_FAILED,
    LORA_TX_FAILED,
    LOCAL_TX_SUCCEEDED
};

const char* gatewayBeaconStageToString(GatewayBeaconStage stage);

class GatewayBeaconScheduler {
public:
    static constexpr uint32_t kDefaultIntervalMs       = 4000;
    static constexpr uint32_t kDefaultRetryAfterFailMs = 500;

    explicit GatewayBeaconScheduler(uint32_t intervalMs = kDefaultIntervalMs,
                                    uint32_t retryAfterFailMs = kDefaultRetryAfterFailMs);

    void reset();
    void noteBootValidationBlocked();
    bool isDue(uint32_t nowMs) const;
    bool evaluatePollDecision(bool radioReady, bool pacerAllowed, uint32_t nowMs);

    uint32_t beginAttempt();
    void recordEncodeResult(bool encodeOk, uint32_t nowMs);
    void recordTxResult(bool txOk, uint32_t nowMs, const char* txFailDetail = nullptr);

    uint32_t attemptCount() const { return attemptCount_; }
    uint32_t encodeOkCount() const { return encodeOkCount_; }
    uint32_t encodeFailCount() const { return encodeFailCount_; }
    uint32_t txOkCount() const { return txOkCount_; }
    uint32_t txFailCount() const { return txFailCount_; }
    uint32_t blockedPacerCount() const { return blockedPacerCount_; }
    uint32_t blockedRadioCount() const { return blockedRadioCount_; }
    uint32_t lastSeq() const { return lastSeq_; }
    uint32_t lastTxAttemptMs() const { return lastTxAttemptMs_; }
    bool hasLastSuccess() const { return hasLastSuccess_; }
    uint32_t lastSuccessMs() const { return lastSuccessMs_; }
    GatewayBeaconStage currentState() const { return currentState_; }
    GatewayBeaconStage lastTxResult() const { return lastTxResult_; }
    const std::string& lastFailureReason() const { return lastFailureReason_; }
    const std::string& lastRadioTxDetail() const { return lastRadioTxDetail_; }

private:
    uint32_t intervalMs_ = kDefaultIntervalMs;
    uint32_t retryAfterFailMs_ = kDefaultRetryAfterFailMs;
    bool     hasLastSuccess_ = false;
    uint32_t lastSuccessMs_ = 0;
    bool     hasLastFail_ = false;
    uint32_t lastFailMs_ = 0;
    bool     lastAttemptFailed_ = false;
    uint32_t beaconSeq_ = 0;
    uint32_t attemptCount_ = 0;
    uint32_t encodeOkCount_ = 0;
    uint32_t encodeFailCount_ = 0;
    uint32_t txOkCount_ = 0;
    uint32_t txFailCount_ = 0;
    uint32_t blockedPacerCount_ = 0;
    uint32_t blockedRadioCount_ = 0;
    uint32_t lastSeq_ = 0;
    uint32_t lastTxAttemptMs_ = 0;
    GatewayBeaconStage currentState_ = GatewayBeaconStage::NOT_SCHEDULED;
    GatewayBeaconStage lastTxResult_ = GatewayBeaconStage::NOT_SCHEDULED;
    std::string lastFailureReason_ = "NOT_SCHEDULED";
    std::string lastHardFailureReason_ = "NONE";
    std::string lastRadioTxDetail_ = "NONE";
};

std::string formatProvisionConfigLine(const GatewayConfig& cfg);
std::string formatGatewayConfigLine(const GatewayRuntimeDiagSnapshot& snap);
std::string formatGatewayMeshDiagLine(const GatewayRuntimeDiagSnapshot& snap);
std::string formatGatewayLoraDiagLine(const GatewayRuntimeDiagSnapshot& snap);
std::string formatGatewayDiscoveryDiagLine(const GatewayRuntimeDiagSnapshot& snap);
std::string formatGatewayRouteDiagLine(const GatewayRuntimeDiagSnapshot& snap);
std::string formatGatewayTelegramDiagLine(const GatewayRuntimeDiagSnapshot& snap);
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
    void setShowLoraDiagCallback(ShowConfigDiagCallback cb, void* ctx) {
        showLoraDiagCb_  = cb;
        showLoraDiagCtx_ = ctx;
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
    ShowConfigDiagCallback    showLoraDiagCb_    = nullptr;
    void*                     showLoraDiagCtx_   = nullptr;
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
    void setShowLoraDiagCallback(ShowConfigDiagCallback cb, void* ctx) {
        serialConsole_.setShowLoraDiagCallback(cb, ctx);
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
    bool clearWifiCredentials();
    bool clearAllConfig();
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
