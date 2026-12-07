#include "telegram_service.h"

#include "app_config.h"
#include "telegram_paginator.h"

namespace mscb {

namespace {
struct OutboundNotice {
    char chatId[32];
    char text[768];
    bool withMainMenu;
};
} // namespace

TelegramService::TelegramService(ConfigStore& configStore,
                                 WifiManager& wifiManager,
                                 LoraRadio& loraRadio,
                                 PoleRegistryStore& poleRegistry,
                                 GatewayMesh& gatewayMesh,
                                 GatewayOtaManager& otaMgr)
    : configStore_(configStore),
      wifiManager_(wifiManager),
      loraRadio_(loraRadio),
      poleRegistry_(poleRegistry),
      gatewayMesh_(gatewayMesh),
      otaMgr_(otaMgr) {}

bool TelegramService::begin() {
    actionQueue_ = xQueueCreate(24, sizeof(PendingGatewayAction));
    outboundNoticeQueue_ = xQueueCreate(24, sizeof(OutboundNotice));
    if (!actionQueue_ || !outboundNoticeQueue_) {
        Serial.println("[Telegram] ERROR: Failed to create FreeRTOS queues.");
        return false;
    }

    securedClient_.setCACert(TELEGRAM_CERTIFICATE_ROOT);
    securedClient_.setTimeout(config::kTelegramSocketTimeoutSec);

    activeToken_ = configStore_.get().telegramBotToken;
    bot_ = new UniversalTelegramBot(String(activeToken_.c_str()), securedClient_);
    bot_->longPoll = 0;
    bot_->waitForResponse = 1500;
    bot_->maxMessageLength = 4096;

    const BaseType_t created = xTaskCreatePinnedToCore(
        taskTrampoline,
        "mscb_tg_task",
        config::kTelegramTaskStackBytes,
        this,
        config::kTelegramTaskPriority,
        &taskHandle_,
        config::kTelegramTaskCore);

    if (created != pdPASS) {
        Serial.println("[Telegram] ERROR: Failed to launch Telegram FreeRTOS task.");
        return false;
    }

    Serial.printf("[Telegram] Service started on Core %d (poll interval ~%lu ms, non-blocking).\n",
                  config::kTelegramTaskCore,
                  static_cast<unsigned long>(config::kTelegramPollIntervalMs));
    return true;
}

void TelegramService::taskTrampoline(void* arg) {
    auto* self = static_cast<TelegramService*>(arg);
    self->runTaskLoop();
}

void TelegramService::runTaskLoop() {
    for (;;) {
        step();
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

bool TelegramService::dequeueAction(PendingGatewayAction& outAction) {
    if (!actionQueue_) {
        return false;
    }
    return xQueueReceive(actionQueue_, &outAction, 0) == pdTRUE;
}

void TelegramService::sendActionNotice(const char* chatId, const std::string& text, bool withMainMenu) {
    if (!outboundNoticeQueue_ || !chatId) {
        return;
    }
    OutboundNotice notice{};
    snprintf(notice.chatId, sizeof(notice.chatId), "%s", chatId);
    const std::string truncatedText =
        telegram::TelegramPaginator::truncateUtf8Bytes(text, sizeof(notice.text) - 1);
    snprintf(notice.text, sizeof(notice.text), "%s", truncatedText.c_str());
    notice.withMainMenu = withMainMenu;
    if (xQueueSend(outboundNoticeQueue_, &notice, pdMS_TO_TICKS(50)) != pdTRUE) {
        ++outboundNoticeDropCount_;
        Serial.printf("[Telegram] ERROR: outboundNoticeQueue full; dropped notice (drops=%lu): %s\n",
                      static_cast<unsigned long>(outboundNoticeDropCount_),
                      notice.text);
    }
}

RouterInputContext TelegramService::buildContext(const WifiSnapshot& wifiSnap) const {
    const auto& cfg = configStore_.get();
    RouterInputContext ctx;
    ctx.gatewayId = cfg.gatewayId;
    ctx.firmwareVersion = MSCB_FW_VERSION;
    ctx.authorizedAdminChatId = cfg.telegramAdminChatId;
    ctx.wifiConnected = wifiSnap.connected;
    ctx.currentSsid = wifiSnap.ssid;
    ctx.currentIp = wifiSnap.ip;
    ctx.currentRssi = wifiSnap.rssi;
    ctx.wifiUptimeSec = wifiSnap.uptimeSec;
    ctx.wifiDisconnectCount = wifiSnap.disconnectCount;
    ctx.hasStoredPassword = !cfg.wifiPassword.empty();
    ctx.loraSummary = loraRadio_.statusSummary().c_str();
    ctx.meshSecurityReady = gatewayMesh_.isSecurityReady();
    ctx.freeHeapBytes = ESP.getFreeHeap();
    uint32_t gwEpoch = 0;
    ctx.gatewayTimeValid = GatewayMesh::isGatewayTimeValid(gwEpoch);
    ctx.gatewayUnixEpochSec = gwEpoch;
    ctx.tzOffsetSec = cfg.tzOffsetSec;
    ctx.currentMillis = millis();
    const auto staged = otaMgr_.stagedPoleInfo();
    ctx.stagedPoleOtaReady = staged.ready;
    ctx.stagedPoleOtaBytes = staged.totalBytes;
    ctx.stagedPoleOtaChunks = staged.totalChunks;
    ctx.stagedPoleOtaShaPrefix = staged.sha256Hex.size() >= 12 ? staged.sha256Hex.substr(0, 12) : staged.sha256Hex;
    ctx.configuredGwOtaUrl = cfg.gwOtaUrl;
    ctx.configuredPoleOtaUrl = cfg.poleOtaUrl;
    ctx.poleOtaRunning = gatewayMesh_.isPoleOtaRunning();
    ctx.poles = poleRegistry_.snapshotAll();
    ctx.recentCommands = gatewayMesh_.snapshotRecentCommands(32);
    ctx.otaJobs = gatewayMesh_.snapshotOtaJobs();
    return ctx;
}

bool TelegramService::sendChunkedMessage(const std::string& chatId,
                                         const std::string& text,
                                         const std::string& inlineKeyboardJson) {
    const auto chunks = telegram::TelegramPaginator::splitMessageText(text);
    if (chunks.empty()) {
        return false;
    }

    bool allOk = true;
    for (size_t i = 0; i < chunks.size(); ++i) {
        const bool isLast = (i + 1 == chunks.size());
        bool sent = false;
        if (isLast && !inlineKeyboardJson.empty()) {
            sent = bot_->sendMessageWithInlineKeyboard(
                String(chatId.c_str()),
                String(chunks[i].c_str()),
                "",
                String(inlineKeyboardJson.c_str()));
        } else {
            sent = bot_->sendMessage(
                String(chatId.c_str()),
                String(chunks[i].c_str()),
                "");
        }
        if (!sent) {
            allOk = false;
        }
    }
    return allOk;
}

bool TelegramService::deliverMeshNotice(const std::string& adminChatId,
                                        const RouterInputContext& ctx,
                                        const MeshAdminNotice& notice) {
    char buf[384];
    if (notice.type == MeshNoticeType::NEW_PENDING_POLE) {
        snprintf(buf, sizeof(buf),
                 "New Pole Detected (Pending Registration)\n"
                 "Hardware ID: %s\n"
                 "Reachability: %s (%u hop%s)\n"
                 "Recommended Parent: %s\n"
                 "Link Score: %u/100 (RSSI %d dBm, SNR %.2f dB)",
                 mesh::formatNodeId(notice.poleId).c_str(),
                 notice.hopCount <= 1 ? "Direct" : "Indirect",
                 static_cast<unsigned>(notice.hopCount),
                 notice.hopCount == 1 ? "" : "s",
                 mesh::formatNodeId(notice.parentId).c_str(),
                 static_cast<unsigned>(notice.linkScore),
                 static_cast<int>(notice.rssi),
                 static_cast<double>(notice.snrX4) / 4.0);
        const std::string kb = "[{\"text\":\"Review & Register\",\"callback_data\":\"pv:" +
                               mesh::formatNodeId(notice.poleId) + "\"}]";
        const bool sentOk = sendChunkedMessage(adminChatId, buf, "[" + kb + "]");
        poleRegistry_.recordPendingNoticeResult(
            notice.poleId, sentOk, sentOk ? "" : "TELEGRAM_SEND_FAILED");
        Serial.printf("[Telegram] New Pending Pole notice for %s -> %s\n",
                      mesh::formatNodeId(notice.poleId).c_str(),
                      sentOk ? "SENT" : "SEND_FAILED");
        return sentOk;
    } else if (notice.type == MeshNoticeType::REDETECTED_DELETED_POLE) {
        snprintf(buf, sizeof(buf),
                 "Deleted Pole Re-detected\n"
                 "Hardware ID: %s\n"
                 "Status remains DELETED (auto-activation blocked).\n"
                 "Use Deleted Poles menu to Restore or Re-register.",
                 mesh::formatNodeId(notice.poleId).c_str());
        const std::string kb = "[{\"text\":\"View Deleted Pole\",\"callback_data\":\"dv:" +
                               mesh::formatNodeId(notice.poleId) + "\"}]";
        const bool sentOk = sendChunkedMessage(adminChatId, buf, "[" + kb + "]");
        poleRegistry_.recordRedetectNoticeResult(
            notice.poleId, sentOk, sentOk ? "" : "TELEGRAM_SEND_FAILED");
        return sentOk;
    } else if (notice.type == MeshNoticeType::MESH_PING_REPLY) {
        snprintf(buf, sizeof(buf),
                 "Mesh Ping Reply (Confirmed Destination)\n"
                 "Pole ID: %s\n"
                 "Round-Trip: %lu ms | Hops: %u\n"
                 "Parent: %s | Link Score: %u/100 (RSSI %d dBm)",
                 mesh::formatNodeId(notice.poleId).c_str(),
                 static_cast<unsigned long>(notice.rttMs),
                 static_cast<unsigned>(notice.hopCount),
                 mesh::formatNodeId(notice.parentId).c_str(),
                 static_cast<unsigned>(notice.linkScore),
                 static_cast<int>(notice.rssi));
        return sendChunkedMessage(adminChatId, buf, router_.buildMainMenuKeyboardJson(ctx));
    } else if (notice.type == MeshNoticeType::CMD_ACK_RESULT ||
               notice.type == MeshNoticeType::CMD_TIMEOUT_RESULT) {
        PoleRecord rec;
        const std::string label = poleRegistry_.findCopy(notice.poleId, rec) && !rec.name.empty()
            ? (rec.name + " [" + mesh::formatNodeId(notice.poleId) + "]")
            : mesh::formatNodeId(notice.poleId);
        const char* relayStr = (notice.actualRelayState == 1) ? "ON"
            : ((notice.actualRelayState == 0) ? "OFF" : "Unconfirmed");
        snprintf(buf, sizeof(buf),
                 "Pole Command Result\n"
                 "Pole: %s\n"
                 "Command ID: #%lu | SEQ: %lu\n"
                 "Status: %s\n"
                 "Actual Relay: %s (GPIO readback: %s)\n"
                 "Detail: %s",
                 label.c_str(),
                 static_cast<unsigned long>(notice.commandId),
                 static_cast<unsigned long>(notice.seq),
                 CommandManager::statusToString(notice.cmdStatus),
                 relayStr,
                 notice.gpioReadback == 0xFF ? "N/A" : (notice.gpioReadback ? "HIGH" : "LOW"),
                 notice.detail);
        return sendChunkedMessage(adminChatId, buf, "");
    } else if (notice.type == MeshNoticeType::POLE_OFFLINE_ALERT) {
        PoleRecord rec;
        const std::string pName = (poleRegistry_.findCopy(notice.poleId, rec) && !rec.name.empty())
            ? rec.name : "<unnamed>";
        char lkvBuf[48];
        if (notice.hasLastKnownVoltage) {
            snprintf(lkvBuf, sizeof(lkvBuf), "%.1f V (Last Known)",
                     static_cast<double>(notice.lastKnownVoltageDeciV) / 10.0);
        } else {
            snprintf(lkvBuf, sizeof(lkvBuf), "None recorded");
        }
        snprintf(buf, sizeof(buf),
                 "ALERT: Pole Confirmed OFFLINE\n"
                 "Pole Name: %s\n"
                 "Pole ID: %s\n"
                 "Last Known Parent: %s\n"
                 "Last Comm Epoch: %lu\n"
                 "Offline Duration: %lu s\n"
                 "Last Known Voltage: %s",
                 pName.c_str(),
                 mesh::formatNodeId(notice.poleId).c_str(),
                 mesh::formatNodeId(notice.parentId).c_str(),
                 static_cast<unsigned long>(notice.lastCommEpochSec),
                 static_cast<unsigned long>(notice.offlineDurationSec),
                 lkvBuf);
        return sendChunkedMessage(adminChatId, buf, "");
    } else if (notice.type == MeshNoticeType::POLE_RECOVERY_ALERT) {
        PoleRecord rec;
        const std::string pName = (poleRegistry_.findCopy(notice.poleId, rec) && !rec.name.empty())
            ? rec.name : "<unnamed>";
        snprintf(buf, sizeof(buf),
                 "Pole RECOVERED Online\n"
                 "Pole Name: %s\n"
                 "Pole ID: %s\n"
                 "Current Parent: %s (%s)\n"
                 "Link Quality: %u/100\n"
                 "Outage Duration: %lu s",
                 pName.c_str(),
                 mesh::formatNodeId(notice.poleId).c_str(),
                 mesh::formatNodeId(notice.parentId).c_str(),
                 notice.hopCount <= 1 ? "Direct" : "Indirect",
                 static_cast<unsigned>(notice.linkScore),
                 static_cast<unsigned long>(notice.offlineDurationSec));
        return sendChunkedMessage(adminChatId, buf, "");
    } else if (notice.type == MeshNoticeType::SCHEDULE_ACK_RESULT) {
        PoleRecord rec;
        const std::string pName = (poleRegistry_.findCopy(notice.poleId, rec) && !rec.name.empty())
            ? rec.name : mesh::formatNodeId(notice.poleId);
        snprintf(buf, sizeof(buf),
                 "Schedule Update %s\n"
                 "Pole: %s (SEQ %lu)\n"
                 "Schedule: %s (%02u:%02u ON -> %02u:%02u OFF)",
                 notice.schedAckStatus == 0 ? "CONFIRMED" : "REJECTED",
                 pName.c_str(),
                 static_cast<unsigned long>(notice.seq),
                 notice.schedEnabled ? "Enabled" : "Disabled",
                 static_cast<unsigned>(notice.schedOnHour),
                 static_cast<unsigned>(notice.schedOnMinute),
                 static_cast<unsigned>(notice.schedOffHour),
                 static_cast<unsigned>(notice.schedOffMinute));
        return sendChunkedMessage(adminChatId, buf, "");
    } else if (notice.type == MeshNoticeType::POLE_OTA_EVENT) {
        snprintf(buf, sizeof(buf), "Pole OTA Status\n%s", notice.detail);
        return sendChunkedMessage(adminChatId, buf, "");
    } else if (notice.type == MeshNoticeType::ROUTE_ASSIGN_RESULT) {
        PoleRecord rec;
        const std::string pName = (poleRegistry_.findCopy(notice.poleId, rec) && !rec.name.empty())
            ? rec.name : "<unnamed>";
        const char* stateStr = (notice.appliedRegState == static_cast<uint8_t>(mesh::RegStateWire::ACTIVE))
            ? "ACTIVE"
            : ((notice.appliedRegState == static_cast<uint8_t>(mesh::RegStateWire::DELETED))
                   ? "DELETED"
                   : "PENDING");
        snprintf(buf, sizeof(buf),
                 "Route Assignment %s\n"
                 "Pole: %s [%s]\n"
                 "State: %s | Parent: %s (Hops: %u)\n"
                 "Epoch: %lu | Detail: %s",
                 PoleRegistry::routeAssignStatusToString(notice.routeAssignStatus),
                 pName.c_str(),
                 mesh::formatNodeId(notice.poleId).c_str(),
                 stateStr,
                 mesh::formatNodeId(notice.parentId).c_str(),
                 static_cast<unsigned>(notice.hopCount),
                 static_cast<unsigned long>(notice.seq),
                 notice.detail);
        return sendChunkedMessage(adminChatId, buf, "");
    }
    return true;
}

void TelegramService::upsertRetryNotice(const MeshAdminNotice& notice,
                                        uint32_t nextAttemptMs,
                                        uint8_t attempts) {
    for (auto& existing : noticeRetries_) {
        if (existing.notice.type == notice.type && existing.notice.poleId == notice.poleId) {
            existing.notice        = notice;
            existing.nextAttemptMs = nextAttemptMs;
            return;
        }
    }
    if (noticeRetries_.size() >= 24) {
        // Never evict an undelivered NEW_PENDING_POLE or REDETECTED_DELETED_POLE when capping queue
        for (size_t i = 0; i < noticeRetries_.size(); ++i) {
            if (noticeRetries_[i].notice.type != MeshNoticeType::NEW_PENDING_POLE &&
                noticeRetries_[i].notice.type != MeshNoticeType::REDETECTED_DELETED_POLE) {
                noticeRetries_.erase(noticeRetries_.begin() + static_cast<ptrdiff_t>(i));
                break;
            }
        }
    }
    if (noticeRetries_.size() < 24) {
        RetryableMeshNotice r{};
        r.notice        = notice;
        r.nextAttemptMs = nextAttemptMs;
        r.attempts      = attempts;
        noticeRetries_.push_back(r);
    }
}

void TelegramService::drainNoticesWhileOffline(const std::string& reason) {
    const uint32_t now = millis();
    MeshAdminNotice notice;
    while (gatewayMesh_.dequeueAdminNotice(notice)) {
        if (notice.type == MeshNoticeType::NEW_PENDING_POLE) {
            poleRegistry_.recordPendingNoticeResult(notice.poleId, false, reason);
            upsertRetryNotice(notice, now + 5000UL, 0);
        } else if (notice.type == MeshNoticeType::REDETECTED_DELETED_POLE) {
            poleRegistry_.recordRedetectNoticeResult(notice.poleId, false, reason);
            upsertRetryNotice(notice, now + 5000UL, 0);
        } else {
            upsertRetryNotice(notice, now + 5000UL, 0);
        }
    }
}

void TelegramService::dispatchMeshNotices(const std::string& adminChatId, const RouterInputContext& ctx) {
    const uint32_t now = millis();
    auto backoffMs = [](uint8_t attempts) -> uint32_t {
        const uint8_t shift = (attempts > 2) ? 2 : attempts;
        const uint32_t ms = 10000UL << shift;
        return (ms > 60000UL) ? 60000UL : ms;
    };

    for (size_t i = 0; i < noticeRetries_.size();) {
        auto& item = noticeRetries_[i];
        if (static_cast<int32_t>(now - item.nextAttemptMs) >= 0) {
            PoleRecord rec;
            if (item.notice.type == MeshNoticeType::NEW_PENDING_POLE) {
                if (!poleRegistry_.findCopy(item.notice.poleId, rec) ||
                    rec.state != PoleRegState::PENDING ||
                    rec.pendingNoticeDelivered) {
                    noticeRetries_.erase(noticeRetries_.begin() + static_cast<ptrdiff_t>(i));
                    continue;
                }
            } else if (item.notice.type == MeshNoticeType::REDETECTED_DELETED_POLE) {
                if (!poleRegistry_.findCopy(item.notice.poleId, rec) ||
                    rec.state != PoleRegState::DELETED ||
                    !rec.redetectedAfterDelete ||
                    rec.redetectNoticeDelivered) {
                    noticeRetries_.erase(noticeRetries_.begin() + static_cast<ptrdiff_t>(i));
                    continue;
                }
            }

            const bool ok = deliverMeshNotice(adminChatId, ctx, item.notice);
            const bool keepIndefinitely =
                (item.notice.type == MeshNoticeType::NEW_PENDING_POLE ||
                 item.notice.type == MeshNoticeType::REDETECTED_DELETED_POLE);
            if (ok || (!keepIndefinitely && item.attempts + 1 >= 5)) {
                noticeRetries_.erase(noticeRetries_.begin() + static_cast<ptrdiff_t>(i));
                continue;
            }
            if (item.attempts < 250) {
                ++item.attempts;
            }
            item.nextAttemptMs = now + backoffMs(item.attempts);
        }
        ++i;
    }

    MeshAdminNotice notice;
    while (gatewayMesh_.dequeueAdminNotice(notice)) {
        PoleRecord rec;
        if (notice.type == MeshNoticeType::NEW_PENDING_POLE &&
            poleRegistry_.findCopy(notice.poleId, rec) &&
            (rec.state != PoleRegState::PENDING || rec.pendingNoticeDelivered)) {
            continue;
        }
        if (notice.type == MeshNoticeType::REDETECTED_DELETED_POLE &&
            poleRegistry_.findCopy(notice.poleId, rec) &&
            (rec.state != PoleRegState::DELETED || !rec.redetectedAfterDelete || rec.redetectNoticeDelivered)) {
            continue;
        }
        if (!deliverMeshNotice(adminChatId, ctx, notice)) {
            upsertRetryNotice(notice, now + backoffMs(0), 0);
        }
    }
}

void TelegramService::step() {
    const auto bootSt = otaMgr_.bootValidator().state();
    if (bootSt == ota::OtaBootState::LOCAL_HEALTH_FAILED ||
        bootSt == ota::OtaBootState::ROLLBACK_FAILED ||
        bootSt == ota::OtaBootState::ROLLBACK_REQUESTED) {
        apiVerified_ = false;
        return;
    }

    const auto cfg = configStore_.get();
    if (cfg.telegramBotToken != activeToken_) {
        activeToken_ = cfg.telegramBotToken;
        bot_->updateToken(String(activeToken_.c_str()));
        apiVerified_ = false;
    }

    const WifiSnapshot wifiSnap = wifiManager_.getSnapshot();
    if (!wifiSnap.connected || !cfg.hasTelegramCredentials()) {
        apiVerified_ = false;
        drainNoticesWhileOffline(!wifiSnap.connected ? "WIFI_DOWN" : "TELEGRAM_CREDENTIALS_MISSING");
        return;
    }

    if (wifiSnap.sessionId != lastSessionSeen_) {
        lastSessionSeen_ = wifiSnap.sessionId;
        apiVerified_ = false;
        lastVerifyAttemptMs_ = 0;
    }

    const uint32_t now = millis();

    // 1. Verify Telegram Bot API reachability before declaring Online
    if (!apiVerified_) {
        drainNoticesWhileOffline("TELEGRAM_API_UNVERIFIED");
        if (lastVerifyAttemptMs_ == 0 || (now - lastVerifyAttemptMs_ >= config::kTelegramVerifyRetryMs)) {
            lastVerifyAttemptMs_ = now;
            if (bot_->getMe()) {
                apiVerified_ = true;
                Serial.printf("[Telegram] API verified (@%s). Gateway connectivity confirmed.\n",
                              bot_->userName.c_str());
            } else {
                Serial.println("[Telegram] Waiting for Telegram API verification (getMe failed).");
            }
        }
        return;
    }

    const RouterInputContext ctx = buildContext(wifiSnap);

    // 2. Send single Gateway Online notification per verified session
    if (onlineTracker_.shouldSend(wifiSnap.connected, wifiSnap.sessionId, apiVerified_)) {
        const std::string onlineMsg = router_.buildOnlineNotificationText(ctx);
        const std::string menuJson = router_.buildMainMenuKeyboardJson(ctx);
        if (sendChunkedMessage(cfg.telegramAdminChatId, onlineMsg, menuJson)) {
            onlineTracker_.markSent(wifiSnap.sessionId);
            Serial.printf("[Telegram] Gateway Online notification sent (session=%lu).\n",
                          static_cast<unsigned long>(wifiSnap.sessionId));
            std::string otaVerifiedMsg;
            if (otaMgr_.confirmBootIfPending(otaVerifiedMsg)) {
                sendChunkedMessage(cfg.telegramAdminChatId, otaVerifiedMsg, menuJson);
            }
        } else {
            Serial.println("[Telegram] Failed to send Gateway Online notification; will retry.");
            return;
        }
    }

    // 3. Deliver any pending Wi-Fi update result report
    WifiUpdateReport report;
    if (wifiManager_.consumeUpdateReport(report)) {
        char msg[320];
        if (report.success) {
            snprintf(msg, sizeof(msg),
                     "Wi-Fi Update Result: SUCCESS\nSSID: %s\nIP: %s\nSignal: %ld dBm\n%s",
                     report.targetSsid.c_str(),
                     report.ip.c_str(),
                     static_cast<long>(report.rssi),
                     report.message.c_str());
        } else {
            snprintf(msg, sizeof(msg),
                     "Wi-Fi Update Result: FAILED\nTarget SSID: %s\n%s",
                     report.targetSsid.c_str(),
                     report.message.c_str());
        }
        sendChunkedMessage(cfg.telegramAdminChatId, msg, router_.buildMainMenuKeyboardJson(ctx));
    }

    // 4. Deliver mesh discovery / ping alerts & Core 1 action results
    dispatchMeshNotices(cfg.telegramAdminChatId, ctx);

    OutboundNotice notice{};
    while (xQueueReceive(outboundNoticeQueue_, &notice, 0) == pdTRUE) {
        const RouterInputContext freshCtx = buildContext(wifiManager_.getSnapshot());
        sendChunkedMessage(notice.chatId,
                           notice.text,
                           notice.withMainMenu ? router_.buildMainMenuKeyboardJson(freshCtx) : "");
    }

    // 5. Poll Telegram updates at ~800 ms interval (non-blocking relative to Core 1 LoRa loop)
    if (now - lastPollMs_ < config::kTelegramPollIntervalMs) {
        return;
    }
    lastPollMs_ = now;

    const uint32_t pollStart = millis();
    int numNewMessages = bot_->getUpdates(bot_->last_message_received + 1);
    while (numNewMessages > 0) {
        const RouterInputContext liveCtx = buildContext(wifiManager_.getSnapshot());
        for (int i = 0; i < numNewMessages; ++i) {
            const auto& msg = bot_->messages[i];
            const bool isCallback = (msg.type == "callback_query");
            const std::string chatId = msg.chat_id.c_str();
            const std::string text = msg.text.c_str();

            if (isCallback && msg.query_id.length() > 0 &&
                callbackDedup_.seenOrRecord(msg.query_id.c_str())) {
                bot_->answerCallbackQuery(msg.query_id);
                continue;
            }

            // Handle Telegram document (.bin) upload for Gateway OTA or Pole Firmware Staging
            if (!isCallback && msg.hasDocument &&
                router_.isAuthorized(chatId, liveCtx.authorizedAdminChatId) &&
                (router_.inputState() == AdminInputState::AWAITING_GW_OTA_SOURCE ||
                 router_.inputState() == AdminInputState::AWAITING_POLE_OTA_SOURCE)) {
                const bool isGw = (router_.inputState() == AdminInputState::AWAITING_GW_OTA_SOURCE);
                router_.resetInputState();
                std::string shaCaption = msg.file_caption.c_str();
                while (!shaCaption.empty() && shaCaption.front() == ' ') shaCaption.erase(shaCaption.begin());
                while (!shaCaption.empty() && shaCaption.back() == ' ') shaCaption.pop_back();

                sendChunkedMessage(
                    chatId,
                    isGw ? "Downloading & verifying Gateway ESP32-S3 binary from Telegram..."
                         : "Downloading & staging Pole ESP32 binary from Telegram...",
                    "");

                const GatewayOtaResult otaRes = isGw
                    ? otaMgr_.performGatewayOta(msg.file_path.c_str(), shaCaption, true)
                    : otaMgr_.stagePoleFirmware(msg.file_path.c_str(), shaCaption, true);

                sendChunkedMessage(chatId,
                                   (otaRes.ok ? "OTA OK: " : "OTA FAILED: ") + otaRes.message,
                                   otaRes.rebootPending ? "" : router_.buildMainMenuKeyboardJson(liveCtx));
                if (otaRes.ok && otaRes.rebootPending) {
                    delay(800);
                    ESP.restart();
                }
                continue;
            }

            const RouterOutput out = router_.handleIncoming(chatId, text, isCallback, liveCtx);

            if (isCallback) {
                bot_->answerCallbackQuery(msg.query_id);
            }

            if (out.action == RouterActionType::START_GW_OTA_URL) {
                if (out.shouldReply && !out.replyText.empty()) {
                    sendChunkedMessage(chatId, out.replyText, out.inlineKeyboardJson);
                }
                const GatewayOtaResult otaRes = otaMgr_.performGatewayOta(
                    out.otaUrl, out.otaExpectedSha256, false);
                if (otaRes.ok) {
                    configStore_.saveGwOtaUrl(out.otaUrl);
                }
                sendChunkedMessage(chatId,
                                   (otaRes.ok ? "Gateway OTA OK: " : "Gateway OTA FAILED: ") + otaRes.message,
                                   otaRes.rebootPending ? "" : router_.buildMainMenuKeyboardJson(liveCtx));
                if (otaRes.ok && otaRes.rebootPending) {
                    delay(800);
                    ESP.restart();
                }
                continue;
            }

            if (out.action == RouterActionType::STAGE_POLE_OTA_URL) {
                if (out.shouldReply && !out.replyText.empty()) {
                    sendChunkedMessage(chatId, out.replyText, out.inlineKeyboardJson);
                }
                const GatewayOtaResult otaRes = otaMgr_.stagePoleFirmware(
                    out.otaUrl, out.otaExpectedSha256, false);
                if (otaRes.ok) {
                    configStore_.savePoleOtaUrl(out.otaUrl);
                }
                sendChunkedMessage(chatId,
                                   (otaRes.ok ? "Pole Staging OK: " : "Pole Staging FAILED: ") + otaRes.message,
                                   router_.buildMainMenuKeyboardJson(liveCtx));
                continue;
            }

            bool enqueueFailed = false;
            if (out.action != RouterActionType::NONE) {
                PendingGatewayAction action{};
                action.type = out.action;
                action.keepExistingPassword = out.keepExistingPassword;
                snprintf(action.chatId, sizeof(action.chatId), "%s", chatId.c_str());
                snprintf(action.ssid, sizeof(action.ssid), "%s", out.newWifiSsid.c_str());
                snprintf(action.password, sizeof(action.password), "%s", out.newWifiPassword.c_str());
                action.targetPoleId     = out.targetPoleId;
                action.selectedParentId = out.selectedParentId;
                snprintf(action.poleName, sizeof(action.poleName), "%s", out.poleName.c_str());
                snprintf(action.poleLocation, sizeof(action.poleLocation), "%s", out.poleLocation.c_str());
                action.schedule         = out.schedule;
                if (xQueueSend(actionQueue_, &action, pdMS_TO_TICKS(50)) != pdTRUE) {
                    enqueueFailed = true;
                    ++actionQueueDropCount_;
                    Serial.printf("[Telegram] ERROR: actionQueue full; dropped action=%u pole=%s (drops=%lu)\n",
                                  static_cast<unsigned>(action.type),
                                  mesh::formatNodeId(action.targetPoleId).c_str(),
                                  static_cast<unsigned long>(actionQueueDropCount_));
                }
            }

            if (enqueueFailed) {
                sendChunkedMessage(
                    chatId,
                    "Gateway busy: action queue is full; request was NOT accepted. Please wait a moment and retry.",
                    router_.buildMainMenuKeyboardJson(liveCtx));
            } else if (out.shouldReply && !out.replyText.empty()) {
                sendChunkedMessage(chatId, out.replyText, out.inlineKeyboardJson);
            }
        }
        numNewMessages = bot_->getUpdates(bot_->last_message_received + 1);
    }
    lastPollDurationMs_ = millis() - pollStart;
}

} // namespace mscb
