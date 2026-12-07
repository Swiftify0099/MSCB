#include "gateway_app.h"

#include <Arduino.h>
#include "app_config.h"

namespace mscb {

GatewayApp::GatewayApp()
    : wifiManager_(configStore_),
      otaManager_(configStore_),
      gatewayMesh_(loraRadio_, poleRegistry_, configStore_, otaManager_),
      telegramService_(configStore_, wifiManager_, loraRadio_, poleRegistry_, gatewayMesh_, otaManager_) {}

void GatewayApp::begin() {
    Serial.begin(115200);
    delay(200);

    Serial.println("====================================================");
    Serial.printf("MSCB Smart Street Light Gateway (%s)\n", MSCB_FW_VERSION);
    Serial.println("Target: ESP32-S3-WROOM + LoRa RA-02 433 MHz");
    Serial.println("====================================================");

    configStore_.setNonceStore(&gwNonceStore_);
    gatewayMesh_.setNonceStore(&gwNonceStore_);

    configStoreOk_ = configStore_.begin();
    poleRegistryOk_ = poleRegistry_.begin();
    otaManager_.begin();
    loraRadio_.begin();
    gatewayMesh_.begin();
    configStore_.setShowConfigDiagCallback(
        [](void* ctx) {
            auto* self = static_cast<GatewayApp*>(ctx);
            const auto& cfg = self->configStore_.get();
            const auto nonceSt = self->gatewayMesh_.securityNonceStatus();
            const bool nonceReady = (nonceSt == security::NonceManagerStatus::READY);
            Serial.printf(
                "[GatewayMeshDiag] %s KEY_FINGERPRINT=%s %s NONCE_FAILURE_REASON=%s "
                "sec_ready=%s lora_ready=%s lora=\"%s\" cmd_tx=%lu cmd_retry=%lu cmd_timeout=%lu "
                "ack_rx=%lu ack_auth_fail=%lu ack_unmatched=%lu\n",
                cfg.hasMeshKey() ? "KEY_PRESENT" : "KEY_MISSING",
                self->gatewayMesh_.keyFingerprint().c_str(),
                nonceReady ? "NONCE_MANAGER_READY" : "NONCE_MANAGER_FAILED",
                nonceReady ? "NONE" : security::NonceManager::statusToString(nonceSt),
                self->gatewayMesh_.isSecurityReady() ? "YES" : "NO",
                self->loraRadio_.isReady() ? "YES" : "NO",
                self->loraRadio_.statusSummary().c_str(),
                static_cast<unsigned long>(self->gatewayMesh_.relayCmdTxCount()),
                static_cast<unsigned long>(self->gatewayMesh_.relayCmdRetryCount()),
                static_cast<unsigned long>(self->gatewayMesh_.commandTimeoutCount()),
                static_cast<unsigned long>(self->gatewayMesh_.ackRxCount()),
                static_cast<unsigned long>(self->gatewayMesh_.ackAuthFailCount()),
                static_cast<unsigned long>(self->gatewayMesh_.unmatchedAckCount()));
            const auto latestPerPole = self->gatewayMesh_.snapshotLatestCommandsPerPole();
            for (const auto& cmd : latestPerPole) {
                Serial.printf("[GatewayCmd] pole=%s cmd=#%lu seq=%lu status=%s attempts=%u/%u\n",
                              mscb::mesh::formatNodeId(cmd.targetPoleId).c_str(),
                              static_cast<unsigned long>(cmd.commandId),
                              static_cast<unsigned long>(cmd.seq),
                              CommandManager::statusToString(cmd.status),
                              static_cast<unsigned>(cmd.attemptCount),
                              static_cast<unsigned>(cmd.maxAttempts));
            }
        },
        this);
    wifiManager_.begin();
    telegramServiceOk_ = telegramService_.begin();

    const auto bootState = otaManager_.beginBootValidation(millis());
    Serial.printf("[GatewayOTA] Initial BootState=%s (%s)\n",
                  ota::OtaBootValidator::stateToString(bootState),
                  ota::OtaBootValidator::imageStateToString(otaManager_.bootValidator().initialImageState()));
    evaluateGatewayBootValidation();

    const bool localHwHealthy = configStoreOk_ && poleRegistryOk_ && loraRadio_.isReady() &&
                                gatewayMesh_.isOperational() && telegramServiceOk_;
    Serial.printf("[Gateway] Local Hardware Health=%s (lora=%s, registry=%s, config=%s, tg_service=%s)\n",
                  localHwHealthy ? "HEALTHY" : "DEGRADED/BLOCKED",
                  loraRadio_.statusSummary().c_str(),
                  poleRegistryOk_ ? "OK" : "FAIL",
                  configStoreOk_ ? "OK" : "FAIL",
                  telegramServiceOk_ ? "OK" : "FAIL");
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
                    const bool pushed = gatewayMesh_.sendRouteAssign(action.targetPoleId);
                    telegramService_.sendActionNotice(
                        action.chatId,
                        "Pole '" + std::string(action.poleName) + "' (" +
                        mesh::formatNodeId(action.targetPoleId) + ") is now ACTIVE." +
                        (pushed ? " Route assignment sent via LoRa." : " (Saved; LoRa offline/conflict)."),
                        true);
                } else {
                    telegramService_.sendActionNotice(action.chatId,
                                                      std::string("Registration failed: ") + err,
                                                      true);
                }
                break;

