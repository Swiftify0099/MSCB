#include "gateway_app.h"

#include <Arduino.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include "app_config.h"

namespace mscb {

namespace {

ResetReasonCode mapGwEspResetReason(esp_reset_reason_t reason) {
    switch (reason) {
        case ESP_RST_POWERON:    return ResetReasonCode::POWERON;
        case ESP_RST_EXT:        return ResetReasonCode::EXT;
        case ESP_RST_SW:         return ResetReasonCode::SW;
        case ESP_RST_PANIC:      return ResetReasonCode::PANIC;
        case ESP_RST_INT_WDT:    return ResetReasonCode::INT_WDT;
        case ESP_RST_TASK_WDT:   return ResetReasonCode::TASK_WDT;
        case ESP_RST_WDT:        return ResetReasonCode::WDT;
        case ESP_RST_DEEPSLEEP:  return ResetReasonCode::DEEPSLEEP;
        case ESP_RST_BROWNOUT:   return ResetReasonCode::BROWNOUT;
        case ESP_RST_SDIO:       return ResetReasonCode::SDIO;
#ifdef ESP_RST_USB
        case ESP_RST_USB:        return ResetReasonCode::USB;
#endif
#ifdef ESP_RST_JTAG
        case ESP_RST_JTAG:       return ResetReasonCode::JTAG;
#endif
#ifdef ESP_RST_PWR_GLITCH
        case ESP_RST_PWR_GLITCH: return ResetReasonCode::PWR_GLITCH;
#endif
#ifdef ESP_RST_CPU_LOCKUP
        case ESP_RST_CPU_LOCKUP: return ResetReasonCode::CPU_LOCKUP;
#endif
        default:                 return ResetReasonCode::UNKNOWN;
    }
}

} // namespace

GatewayApp::GatewayApp()
    : wifiManager_(configStore_),
      otaManager_(configStore_),
      gatewayMesh_(loraRadio_, poleRegistry_, configStore_, otaManager_),
      telegramService_(configStore_, wifiManager_, loraRadio_, poleRegistry_, gatewayMesh_, otaManager_) {}

void GatewayApp::begin() {
    bootResetReason_ = mapGwEspResetReason(esp_reset_reason());
    Serial.begin(115200);
    const uint32_t serialWaitStartMs = millis();
    while (!Serial && (millis() - serialWaitStartMs < 1500UL)) {
        delay(10);
    }
    delay(200);

#if defined(ARDUINO_USB_MODE)
    const int usbModeVal = ARDUINO_USB_MODE;
#else
    const int usbModeVal = -1;
#endif
#if defined(ARDUINO_USB_CDC_ON_BOOT)
    const int cdcOnBootVal = ARDUINO_USB_CDC_ON_BOOT;
#else
    const int cdcOnBootVal = 0;
#endif

    const esp_partition_t* runPart = esp_ota_get_running_partition();
    const char* partLabel = (runPart && runPart->label[0] != '\0') ? runPart->label : "unknown";
    const unsigned long partAddr = runPart ? static_cast<unsigned long>(runPart->address) : 0UL;

    Serial.println("====================================================");
    Serial.printf("MSCB Smart Street Light Gateway (%s)\n", MSCB_FW_VERSION);
    Serial.printf("Build: %s %s | Slot: %s (0x%06lX)\n",
                  __DATE__,
                  __TIME__,
                  partLabel,
                  partAddr);
    Serial.printf("Board: %s | Chip: %s | Target: ESP32-S3-WROOM + LoRa RA-02 433 MHz\n",
#if defined(ARDUINO_BOARD)
                  ARDUINO_BOARD,
#else
                  "ESP32-S3",
#endif
                  ESP.getChipModel());
    Serial.printf("[GatewayId] chip_mac=%012llX usb_mode=%d usb_cdc_on_boot=%d baud=115200\n",
                  static_cast<unsigned long long>(ESP.getEfuseMac() & 0xFFFFFFFFFFFFULL),
                  usbModeVal,
                  cdcOnBootVal);
    Serial.println("====================================================");

    configStore_.setNonceStore(&gwNonceStore_);
    gatewayMesh_.setNonceStore(&gwNonceStore_);

    configStoreOk_ = configStore_.begin();
    const uint32_t sessionNonceRaw =
        static_cast<uint32_t>(esp_random()) ^ static_cast<uint32_t>(ESP.getEfuseMac());
    const uint32_t sessionNonce = (sessionNonceRaw != 0) ? sessionNonceRaw : 1UL;
    gatewayMesh_.setBootSessionContext(configStore_.get().meshBootEpoch,
                                       sessionNonce,
                                       bootResetReason_);
    gatewayMesh_.setCommandIdStore(&gwCmdIdStore_);
    poleRegistryOk_ = poleRegistry_.begin();
    otaManager_.begin();
    loraRadio_.begin();
    gatewayMesh_.begin();
    configStore_.setMeshKeySyncCallback(
        [](void* ctx,
           bool& outReady,
           security::NonceManagerStatus& outStatus,
           std::string& outFingerprint) {
            auto* self = static_cast<GatewayApp*>(ctx);
            self->gatewayMesh_.syncSecurityKeyNow();
            outReady       = self->gatewayMesh_.isSecurityReady();
            outStatus      = self->gatewayMesh_.securityNonceStatus();
            outFingerprint = self->gatewayMesh_.keyFingerprint();
        },
        this);
    configStore_.setShowConfigDiagCallback(
        [](void* ctx) {
            auto* self = static_cast<GatewayApp*>(ctx);
            self->gatewayMesh_.syncSecurityKeyNow();
            const GatewayRuntimeDiagSnapshot snap = self->buildDiagSnapshot();
            Serial.println(formatGatewayConfigLine(snap).c_str());
            Serial.println(formatGatewayMeshDiagLine(snap).c_str());
            Serial.println(formatGatewayLoraDiagLine(snap).c_str());
            Serial.println(formatGatewayDiscoveryDiagLine(snap).c_str());
            Serial.println(formatGatewayRouteDiagLine(snap).c_str());
            Serial.println(formatGatewayTelegramDiagLine(snap).c_str());
            const auto routeDiags = self->gatewayMesh_.snapshotPoleRouteDiags();
            for (const auto& rd : routeDiags) {
                Serial.printf(
                    "[GatewayPoleRouteDiag] pole=%s hops=%u ra_tx=%lu ra_retry=%lu ack_rx=%lu mismatch=%lu "
                    "timeout=%lu dup_suppressed=%lu last_ep=%lu last_ack_ep=%lu trigger=%s result=%s\n",
                    mesh::formatNodeId(rd.poleId).c_str(),
                    static_cast<unsigned>(rd.lastHopCount),
                    static_cast<unsigned long>(rd.routeAssignTxCount),
                    static_cast<unsigned long>(rd.routeAssignRetryCount),
                    static_cast<unsigned long>(rd.ackRxCount),
                    static_cast<unsigned long>(rd.ackMismatchCount),
                    static_cast<unsigned long>(rd.timeoutCount),
                    static_cast<unsigned long>(rd.dupSuppressedCount),
                    static_cast<unsigned long>(rd.lastEpoch),
                    static_cast<unsigned long>(rd.lastAckEpoch),
                    rd.lastTrigger,
                    rd.lastResult);
            }
            const auto perPoleDiags = self->gatewayMesh_.snapshotPoleCmdDiags();
            const auto latestPerPole = self->gatewayMesh_.snapshotLatestCommandsPerPole();
            if (latestPerPole.empty()) {
                Serial.println("[GatewayCmd] none (no commands dispatched yet)");
                return;
            }
            for (const auto& cmd : latestPerPole) {
                uint32_t poleTx = 0;
                uint32_t poleAck = 0;
                uint32_t poleTo = 0;
                std::string detail = cmd.detail;
                for (const auto& pd : perPoleDiags) {
                    if (pd.poleId == cmd.targetPoleId) {
                        poleTx  = pd.cmdTxCount;
                        poleAck = pd.ackRxCount;
                        poleTo  = pd.cmdTimeoutCount;
                        if (detail.empty() && pd.lastFinalResult[0] != '\0') {
                            detail = pd.lastFinalResult;
                        }
                        break;
                    }
                }
                Serial.println(formatGatewayCmdLine(cmd.targetPoleId,
                                                    cmd.commandId,
                                                    cmd.seq,
                                                    CommandManager::statusToString(cmd.status),
                                                    cmd.attemptCount,
                                                    cmd.maxAttempts,
                                                    poleTx,
                                                    poleAck,
                                                    poleTo,
                                                    detail).c_str());
            }
        },
        this);
    configStore_.setShowRelayDiagCallback(
        [](void* ctx) {
            auto* self = static_cast<GatewayApp*>(ctx);
            const auto& cfg = self->configStore_.get();
            const auto nonceSt = self->gatewayMesh_.securityNonceStatus();
            const bool nonceReady = self->gatewayMesh_.isSecurityReady() &&
                                    (nonceSt == security::NonceManagerStatus::READY);
            const char* nonceReason = nonceReady
                ? "NONE"
                : (cfg.hasCorruptMeshKey && nonceSt == security::NonceManagerStatus::UNINITIALIZED
                       ? "CORRUPT_KEY_IN_NVS"
                       : (!cfg.hasMeshKey() && nonceSt == security::NonceManagerStatus::UNINITIALIZED
                              ? "KEY_MISSING"
                              : security::NonceManager::statusToString(nonceSt)));
            Serial.printf(
                "[GatewayRelayDiag] lora_ready=%s (%s) | %s KEY_FINGERPRINT=%s | %s NONCE_FAILURE_REASON=%s | "
                "total_cmd_tx=%lu total_retry=%lu ack_rx=%lu ack_auth_fail=%lu ack_unmatched=%lu cmd_timeout=%lu\n",
                self->loraRadio_.isReady() ? "YES" : "NO",
                self->loraRadio_.statusSummary().c_str(),
                cfg.hasMeshKey() ? "KEY_PRESENT" : "KEY_MISSING",
                self->gatewayMesh_.keyFingerprint().c_str(),
                nonceReady ? "NONCE_MANAGER_READY" : "NONCE_MANAGER_FAILED",
                nonceReason,
                static_cast<unsigned long>(self->gatewayMesh_.relayCmdTxCount()),
                static_cast<unsigned long>(self->gatewayMesh_.relayCmdRetryCount()),
                static_cast<unsigned long>(self->gatewayMesh_.ackRxCount()),
                static_cast<unsigned long>(self->gatewayMesh_.ackAuthFailCount()),
                static_cast<unsigned long>(self->gatewayMesh_.unmatchedAckCount()),
                static_cast<unsigned long>(self->gatewayMesh_.commandTimeoutCount()));
            const GatewayRuntimeDiagSnapshot routeSnap = self->buildDiagSnapshot();
            Serial.println(formatGatewayRouteDiagLine(routeSnap).c_str());
            Serial.println(formatGatewayTelegramDiagLine(routeSnap).c_str());
            const auto diags = self->gatewayMesh_.snapshotPoleCmdDiags();
            const auto poles = self->poleRegistry_.snapshotByState(PoleRegState::ACTIVE);
            if (diags.empty() && poles.empty()) {
                Serial.println("[GatewayRelayDiag] No active Poles or command history recorded yet.");
                return;
            }
            for (const auto& p : poles) {
                bool found = false;
                for (const auto& d : diags) {
                    if (d.poleId == p.poleId) {
                        found = true;
                        const char* relayStateStr =
                            (d.lastRelayState == static_cast<uint8_t>(security::RelayOutputState::ON)) ? "ON"
                            : ((d.lastRelayState == static_cast<uint8_t>(security::RelayOutputState::OFF)) ? "OFF" : "UNKNOWN");
                        const char* rbStr = (d.lastGpioReadback == 0xFF) ? "N/A"
                            : (d.lastGpioReadback ? "HIGH" : "LOW");
                        Serial.printf(
                            "[GatewayPoleDiag] pole=%s name=\"%s\" hops=%u cmd_tx=%lu retry=%lu ack_rx=%lu auth_fail=%lu unmatched=%lu timeout=%lu "
                            "last_cmd=#%lu last_seq=%lu last_dest=%s attempt=%u/%u pkt_id=%lu timeout_ms=%lu tx=%s retry_sched=%s ack_auth=%s ack_match=%s final_relay=%s gpio_rb=%s result=%s fail_reason=\"%s\"\n",
                            mesh::formatNodeId(d.poleId).c_str(),
                            p.name.c_str(),
                            static_cast<unsigned>(p.hopCount),
                            static_cast<unsigned long>(d.cmdTxCount),
                            static_cast<unsigned long>(d.cmdRetryCount),
                            static_cast<unsigned long>(d.ackRxCount),
                            static_cast<unsigned long>(d.ackAuthFailCount),
                            static_cast<unsigned long>(d.ackUnmatchedCount),
                            static_cast<unsigned long>(d.cmdTimeoutCount),
                            static_cast<unsigned long>(d.lastCommandId),
                            static_cast<unsigned long>(d.lastSeq),
                            d.lastDestPoleId ? mesh::formatNodeId(d.lastDestPoleId).c_str() : "NONE",
                            static_cast<unsigned>(d.lastAttempt),
                            static_cast<unsigned>(d.lastMaxAttempts),
                            static_cast<unsigned long>(d.lastPacketId),
                            static_cast<unsigned long>(d.lastTimeoutMs),
                            d.lastTxResult,
                            d.lastRetrySched,
                            d.lastAckAuth,
                            d.lastAckMatch,
                            relayStateStr,
                            rbStr,
                            d.lastFinalResult,
                            d.lastFailureReason);
                        break;
                    }
                }
                if (!found) {
                    Serial.printf("[GatewayPoleDiag] pole=%s name=\"%s\" hops=%u cmd_tx=0 retry=0 ack_rx=0 auth_fail=0 unmatched=0 timeout=0 (no commands dispatched)\n",
                                  mesh::formatNodeId(p.poleId).c_str(),
                                  p.name.c_str(),
                                  static_cast<unsigned>(p.hopCount));
                }
            }
            for (const auto& d : diags) {
                bool inActive = false;
                for (const auto& p : poles) {
                    if (p.poleId == d.poleId) {
                        inActive = true;
                        break;
                    }
                }
                if (!inActive) {
                    Serial.printf(
                        "[GatewayPoleDiag] pole=%s cmd_tx=%lu retry=%lu ack_rx=%lu auth_fail=%lu unmatched=%lu timeout=%lu "
                        "last_cmd=#%lu last_seq=%lu result=%s\n",
                        mesh::formatNodeId(d.poleId).c_str(),
                        static_cast<unsigned long>(d.cmdTxCount),
                        static_cast<unsigned long>(d.cmdRetryCount),
                        static_cast<unsigned long>(d.ackRxCount),
                        static_cast<unsigned long>(d.ackAuthFailCount),
                        static_cast<unsigned long>(d.ackUnmatchedCount),
                        static_cast<unsigned long>(d.cmdTimeoutCount),
                        static_cast<unsigned long>(d.lastCommandId),
                        static_cast<unsigned long>(d.lastSeq),
                        d.lastFinalResult);
                }
            }
        },
        this);
    configStore_.setShowLoraDiagCallback(
        [](void* ctx) {
            auto* self = static_cast<GatewayApp*>(ctx);
            self->gatewayMesh_.syncSecurityKeyNow();
            const GatewayRuntimeDiagSnapshot snap = self->buildDiagSnapshot();
            Serial.println(formatGatewayLoraDiagLine(snap).c_str());
            Serial.println(formatGatewayDiscoveryDiagLine(snap).c_str());
            Serial.println(formatGatewayRouteDiagLine(snap).c_str());
            Serial.println(formatGatewayTelegramDiagLine(snap).c_str());
        },
        this);
    wifiManager_.begin();
    telegramServiceOk_ = telegramService_.begin();

    const auto bootState = otaManager_.beginBootValidation(millis());
    Serial.printf("[GatewayOTA] Initial BootState=%s (%s)\n",
                  ota::OtaBootValidator::stateToString(bootState),
                  ota::OtaBootValidator::imageStateToString(otaManager_.bootValidator().initialImageState()));
    evaluateGatewayBootValidation();
    if (!otaManager_.bootValidator().isLocalValidationComplete() ||
        otaManager_.bootValidator().state() == ota::OtaBootState::LOCAL_HEALTH_FAILED ||
        otaManager_.bootValidator().state() == ota::OtaBootState::ROLLBACK_FAILED ||
        otaManager_.bootValidator().state() == ota::OtaBootState::ROLLBACK_REQUESTED) {
        normalLoopActive_ = false;
        gatewayMesh_.noteBootValidationHalted();
    }

    const bool localHwHealthy = configStoreOk_ && poleRegistryOk_ && loraRadio_.isReady() &&
                                gatewayMesh_.isOperational() && telegramServiceOk_;
    const GatewayRuntimeDiagSnapshot bootSnap = buildDiagSnapshot();
    if (bootSnap.brownoutDetected) {
        Serial.printf("[GatewayBoot] WARNING: Hardware BROWNOUT reset detected (reset_reason=%s boot_session=%s). Physical inspection of 5V/3.3V power supply and decoupling required; interrupted relay commands are NOT auto-replayed.\n",
                      bootSnap.resetReason.c_str(),
                      bootSnap.bootSessionId.c_str());
    }
    Serial.printf("[GatewayBoot] gw_id=%s fw=%s boot_session=%s reset_reason=%s brownout=%s interrupted_ra=%lu config_store=%s pole_registry=%s(active=%lu,pending=%lu,deleted=%lu) "
                  "lora=%s lora_detail=\"%s\" %s KEY_FINGERPRINT=%s %s NONCE_FAILURE_REASON=%s "
                  "ota_boot_state=%s(%s) ota_failure_reason=\"%s\" gw_state=%s\n",
                  bootSnap.gatewayId.empty() ? "<unset>" : bootSnap.gatewayId.c_str(),
                  bootSnap.firmwareVersion.c_str(),
                  bootSnap.bootSessionId.c_str(),
                  bootSnap.resetReason.c_str(),
                  bootSnap.brownoutDetected ? "YES" : "NO",
                  static_cast<unsigned long>(bootSnap.interruptedRouteAssignCount),
                  bootSnap.configStoreOk ? "OK" : "FAILED",
                  bootSnap.poleRegistryOk ? "OK" : "FAILED",
                  static_cast<unsigned long>(bootSnap.registryActiveCount),
                  static_cast<unsigned long>(bootSnap.registryPendingCount),
                  static_cast<unsigned long>(bootSnap.registryDeletedCount),
                  bootSnap.loraState.c_str(),
                  bootSnap.loraDetail.c_str(),
                  bootSnap.keyPresent ? "KEY_PRESENT" : "KEY_MISSING",
                  bootSnap.keyFingerprint.c_str(),
                  bootSnap.nonceManagerReady ? "NONCE_MANAGER_READY" : "NONCE_MANAGER_FAILED",
                  bootSnap.nonceFailureReason.c_str(),
                  bootSnap.otaBootState.c_str(),
                  bootSnap.otaImageState.c_str(),
                  bootSnap.otaFailureReason.c_str(),
                  bootSnap.localHealthState.c_str());
    Serial.printf("[Gateway] Local Hardware Health=%s (lora=%s, registry=%s, config=%s, tg_service=%s)\n",
                  localHwHealthy ? "HEALTHY" : "DEGRADED/BLOCKED",
                  loraRadio_.statusSummary().c_str(),
                  poleRegistryOk_ ? "OK" : "FAIL",
                  configStoreOk_ ? "OK" : "FAIL",
                  telegramServiceOk_ ? "OK" : "FAIL");
    Serial.println("[Gateway] Serial CLI ready at 115200 baud (send SHOW_CONFIG, SHOW_RELAY_DIAG, or SHOW_LORA_DIAG; line ending: Newline or Both NL & CR).");
}

GatewayRuntimeDiagSnapshot GatewayApp::buildDiagSnapshot() const {
    GatewayRuntimeDiagSnapshot snap;
    const auto& cfg = configStore_.get();
    snap.gatewayId       = cfg.gatewayId;
    snap.firmwareVersion = MSCB_FW_VERSION;
    snap.configStoreOk   = configStoreOk_;
    snap.poleRegistryOk  = poleRegistryOk_;
    snap.registryActiveCount  = static_cast<uint32_t>(poleRegistry_.countByState(PoleRegState::ACTIVE));
    snap.registryPendingCount = static_cast<uint32_t>(poleRegistry_.countByState(PoleRegState::PENDING));
    snap.registryDeletedCount = static_cast<uint32_t>(poleRegistry_.countByState(PoleRegState::DELETED));
    snap.registryPersistFailCount = poleRegistry_.persistFailureCount();
    snap.registryLastPersistOk    = poleRegistry_.lastPersistSucceeded();

    snap.loraReady = loraRadio_.isReady();
    snap.loraState = loraRadio_.isReady()
        ? "READY"
        : (loraRadio_.status() == LoraInitStatus::PIN_CONFLICT ? "PIN_CONFLICT" : "INIT_FAILED");
    snap.loraDetail = loraRadio_.statusSummary().c_str();

    snap.keyPresent     = cfg.hasMeshKey();
    snap.keyCorrupt     = cfg.hasCorruptMeshKey;
    snap.keyFingerprint = gatewayMesh_.keyFingerprint();

    const auto nonceSt    = gatewayMesh_.securityNonceStatus();
    const bool nonceReady = gatewayMesh_.isSecurityReady() &&
                            (nonceSt == security::NonceManagerStatus::READY);
    snap.nonceManagerReady = nonceReady;
    snap.nonceFailureReason = nonceReady
        ? "NONE"
        : (cfg.hasCorruptMeshKey && nonceSt == security::NonceManagerStatus::UNINITIALIZED
               ? "CORRUPT_KEY_IN_NVS"
               : (!cfg.hasMeshKey() && nonceSt == security::NonceManagerStatus::UNINITIALIZED
                      ? "KEY_MISSING"
                      : security::NonceManager::statusToString(nonceSt)));
    snap.secReady = gatewayMesh_.isSecurityReady();

    const auto& bv = otaManager_.bootValidator();
    snap.otaBootState     = ota::OtaBootValidator::stateToString(bv.state());
    snap.otaImageState    = ota::OtaBootValidator::imageStateToString(bv.initialImageState());
    snap.otaFailureReason = bv.failureReason().empty() ? "NONE" : bv.failureReason();

    const bool bootHalted =
        (bv.state() == ota::OtaBootState::LOCAL_HEALTH_FAILED ||
         bv.state() == ota::OtaBootState::ROLLBACK_FAILED ||
         bv.state() == ota::OtaBootState::ROLLBACK_REQUESTED);
    const bool hwHealthy = configStoreOk_ && poleRegistryOk_ && loraRadio_.isReady() &&
                           gatewayMesh_.isOperational() && telegramServiceOk_;
    if (bootHalted) {
        snap.localHealthState = "HALTED_BOOT_VALIDATION";
    } else if (!bv.isLocalValidationComplete()) {
        snap.localHealthState = "VALIDATING";
    } else if (hwHealthy) {
        snap.localHealthState = "HEALTHY";
    } else {
        snap.localHealthState = "DEGRADED";
    }

    snap.telegramServiceOk   = telegramServiceOk_;
    snap.telegramApiVerified = telegramService_.isApiVerified();
    snap.beaconTxCount       = gatewayMesh_.beaconTxCount();
    snap.discoveryRxCount    = gatewayMesh_.discoveryRxCount();
    snap.discoveryFailCount  = gatewayMesh_.discoveryDecodeFailCount();
    snap.newPendingCount     = gatewayMesh_.registryNewPendingCount();
    snap.tgNoticeOkCount     = gatewayMesh_.noticeQueueOkCount();
    snap.tgNoticeFailCount   = gatewayMesh_.noticeQueueFailCount();
    snap.cmdTxCount          = gatewayMesh_.relayCmdTxCount();
    snap.cmdRetryCount       = gatewayMesh_.relayCmdRetryCount();
    snap.cmdTimeoutCount     = gatewayMesh_.commandTimeoutCount();
    snap.ackRxCount          = gatewayMesh_.ackRxCount();
    snap.ackAuthFailCount    = gatewayMesh_.ackAuthFailCount();
    snap.ackUnmatchedCount   = gatewayMesh_.unmatchedAckCount();

    snap.normalLoopActive        = normalLoopActive_;
    snap.meshPollCount           = gatewayMesh_.meshPollCount();
    const auto& rf               = lora::kActiveRadioConfig;
    snap.radioFrequencyHz        = rf.frequencyHz;
    snap.radioSpreadingFactor    = rf.spreadingFactor;
    snap.radioBandwidthHz        = rf.signalBandwidth;
    snap.radioCodingRateDenom    = rf.codingRateDenom;
    snap.radioPreambleSymbols    = rf.preambleSymbols;
    snap.radioCrcEnabled         = rf.crcEnabled;
    snap.radioTxPowerDbm         = rf.txPowerDbm;
    snap.radioSyncWord           = rf.syncWord;
    snap.radioImplicitHeader     = rf.implicitHeader;
    const auto& pins             = loraRadio_.resolvedPins();
    snap.pinNss                  = pins.nss;
    snap.pinRst                  = pins.rst;
    snap.pinDio0                 = pins.dio0;
    snap.pinSck                  = pins.sck;
    snap.pinMiso                 = pins.miso;
    snap.pinMosi                 = pins.mosi;
    snap.beaconAttemptCount      = gatewayMesh_.beaconAttemptCount();
    snap.beaconEncodeOkCount     = gatewayMesh_.beaconEncodeOkCount();
    snap.beaconTxFailCount       = gatewayMesh_.beaconTxFailCount();
    snap.beaconBlockedPacerCount = gatewayMesh_.beaconBlockedPacerCount();
    snap.beaconLastSeq           = gatewayMesh_.beaconLastSeq();
    snap.beaconSchedulerState    = gatewayMesh_.beaconSchedulerStateStr();
    snap.beaconLastTxResult      = gatewayMesh_.beaconLastTxResultStr();
    snap.beaconLastTxMs          = gatewayMesh_.beaconLastTxMs();
    snap.meshTxCount               = gatewayMesh_.txPacketCount();
    snap.meshRxCount               = gatewayMesh_.rxPacketCount();
    snap.packetDecodeOkCount       = gatewayMesh_.packetDecodeOkCount();
    snap.packetDecodeFailCount     = gatewayMesh_.packetDecodeFailCount();
    snap.wrongProtocolVersionCount = gatewayMesh_.wrongProtocolVersionCount();
    snap.protocolVersion           = mesh::kProtocolVersion;
    snap.sx1278                    = loraRadio_.rxDiagState();
    snap.lastFailureReason       = gatewayMesh_.lastFailureReason();
    snap.lastRadioTxDetail       = loraRadio_.isReady()
        ? gatewayMesh_.lastRadioTxDetail()
        : std::string(loraRadio_.statusSummary().c_str());

    snap.routeAssignSentCount                = gatewayMesh_.routeAssignSentCount();
    snap.routeAssignAckRxCount               = gatewayMesh_.routeAssignAckRxCount();
    snap.routeAssignTimeoutCount             = gatewayMesh_.routeAssignTimeoutCount();
    snap.routeAssignAckMismatchCount         = gatewayMesh_.routeAssignAckMismatchCount();
    snap.routeAssignDuplicateSuppressedCount = gatewayMesh_.routeAssignDuplicateSuppressedCount();
    snap.routeAssignRecoveryCount            = gatewayMesh_.routeAssignRecoveryCount();
    snap.routeAssignQueueDepth               = static_cast<uint32_t>(gatewayMesh_.routeAssignQueueDepth());
    snap.routeAssignAwaitingAckCount         = static_cast<uint32_t>(gatewayMesh_.routeAssignAwaitingAckCount());
    snap.routeNoticeSuppressedCount          = gatewayMesh_.routeNoticeSuppressedCount();
    snap.meshNoticeBufferDepth               = static_cast<uint32_t>(gatewayMesh_.meshNoticeBufferDepth());
    snap.meshNoticeCoalescedCount            = gatewayMesh_.meshNoticeCoalescedCount();
    snap.meshNoticeCancelledCount            = gatewayMesh_.meshNoticeCancelledCount();
    snap.meshNoticeDroppedCount              = gatewayMesh_.meshNoticeDroppedCount();

    snap.tgP1QueueDepth                      = static_cast<uint32_t>(telegramService_.tgPriority1QueueDepth());
    snap.tgP2QueueDepth                      = static_cast<uint32_t>(telegramService_.tgPriority2QueueDepth());
    snap.tgP3QueueDepth                      = static_cast<uint32_t>(telegramService_.tgPriority3QueueDepth());
    snap.tgNoticeCoalescedCount              = telegramService_.tgNoticeCoalescedCount();
    snap.tgNoticeCancelledCount              = telegramService_.tgNoticeCancelledCount();
    snap.tgNoticeDroppedCount                = telegramService_.tgNoticeDroppedCount();
    snap.tgDeliveryFailCount                 = telegramService_.tgDeliveryFailCount();
    snap.tgLastNoticeLatencyMs               = telegramService_.tgLastNoticeLatencyMs();
    snap.tgMaxNoticeLatencyMs                = telegramService_.tgMaxNoticeLatencyMs();
    snap.tgPollDurationMs                    = telegramService_.lastPollDurationMs();
    snap.tgGetUpdatesDelayMs                 = telegramService_.lastGetUpdatesDelayMs();
    snap.tgMaxGetUpdatesDelayMs              = telegramService_.maxGetUpdatesDelayMs();
    snap.tgNoticeDispatchDurationMs          = telegramService_.lastNoticeDispatchDurationMs();
    snap.tgMaxNoticeDispatchDurationMs       = telegramService_.maxNoticeDispatchDurationMs();

    snap.bootSessionId                       = gatewayMesh_.bootSessionIdStr();
    snap.resetReason                         = resetReasonToString(gatewayMesh_.bootSession().resetReason);
    snap.brownoutDetected                    = gatewayMesh_.bootSession().brownoutDetected;
    snap.bootEpoch                           = gatewayMesh_.bootSession().bootEpoch;
    snap.interruptedRouteAssignCount         = gatewayMesh_.bootSession().interruptedRouteAssignCount;
    snap.invalidPacketLenCount               = gatewayMesh_.invalidPacketLenCount();
    snap.decodeInvalidMagicCount             = gatewayMesh_.decodeInvalidMagicCount();
    snap.decodeCrc16FailCount                = gatewayMesh_.decodeCrc16FailCount();
    snap.duplicatePacketCount                = gatewayMesh_.duplicatePacketCount();
    snap.authFailCount                       = gatewayMesh_.authFailCount();
    snap.txFailCount                         = gatewayMesh_.txFailCount();
    snap.lastRxRssi                          = gatewayMesh_.lastRxRssi();
    snap.lastRxSnrDb                         = gatewayMesh_.lastRxSnrDb();
    snap.routeAssignAckStaleCount            = gatewayMesh_.routeAssignAckStaleCount();
    snap.routeAssignAckDuplicateCount        = gatewayMesh_.routeAssignAckDuplicateCount();
    snap.routeAssignAckMalformedCount        = gatewayMesh_.routeAssignAckMalformedCount();
    snap.rawRxPacketCount                    = gatewayMesh_.rawRxPacketCount();
    snap.rawRxByteCount                      = gatewayMesh_.rawRxByteCount();
    snap.protocolRejectionCount              = gatewayMesh_.protocolRejectionCount();
    snap.discoveryRxCount                    = gatewayMesh_.discoveryRxCount();
    snap.discoveryAcceptedCount              = gatewayMesh_.discoveryAcceptedCount();
    snap.discoveryRejectedCount              = gatewayMesh_.discoveryRejectedCount();
    snap.discoveryNewPendingCount            = gatewayMesh_.discoveryNewPendingCount();
    snap.discoveryUpdatedPendingCount        = gatewayMesh_.discoveryUpdatedPendingCount();
    snap.discoveryUpdatedActiveCount         = gatewayMesh_.discoveryUpdatedActiveCount();
    snap.discoveryRedetectedDeletedCount     = gatewayMesh_.discoveryRedetectedDeletedCount();
    snap.registryUpdateOkCount               = gatewayMesh_.registryUpdateOkCount();
    snap.registryUpdateFailCount             = gatewayMesh_.registryUpdateFailCount();
    snap.hasLastDiscovery                    = gatewayMesh_.hasLastDiscovery();
    snap.lastDiscoveryPoleId                 = gatewayMesh_.lastDiscoveryPoleId();
    snap.lastDiscoveryRssi                   = gatewayMesh_.lastDiscoveryRssi();
    snap.lastDiscoverySnrDb                  = gatewayMesh_.lastDiscoverySnrDb();
    snap.lastDiscoveryMs                     = gatewayMesh_.lastDiscoveryMs();
    snap.hasLastRxMsg                        = gatewayMesh_.hasLastRxMsg();
    snap.lastRxMsgType                       = gatewayMesh_.lastRxMsgType();
    snap.lastRejectionReason                 = gatewayMesh_.lastRejectionReason();
    snap.lastRejectionMs                     = gatewayMesh_.lastRejectionMs();
    return snap;
}

void GatewayApp::evaluateGatewayBootValidation() {
    auto& validator = otaManager_.bootValidator();
    if (validator.isLocalValidationComplete() ||
        validator.state() == ota::OtaBootState::ROLLBACK_FAILED ||
        validator.state() == ota::OtaBootState::LOCAL_HEALTH_FAILED ||
        validator.state() == ota::OtaBootState::ROLLBACK_REQUESTED) {
        return;
    }

    const auto& cfg = configStore_.get();
    ota::OtaLocalHealthChecks checks;
    checks.runningPartitionValid = validator.runningPartition().valid;
    checks.appDescReadable       = validator.runningPartition().appDescReadable;
    checks.sessionMatchesTarget  =
        !cfg.gwOtaPendingVerify ||
        cfg.gwOtaTargetPartAddr == 0 ||
        validator.runningPartition().address == cfg.gwOtaTargetPartAddr;

    checks.nvsAccessible = configStoreOk_;
    checks.identityValid = !cfg.gatewayId.empty();
    checks.configValid   = configStoreOk_ && !cfg.gatewayId.empty();

    checks.securityRequired  = cfg.hasMeshKey();
    checks.meshKeyLoaded     = gatewayMesh_.isSecurityReady();
    checks.nonceManagerReady = gatewayMesh_.securityNonceStatus() == security::NonceManagerStatus::READY;

    // A LoRa Gateway cannot be declared locally healthy when its required LoRa subsystem is unavailable.
    checks.radioRequired    = true;
    checks.radioInitialized = loraRadio_.isReady();
    checks.storageHealthy   = poleRegistryOk_;

    checks.meshInitialized     = gatewayMesh_.isOperational();
    checks.servicesInitialized = telegramServiceOk_;

    if (!checks.allRequiredPassed()) {
        checks.fatalInitError = true;
        checks.fatalReason    = checks.describeFailure();
    }

    const auto nextState = otaManager_.evaluateLocalBootHealth(checks, millis());
    if (nextState == ota::OtaBootState::APP_MARKED_VALID ||
        nextState == ota::OtaBootState::GW_CONFIRM_PENDING) {
        Serial.printf("[GatewayOTA] Local health checks passed -> marked VALID (%s).\n",
                      ota::OtaBootValidator::stateToString(nextState));
    } else if (nextState == ota::OtaBootState::ROLLBACK_FAILED ||
               nextState == ota::OtaBootState::LOCAL_HEALTH_FAILED) {
        Serial.printf("[GatewayOTA] CRITICAL: Local health check failed (%s), state=%s err=%ld.\n",
                      validator.failureReason().c_str(),
                      ota::OtaBootValidator::stateToString(nextState),
                      static_cast<long>(validator.lastApiError()));
    }
}

void GatewayApp::processPendingTelegramActions() {
    PendingGatewayAction action{};
    while (telegramService_.dequeueAction(action)) {
        const uint32_t epoch = millis() / 1000UL;
        std::string err;

        switch (action.type) {
            case RouterActionType::UPDATE_WIFI: {
                const std::string targetPass = action.keepExistingPassword
                    ? configStore_.get().wifiPassword
                    : std::string(action.password);
                if (!wifiManager_.requestCredentialUpdate(action.ssid, targetPass, err)) {
                    telegramService_.sendActionNotice(action.chatId,
                                                      std::string("Wi-Fi update rejected: ") + err);
                }
                break;
            }
            case RouterActionType::RECONNECT_WIFI:
                wifiManager_.requestReconnect();
                break;

            case RouterActionType::REGISTER_POLE:
                if (poleRegistry_.registerPendingPole(action.targetPoleId,
                                                      action.poleName,
                                                      action.poleLocation,
                                                      action.selectedParentId,
                                                      epoch,
                                                      err)) {
                    gatewayMesh_.resetRouteNoticeTracking(action.targetPoleId);
                    std::string raDetail;
                    const bool pushed = gatewayMesh_.sendRouteAssign(action.targetPoleId, &raDetail);
                    telegramService_.sendActionNotice(
                        action.chatId,
                        "New Pole '" + std::string(action.poleName) + "' (" +
                        mesh::formatNodeId(action.targetPoleId) + ") SAVED in Gateway Registry (Route Confirmation PENDING).\n" +
                        (pushed ? "ROUTE_ASSIGN local TX OK — NOT confirmed operational until destination ROUTE_ASSIGN_ACK arrives."
                                : (gatewayMesh_.isOperational()
                                       ? (std::string("Route assignment status: ") + raDetail)
                                       : " (Saved in Registry; LoRa radio offline — awaiting ROUTE_ASSIGN_ACK).")),
                        true);
                } else {
                    telegramService_.sendActionNotice(action.chatId,
                                                      std::string("Registration failed: ") + err,
                                                      true);
                }
                break;

            case RouterActionType::DELETE_POLE:
                if (poleRegistry_.deletePole(action.targetPoleId, epoch, err)) {
                    gatewayMesh_.resetRouteNoticeTracking(action.targetPoleId);
                    std::string raDetail;
                    const bool pushed = gatewayMesh_.sendRouteAssign(action.targetPoleId, &raDetail);
                    telegramService_.sendActionNotice(
                        action.chatId,
                        "Pole " + mesh::formatNodeId(action.targetPoleId) +
                        " soft-deleted in Gateway Registry (persisted to flash). Re-detection will NOT auto-activate it.\n" +
                        (pushed ? "ROUTE_ASSIGN (DELETED) local TX OK; awaiting destination ROUTE_ASSIGN_ACK."
                                : (gatewayMesh_.isOperational()
                                       ? (std::string("Route update status: ") + raDetail)
                                       : " (Saved in Registry; LoRa radio offline).")),
                        true);
                } else {
                    telegramService_.sendActionNotice(action.chatId,
                                                      std::string("Delete failed: ") + err,
                                                      true);
                }
                break;

            case RouterActionType::RESTORE_POLE:
                if (poleRegistry_.restoreDeletedPole(action.targetPoleId, epoch, err)) {
                    gatewayMesh_.resetRouteNoticeTracking(action.targetPoleId);
                    std::string raDetail;
                    const bool pushed = gatewayMesh_.sendRouteAssign(action.targetPoleId, &raDetail);
                    telegramService_.sendActionNotice(
                        action.chatId,
                        "Deleted Pole " + mesh::formatNodeId(action.targetPoleId) +
                        " restore SAVED in Gateway Registry (Route Confirmation PENDING).\n" +
                        (pushed ? "ROUTE_ASSIGN local TX OK — NOT confirmed operational until destination ROUTE_ASSIGN_ACK arrives."
                                : (gatewayMesh_.isOperational()
                                       ? (std::string("Route assignment status: ") + raDetail)
                                       : " (Saved in Registry; LoRa radio offline — awaiting ROUTE_ASSIGN_ACK).")),
                        true);
                } else {
                    telegramService_.sendActionNotice(action.chatId,
                                                      std::string("Restore failed: ") + err,
                                                      true);
                }
                break;

            case RouterActionType::REREGISTER_POLE:
                if (poleRegistry_.reregisterDeletedPole(action.targetPoleId,
                                                        action.poleName,
                                                        action.poleLocation,
                                                        action.selectedParentId,
                                                        epoch,
                                                        err)) {
                    gatewayMesh_.resetRouteNoticeTracking(action.targetPoleId);
                    std::string raDetail;
                    const bool pushed = gatewayMesh_.sendRouteAssign(action.targetPoleId, &raDetail);
                    telegramService_.sendActionNotice(
                        action.chatId,
                        "Deleted Pole Re-registration SAVED in Gateway Registry (Route Confirmation PENDING).\n"
                        "Pole: '" + std::string(action.poleName) + "' (" +
                        mesh::formatNodeId(action.targetPoleId) + ")\n"
                        "Parent: " + mesh::formatNodeId(action.selectedParentId) + "\n" +
                        (pushed ? "ROUTE_ASSIGN local TX OK — Relay control remains locked until destination Pole confirms ROUTE_ASSIGN_ACK."
                                : (gatewayMesh_.isOperational()
                                       ? (std::string("Route assignment status: ") + raDetail + " — awaiting destination ROUTE_ASSIGN_ACK.")
                                       : " (Saved in Registry; LoRa radio offline — awaiting ROUTE_ASSIGN_ACK).")),
                        true);
                } else {
                    telegramService_.sendActionNotice(action.chatId,
                                                      std::string("Re-register failed: ") + err,
                                                      true);
                }
                break;

            case RouterActionType::MESH_PING_POLE:
                if (!gatewayMesh_.sendMeshPing(action.targetPoleId, err)) {
                    telegramService_.sendActionNotice(action.chatId,
                                                      std::string("Mesh Ping failed: ") + err,
                                                      true);
                }
                break;

            case RouterActionType::POLE_ON:
            case RouterActionType::POLE_OFF:
            case RouterActionType::BRANCH_ON:
            case RouterActionType::BRANCH_OFF:
            case RouterActionType::ALL_ON:
            case RouterActionType::ALL_OFF: {
                const uint8_t act = (action.type == RouterActionType::POLE_ON ||
                                     action.type == RouterActionType::BRANCH_ON ||
                                     action.type == RouterActionType::ALL_ON) ? 1 : 0;
                CommandScope scope = CommandScope::INDIVIDUAL;
                std::vector<CommandTargetSpec> targets;
                std::string singleRejectReason;
                size_t skippedUnconfirmedCount = 0;

                if (action.type == RouterActionType::POLE_ON ||
                    action.type == RouterActionType::POLE_OFF) {
                    scope = CommandScope::INDIVIDUAL;
                    PoleRecord rec;
                    if (!poleRegistry_.findCopy(action.targetPoleId, rec)) {
                        singleRejectReason = "Pole not found in registry.";
                    } else if (!PoleRegistry::isOperationalForRelay(rec, &singleRejectReason)) {
                        ++skippedUnconfirmedCount;
                    } else {
                        targets.push_back({rec.poleId, rec.name});
                    }
                } else if (action.type == RouterActionType::BRANCH_ON ||
                           action.type == RouterActionType::BRANCH_OFF) {
                    scope = CommandScope::BRANCH;
                    const auto descendants = poleRegistry_.snapshotDescendantsOf(action.targetPoleId, true);
                    for (const auto& d : descendants) {
                        if (PoleRegistry::isOperationalForRelay(d)) {
                            targets.push_back({d.poleId, d.name});
                        } else {
                            ++skippedUnconfirmedCount;
                        }
                    }
                } else {
                    scope = CommandScope::ALL;
                    const auto active = poleRegistry_.snapshotByState(PoleRegState::ACTIVE);
                    for (const auto& a : active) {
                        if (PoleRegistry::isOperationalForRelay(a)) {
                            targets.push_back({a.poleId, a.name});
                        } else {
                            ++skippedUnconfirmedCount;
                        }
                    }
                }

                if (targets.empty()) {
                    if (!singleRejectReason.empty()) {
                        telegramService_.sendActionNotice(
                            action.chatId,
                            std::string("Command rejected: ") + singleRejectReason,
                            false);
                    } else if (skippedUnconfirmedCount > 0) {
                        telegramService_.sendActionNotice(
                            action.chatId,
                            "Command rejected: active Pole(s) are still awaiting destination ROUTE_ASSIGN_ACK.",
                            false);
                    } else {
                        telegramService_.sendActionNotice(
                            action.chatId,
                            "Command Failed: No eligible Active targets.",
                            false);
                    }
                    break;
                }

                EnqueueBatchResult batchRes;
                if (gatewayMesh_.enqueueRelayCommands(targets, act, scope, batchRes, err)) {
                    for (const auto& t : targets) {
                        Serial.printf("[GatewayCmdQueue] Queued %s command for pole=%s (name=\"%s\", scope=%u)\n",
                                      act ? "ON" : "OFF",
                                      mesh::formatNodeId(t.poleId).c_str(),
                                      t.name.c_str(),
                                      static_cast<unsigned>(scope));
                    }
                    if (batchRes.queuedCount == 0 || batchRes.rejectedQueueFullCount > 0 || skippedUnconfirmedCount > 0) {
                        char msg[256];
                        snprintf(msg, sizeof(msg),
                                 "Command partial/queue notice (%s): queued=%u queue_full_dropped=%u skipped_unconfirmed=%u",
                                 act ? "ON" : "OFF",
                                 static_cast<unsigned>(batchRes.queuedCount),
                                 static_cast<unsigned>(batchRes.rejectedQueueFullCount),
                                 static_cast<unsigned>(skippedUnconfirmedCount));
                        telegramService_.sendActionNotice(action.chatId, msg, false);
                    }
                } else {
                    telegramService_.sendActionNotice(action.chatId,
                                                      std::string("Command Failed: ") + err,
                                                      true);
                }
                break;
            }

            case RouterActionType::SET_POLE_SCHEDULE:
            case RouterActionType::ENABLE_POLE_SCHEDULE:
            case RouterActionType::DISABLE_POLE_SCHEDULE: {
                PoleRecord rec;
                if (!poleRegistry_.findCopy(action.targetPoleId, rec)) {
                    telegramService_.sendActionNotice(action.chatId, "Pole not found.", true);
                    break;
                }
                PoleSchedule sched = (action.type == RouterActionType::SET_POLE_SCHEDULE)
                    ? action.schedule
                    : rec.schedule;
                if (action.type == RouterActionType::ENABLE_POLE_SCHEDULE) sched.enabled = true;
                if (action.type == RouterActionType::DISABLE_POLE_SCHEDULE) sched.enabled = false;

                if (gatewayMesh_.sendScheduleToPole(action.targetPoleId, sched, err)) {
                    telegramService_.sendActionNotice(
                        action.chatId,
                        "Encrypted schedule dispatched to " + rec.name + ". Awaiting destination ACK...",
                        false);
                } else {
                    telegramService_.sendActionNotice(action.chatId,
                                                      std::string("Schedule notice: ") + err,
                                                      true);
                }
                break;
            }

            case RouterActionType::START_POLE_OTA_ONE: {
                PoleRecord rec;
                std::vector<PoleRecord> list;
                if (poleRegistry_.findCopy(action.targetPoleId, rec) &&
                    rec.state == PoleRegState::ACTIVE) {
                    list.push_back(rec);
                }
                if (gatewayMesh_.startPoleOtaCampaign(list, err)) {
                    telegramService_.sendActionNotice(
                        action.chatId,
                        "Individual Pole OTA started for " + rec.name +
                        " (" + std::string(rec.parentId == mesh::kGatewayNodeId ? "Direct" : "Indirect") +
                        "). Actual installation result will be reported after verification.",
                        false);
                } else {
                    telegramService_.sendActionNotice(action.chatId,
                                                      std::string("Pole OTA Failed: ") + err,
                                                      true);
                }
                break;
            }

            case RouterActionType::START_POLE_OTA_ALL: {
                const auto active = poleRegistry_.snapshotByState(PoleRegState::ACTIVE);
                if (gatewayMesh_.startPoleOtaCampaign(active, err)) {
                    telegramService_.sendActionNotice(
                        action.chatId,
                        "All Registered Poles OTA started across " +
                        std::to_string(active.size()) +
                        " Active Pole(s). Check OTA Status for per-Pole results.",
                        false);
                } else {
                    telegramService_.sendActionNotice(action.chatId,
                                                      std::string("All Pole OTA Failed: ") + err,
                                                      true);
                }
                break;
            }

            case RouterActionType::NONE:
            default:
                break;
        }
    }
}

void GatewayApp::loop() {
    struct LoopRunCtx {
        GatewayApp* app;
        uint32_t    startUs;
    } loopCtx{this, micros()};

    GatewayLoopHooks hooks;
    hooks.ctx = &loopCtx;
    hooks.pollSerial = [](void* ctx) {
        static_cast<LoopRunCtx*>(ctx)->app->configStore_.pollSerialProvisioning();
    };
    hooks.evaluateBootValidation = [](void* ctx) {
        static_cast<LoopRunCtx*>(ctx)->app->evaluateGatewayBootValidation();
    };
    hooks.onBootHalted = [](ota::OtaBootState st, const std::string& reason, void* ctx) {
        auto* self = static_cast<LoopRunCtx*>(ctx)->app;
        self->normalLoopActive_ = false;
        self->gatewayMesh_.noteBootValidationHalted();
        if (!self->bootFailureLogged_ &&
            (st == ota::OtaBootState::ROLLBACK_FAILED ||
             st == ota::OtaBootState::LOCAL_HEALTH_FAILED ||
             st == ota::OtaBootState::ROLLBACK_REQUESTED)) {
            self->bootFailureLogged_ = true;
            Serial.printf("[GatewayOTA] Boot halted in %s: %s (Serial diagnostics/provisioning remain active)\n",
                          ota::OtaBootValidator::stateToString(st),
                          reason.c_str());
        }
        delay(20);
    };
    hooks.runNormalServices = [](void* ctx) {
        auto* c = static_cast<LoopRunCtx*>(ctx);
        c->app->runNormalLoopServices(c->startUs);
    };

    (void)executeGatewayLoopIteration(otaManager_.bootValidator(), hooks);
}

void GatewayApp::runNormalLoopServices(uint32_t startUs) {
    normalLoopActive_ = true;
    const uint32_t retryNowMs = millis();
    if (!loraRadio_.isReady() && loraRadio_.status() == LoraInitStatus::RADIO_INIT_FAILED) {
        if (lastLoraRetryMs_ == 0 || (retryNowMs - lastLoraRetryMs_ >= 5000UL)) {
            lastLoraRetryMs_ = retryNowMs;
            Serial.println("[LoRa] Retrying Gateway SX1278 initialization...");
            if (loraRadio_.begin()) {
                gatewayMesh_.syncSecurityKeyNow();
            }
        }
    }
    wifiManager_.poll();
    processPendingTelegramActions();
    gatewayMesh_.poll();

    const uint32_t elapsedUs = micros() - startUs;
    if (elapsedUs > maxLoopDurationUs_) {
        maxLoopDurationUs_ = elapsedUs;
    }

    const uint32_t nowMs = millis();
    if (nowMs - lastHeartbeatMs_ >= config::kStatusHeartbeatLogMs) {
        lastHeartbeatMs_ = nowMs;
        const auto snap = wifiManager_.getSnapshot();
        const char* loraStateStr = loraRadio_.isReady()
            ? "READY"
            : (loraRadio_.status() == LoraInitStatus::PIN_CONFLICT ? "PIN_CONFLICT" : "INIT_FAILED");
        Serial.printf("[Health] session=%s rst=%s wifi=%s tg_verified=%s lora=%s sec_ready=%s beacon_tx=%lu beacon_fail=%lu disc_rx=%lu disc_fail=%lu "
                      "new_pending=%lu reg_persist_fail=%lu tg_notice_ok=%lu tg_notice_fail=%lu "
                      "cmd_tx=%lu cmd_retry=%lu ack_rx=%lu ack_auth_fail=%lu ack_unmatched=%lu cmd_timeout=%lu "
                      "ra_tx=%lu ra_ack=%lu ra_to=%lu ra_mis=%lu ra_sup=%lu tg_q=%lu/%lu/%lu tg_upd_delay=%lu ms "
                      "mesh_rx=%lu mesh_tx=%lu max_core1_loop=%lu us tg_poll=%lu ms heap=%lu\n",
                      gatewayMesh_.bootSessionIdStr(),
                      resetReasonToString(gatewayMesh_.bootSession().resetReason),
                      snap.connected ? "UP" : "DOWN",
                      telegramService_.isApiVerified() ? "YES" : "NO",
                      loraStateStr,
                      gatewayMesh_.isSecurityReady() ? "YES" : "NO",
                      static_cast<unsigned long>(gatewayMesh_.beaconTxCount()),
                      static_cast<unsigned long>(gatewayMesh_.beaconTxFailCount()),
                      static_cast<unsigned long>(gatewayMesh_.discoveryRxCount()),
                      static_cast<unsigned long>(gatewayMesh_.discoveryDecodeFailCount()),
                      static_cast<unsigned long>(gatewayMesh_.registryNewPendingCount()),
                      static_cast<unsigned long>(poleRegistry_.persistFailureCount()),
                      static_cast<unsigned long>(gatewayMesh_.noticeQueueOkCount()),
                      static_cast<unsigned long>(gatewayMesh_.noticeQueueFailCount()),
                      static_cast<unsigned long>(gatewayMesh_.relayCmdTxCount()),
                      static_cast<unsigned long>(gatewayMesh_.relayCmdRetryCount()),
                      static_cast<unsigned long>(gatewayMesh_.ackRxCount()),
                      static_cast<unsigned long>(gatewayMesh_.ackAuthFailCount()),
                      static_cast<unsigned long>(gatewayMesh_.unmatchedAckCount()),
                      static_cast<unsigned long>(gatewayMesh_.commandTimeoutCount()),
                      static_cast<unsigned long>(gatewayMesh_.routeAssignSentCount()),
                      static_cast<unsigned long>(gatewayMesh_.routeAssignAckRxCount()),
                      static_cast<unsigned long>(gatewayMesh_.routeAssignTimeoutCount()),
                      static_cast<unsigned long>(gatewayMesh_.routeAssignAckMismatchCount()),
                      static_cast<unsigned long>(gatewayMesh_.routeAssignDuplicateSuppressedCount()),
                      static_cast<unsigned long>(telegramService_.tgPriority1QueueDepth()),
                      static_cast<unsigned long>(telegramService_.tgPriority2QueueDepth()),
                      static_cast<unsigned long>(telegramService_.tgPriority3QueueDepth()),
                      static_cast<unsigned long>(telegramService_.lastGetUpdatesDelayMs()),
                      static_cast<unsigned long>(gatewayMesh_.rxPacketCount()),
                      static_cast<unsigned long>(gatewayMesh_.txPacketCount()),
                      static_cast<unsigned long>(maxLoopDurationUs_),
                      static_cast<unsigned long>(telegramService_.lastPollDurationMs()),
                      static_cast<unsigned long>(ESP.getFreeHeap()));
        maxLoopDurationUs_ = 0;
    }
}

} // namespace mscb