            case RouterActionType::DELETE_POLE:
                if (poleRegistry_.deletePole(action.targetPoleId, epoch, err)) {
                    gatewayMesh_.sendRouteAssign(action.targetPoleId);
                    telegramService_.sendActionNotice(
                        action.chatId,
                        "Pole " + mesh::formatNodeId(action.targetPoleId) +
                        " deleted from Active Directory. Re-detection will NOT auto-activate it.",
                        true);
                } else {
                    telegramService_.sendActionNotice(action.chatId,
                                                      std::string("Delete failed: ") + err,
                                                      true);
                }
                break;

            case RouterActionType::RESTORE_POLE:
                if (poleRegistry_.restoreDeletedPole(action.targetPoleId, epoch, err)) {
                    const bool pushed = gatewayMesh_.sendRouteAssign(action.targetPoleId);
                    telegramService_.sendActionNotice(
                        action.chatId,
                        "Pole " + mesh::formatNodeId(action.targetPoleId) + " restored to ACTIVE." +
                        (pushed ? " Route assignment sent." : ""),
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
                    const bool pushed = gatewayMesh_.sendRouteAssign(action.targetPoleId);
                    telegramService_.sendActionNotice(
                        action.chatId,
                        "Deleted Pole '" + std::string(action.poleName) + "' (" +
                        mesh::formatNodeId(action.targetPoleId) + ") re-registered as ACTIVE." +
                        (pushed ? " Route assignment sent." : ""),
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

                if (action.type == RouterActionType::POLE_ON ||
                    action.type == RouterActionType::POLE_OFF) {
                    scope = CommandScope::INDIVIDUAL;
                    PoleRecord rec;
                    if (poleRegistry_.findCopy(action.targetPoleId, rec) &&
                        rec.state == PoleRegState::ACTIVE) {
                        targets.push_back({rec.poleId, rec.name});
                    }
                } else if (action.type == RouterActionType::BRANCH_ON ||
                           action.type == RouterActionType::BRANCH_OFF) {
                    scope = CommandScope::BRANCH;
                    const auto descendants = poleRegistry_.snapshotDescendantsOf(action.targetPoleId, true);
                    for (const auto& d : descendants) {
                        targets.push_back({d.poleId, d.name});
                    }
                } else {
                    scope = CommandScope::ALL;
                    const auto active = poleRegistry_.snapshotByState(PoleRegState::ACTIVE);
                    for (const auto& a : active) {
                        targets.push_back({a.poleId, a.name});
                    }
                }

                EnqueueBatchResult batchRes;
                if (gatewayMesh_.enqueueRelayCommands(targets, act, scope, batchRes, err)) {
                    char msg[224];
                    snprintf(msg, sizeof(msg),
                             "Command Queued (%s)\nTargets queued: %u (Superseded older pending: %u)\n"
                             "Awaiting destination Pole ACK (physical relay unconfirmed until authenticated ACK arrives)...",
                             act ? "ON" : "OFF",
                             static_cast<unsigned>(batchRes.queuedCount),
                             static_cast<unsigned>(batchRes.supersededCount));
                    telegramService_.sendActionNotice(action.chatId, msg, false);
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
    const uint32_t startUs = micros();

    evaluateGatewayBootValidation();
    const auto& bv = otaManager_.bootValidator();
    if (!bv.isLocalValidationComplete() &&
        (bv.state() == ota::OtaBootState::ROLLBACK_FAILED ||
         bv.state() == ota::OtaBootState::LOCAL_HEALTH_FAILED)) {
        if (!bootFailureLogged_) {
            bootFailureLogged_ = true;
            Serial.printf("[GatewayOTA] Boot halted in %s: %s\n",
                          ota::OtaBootValidator::stateToString(bv.state()),
                          bv.failureReason().c_str());
        }
        delay(50);
        return;
    }

    configStore_.pollSerialProvisioning();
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
        Serial.printf("[Health] wifi=%s tg_verified=%s lora=%s sec_ready=%s beacon_tx=%lu disc_rx=%lu disc_fail=%lu "
                      "new_pending=%lu reg_persist_fail=%lu tg_notice_ok=%lu tg_notice_fail=%lu "
                      "cmd_tx=%lu cmd_retry=%lu ack_rx=%lu ack_auth_fail=%lu ack_unmatched=%lu cmd_timeout=%lu "
                      "mesh_rx=%lu mesh_tx=%lu max_core1_loop=%lu us tg_poll=%lu ms heap=%lu\n",
                      snap.connected ? "UP" : "DOWN",
                      telegramService_.isApiVerified() ? "YES" : "NO",
                      loraStateStr,
                      gatewayMesh_.isSecurityReady() ? "YES" : "NO",
                      static_cast<unsigned long>(gatewayMesh_.beaconTxCount()),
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
                      static_cast<unsigned long>(gatewayMesh_.rxPacketCount()),
                      static_cast<unsigned long>(gatewayMesh_.txPacketCount()),
                      static_cast<unsigned long>(maxLoopDurationUs_),
                      static_cast<unsigned long>(telegramService_.lastPollDurationMs()),
                      static_cast<unsigned long>(ESP.getFreeHeap()));
        maxLoopDurationUs_ = 0;
    }
}

} // namespace mscb
