#include "telegram_service.h"

#include "app_config.h"
#include "telegram_paginator.h"

namespace mscb {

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
    outboundNoticeQueue_ = xQueueCreate(24, sizeof(OutboundActionNotice));
    if (!actionQueue_ || !outboundNoticeQueue_) {
        Serial.println("[Telegram] ERROR: Failed to create FreeRTOS queues.");
        return false;
    }

    securedClient_.setCACert(TELEGRAM_CERTIFICATE_ROOT);
    securedClient_.setTimeout(config::kTelegramSocketTimeoutSec);

    activeToken_ = configStore_.get().telegramBotToken;
    bot_ = new UniversalTelegramBot(String(activeToken_.c_str()), securedClient_);
    bot_->longPoll = 0;
    bot_->waitForResponse = 1000;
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
    OutboundActionNotice notice{};
    snprintf(notice.chatId, sizeof(notice.chatId), "%s", chatId);
    const std::string truncatedText =
        telegram::TelegramPaginator::truncateUtf8Bytes(text, sizeof(notice.text) - 1);
    snprintf(notice.text, sizeof(notice.text), "%s", truncatedText.c_str());
    notice.withMainMenu = withMainMenu;
    notice.enqueuedAtMs = millis();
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
    ctx.bootSessionId = gatewayMesh_.bootSessionIdStr();
    ctx.resetReason = resetReasonToString(gatewayMesh_.bootSession().resetReason);
    ctx.brownoutDetected = gatewayMesh_.bootSession().brownoutDetected;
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
            break;
        }
    }
    return allOk;
}

bool TelegramService::deliverMeshNotice(const std::string& adminChatId,
                                        const RouterInputContext& ctx,
                                        const MeshAdminNotice& notice) {
    char buf[640];
    if (notice.type == MeshNoticeType::NEW_PENDING_POLE) {
        PoleRecord parentRec;
        const std::string parentLabel = (notice.parentId == mesh::kGatewayNodeId)
            ? std::string("GATEWAY")
            : ((poleRegistry_.findCopy(notice.parentId, parentRec) && !parentRec.name.empty())
                   ? (parentRec.name + " [" + mesh::formatNodeId(notice.parentId) + "]")
                   : mesh::formatNodeId(notice.parentId));
        char connBuf[48];
        if (notice.hopCount <= 1 && notice.parentId == mesh::kGatewayNodeId) {
            snprintf(connBuf, sizeof(connBuf), "Direct");
        } else {
            snprintf(connBuf, sizeof(connBuf), "Indirect (%u hop%s)",
                     static_cast<unsigned>(notice.hopCount),
                     notice.hopCount == 1 ? "" : "s");
        }
        snprintf(buf, sizeof(buf),
                 "New Pole Detected\n\n"
                 "Pole ID: %s\n"
                 "Status: PENDING REGISTRATION\n"
                 "Parent: %s\n"
                 "Connection: %s\n"
                 "Link Quality: %u/100 (RSSI %d dBm, SNR %.2f dB)",
                 mesh::formatNodeId(notice.poleId).c_str(),
                 parentLabel.c_str(),
                 connBuf,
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
        PoleRecord rec;
        const bool hasRec = poleRegistry_.findCopy(notice.poleId, rec);
        const std::string savedName = (hasRec && !rec.name.empty()) ? rec.name : "<unnamed>";
        snprintf(buf, sizeof(buf),
                 "Deleted Pole Re-detected\n"
                 "Hardware ID: %s\n"
                 "Saved Name: %s\n"
                 "Status remains DELETED (auto-activation blocked).\n"
                 "Select View Deleted Pole or Re-register directly below.",
                 mesh::formatNodeId(notice.poleId).c_str(),
                 savedName.c_str());
        const std::string idHex = mesh::formatNodeId(notice.poleId);
        const std::string kb =
            "[{\"text\":\"View Deleted Pole\",\"callback_data\":\"dv:" + idHex + "\"},"
            "{\"text\":\"Re-register Pole\",\"callback_data\":\"drr:" + idHex + "\"}]";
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
        const std::string label =
            (poleRegistry_.findCopy(notice.poleId, rec) && !rec.name.empty())
                ? rec.name
                : mesh::formatNodeId(notice.poleId);
        const std::string text = formatConciseRelayResultText(label, notice);
        return sendChunkedMessage(adminChatId, text, "");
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
        const char* headline = "Route Assignment";
        if (notice.routeAssignStatus == RouteAssignStatus::DESTINATION_CONFIRMED) {
            if (notice.appliedRegState == static_cast<uint8_t>(mesh::RegStateWire::DELETED)) {
                headline = "Deleted Pole Route CONFIRMED \xe2\x9c\x85";
            } else if (notice.isReregistration) {
                headline = "Deleted Pole Re-registration CONFIRMED \xe2\x9c\x85";
            } else if (notice.appliedRegState == static_cast<uint8_t>(mesh::RegStateWire::ACTIVE)) {
                headline = "Pole Registration & Route CONFIRMED \xe2\x9c\x85";
            } else {
                headline = "Route Assignment CONFIRMED \xe2\x9c\x85";
            }
        } else if (notice.isReregistration) {
            headline = "Deleted Pole Re-registration PENDING/FAILED \xe2\x9a\xa0\xef\xb8\x8f";
        } else if (notice.routeAssignStatus == RouteAssignStatus::TIMED_OUT) {
            headline = "Route Assignment TIMEOUT \xe2\x9a\xa0\xef\xb8\x8f";
        } else {
            headline = "Route Assignment FAILED \xe2\x9a\xa0\xef\xb8\x8f";
        }
        const char* statusTag =
            (notice.routeAssignStatus == RouteAssignStatus::DESTINATION_CONFIRMED)
                ? "DESTINATION_CONFIRMED"
                : ((notice.routeAssignStatus == RouteAssignStatus::TIMED_OUT)
                       ? "ACK_TIMEOUT (Gateway saved only; retrying)"
                       : PoleRegistry::routeAssignStatusToString(notice.routeAssignStatus));
        snprintf(buf, sizeof(buf),
                 "%s\n"
                 "Pole: %s [%s]\n"
                 "Route Status: %s\n"
                 "State: %s | Parent: %s (Hops: %u)\n"
                 "Epoch: %lu | Session: %s\n"
                 "Detail: %s",
                 headline,
                 pName.c_str(),
                 mesh::formatNodeId(notice.poleId).c_str(),
                 statusTag,
                 stateStr,
                 mesh::formatNodeId(notice.parentId).c_str(),
                 static_cast<unsigned>(notice.hopCount),
                 static_cast<unsigned long>(notice.seq),
                 gatewayMesh_.bootSessionIdStr(),
                 notice.detail);
        return sendChunkedMessage(adminChatId, buf, "");
    }
    return true;
}

void TelegramService::syncDiagCounters() {
    cachedP1Depth_          = dispatchCtrl_.p1Depth() + dispatchCtrl_.terminalCmdDepth();
    cachedP2Depth_          = dispatchCtrl_.p2Depth();
    cachedP3Depth_          = dispatchCtrl_.p3Depth();
    cachedCoalescedCount_   = dispatchCtrl_.coalescedCount();
    cachedCancelledCount_   = dispatchCtrl_.cancelledCount();
    cachedDroppedCount_     = dispatchCtrl_.droppedCount();
    cachedDeliveryFailCount_ = dispatchCtrl_.deliveryFailCount();
    cachedLastLatencyMs_    = dispatchCtrl_.lastLatencyMs();
    cachedMaxLatencyMs_     = dispatchCtrl_.maxLatencyMs();
}

void TelegramService::ingestQueuedNotices(uint32_t nowMs, const std::string* offlineReason) {
    if (outboundNoticeQueue_) {
        OutboundActionNotice act{};
        while (xQueueReceive(outboundNoticeQueue_, &act, 0) == pdTRUE) {
            if (act.enqueuedAtMs == 0) {
                act.enqueuedAtMs = nowMs;
            }
            dispatchCtrl_.enqueueActionReply(act);
        }
    }
    MeshAdminNotice notice;
    while (gatewayMesh_.dequeueAdminNotice(notice)) {
        if (notice.enqueuedAtMs == 0) {
            notice.enqueuedAtMs = nowMs;
        }
        if (offlineReason != nullptr) {
            if (notice.type == MeshNoticeType::NEW_PENDING_POLE) {
                poleRegistry_.recordPendingNoticeResult(notice.poleId, false, *offlineReason);
            } else if (notice.type == MeshNoticeType::REDETECTED_DELETED_POLE) {
                poleRegistry_.recordRedetectNoticeResult(notice.poleId, false, *offlineReason);
            }
        }
        if (!dispatchCtrl_.enqueueMeshNoticeChecked(notice, nowMs)) {
            if (notice.type == MeshNoticeType::NEW_PENDING_POLE) {
                poleRegistry_.markPendingNoticeQueued(notice.poleId, false, "DISPATCH_QUEUE_FULL");
            } else if (notice.type == MeshNoticeType::REDETECTED_DELETED_POLE) {
                poleRegistry_.markRedetectNoticeQueued(notice.poleId, false, "DISPATCH_QUEUE_FULL");
            }
        }
    }
    syncDiagCounters();
}

bool TelegramService::isMeshNoticeStillValid(const MeshAdminNotice& notice, bool& outKeepIndefinitely) {
    outKeepIndefinitely = false;
    PoleRecord rec;
    if (notice.type == MeshNoticeType::NEW_PENDING_POLE) {
        outKeepIndefinitely = true;
        return poleRegistry_.findCopy(notice.poleId, rec) &&
               rec.state == PoleRegState::PENDING &&
               !rec.pendingNoticeDelivered;
    }
    if (notice.type == MeshNoticeType::REDETECTED_DELETED_POLE) {
        outKeepIndefinitely = true;
        return poleRegistry_.findCopy(notice.poleId, rec) &&
               rec.state == PoleRegState::DELETED &&
               rec.redetectedAfterDelete &&
               !rec.redetectNoticeDelivered;
    }
    if (notice.type == MeshNoticeType::ROUTE_ASSIGN_RESULT &&
        notice.routeAssignStatus != RouteAssignStatus::DESTINATION_CONFIRMED) {
        if (poleRegistry_.findCopy(notice.poleId, rec) &&
            rec.routeAssignStatus == RouteAssignStatus::DESTINATION_CONFIRMED &&
            !rec.pendingRouteAssignUnresolved) {
            return false;
        }
    }
    return true;
}

bool TelegramService::flushTerminalCommandResults(const std::string& adminChatId,
                                                  uint32_t nowMs,
                                                  uint8_t maxCount) {
    TelegramDispatchController::QueuedMeshItem item{};
    uint8_t sentCount = 0;
    const TelegramDispatchBudget budget{};
    const uint32_t startMs = nowMs;
    while (sentCount < maxCount &&
           (millis() - startMs) < budget.p1TimeBudgetMs &&
           dispatchCtrl_.popNextTerminalCommandResult(millis(), item)) {
        bool keepIndef = false;
        if (!isMeshNoticeStillValid(item.notice, keepIndef)) {
            dispatchCtrl_.recordNoticeCancelled();
            continue;
        }
        const RouterInputContext freshCtx = buildContext(wifiManager_.getSnapshot());
        const bool ok = deliverMeshNotice(adminChatId, freshCtx, item.notice);
        const uint32_t doneMs = millis();
        dispatchCtrl_.reportMeshNoticeOutcome(item, ok, doneMs, budget.maxTerminalCmdRetries);
        if (ok) {
            ++sentCount;
        } else {
            Serial.printf("[Telegram] WARN: Terminal relay notice send failed cmd=#%lu pole=%s attempt=%u (fails=%lu drops=%lu)\n",
                          static_cast<unsigned long>(item.notice.commandId),
                          mesh::formatNodeId(item.notice.poleId).c_str(),
                          static_cast<unsigned>(item.attempts + 1),
                          static_cast<unsigned long>(dispatchCtrl_.deliveryFailCount()),
                          static_cast<unsigned long>(dispatchCtrl_.droppedCount()));
            syncDiagCounters();
            return false;
        }
    }
    syncDiagCounters();
    return true;
}

bool TelegramService::flushPriority1Replies(uint32_t nowMs, uint8_t maxCount) {
    OutboundActionNotice reply{};
    uint8_t sentCount = 0;
    const TelegramDispatchBudget budget{};
    const uint32_t startMs = nowMs;
    while (sentCount < maxCount &&
           (millis() - startMs) < budget.p1TimeBudgetMs &&
           dispatchCtrl_.popNextPriority1(millis(), reply)) {
        const RouterInputContext freshCtx = buildContext(wifiManager_.getSnapshot());
        const bool ok = sendChunkedMessage(
            reply.chatId,
            reply.text,
            reply.withMainMenu ? router_.buildMainMenuKeyboardJson(freshCtx) : "");
        const uint32_t doneMs = millis();
        if (ok) {
            dispatchCtrl_.recordNoticeDelivered(reply.enqueuedAtMs, doneMs);
            ++sentCount;
        } else {
            dispatchCtrl_.requeuePriority1Failure(reply, doneMs, budget.maxActionNoticeRetries);
            syncDiagCounters();
            return false;
        }
    }
    syncDiagCounters();
    return true;
}

void TelegramService::drainNoticesWhileOffline(const std::string& reason) {
    ingestQueuedNotices(millis(), &reason);
}

void TelegramService::dispatchMeshNotices(const std::string& adminChatId, const RouterInputContext& ctx) {
    const uint32_t startMs = millis();
    const TelegramDispatchBudget budget{};
    ingestQueuedNotices(startMs, nullptr);

    auto processPriorityTier = [&](NoticePriority tier, uint8_t maxPerStep) -> bool {
        uint8_t sentInTier = 0;
        TelegramDispatchController::QueuedMeshItem item{};
        while (sentInTier < maxPerStep &&
               (millis() - startMs) < budget.backgroundTimeBudgetMs &&
               dispatchCtrl_.popNextDueMeshNotice(tier, millis(), item)) {
            bool keepIndef = false;
            if (!isMeshNoticeStillValid(item.notice, keepIndef)) {
                dispatchCtrl_.recordNoticeCancelled();
                continue;
            }
            const bool ok = deliverMeshNotice(adminChatId, ctx, item.notice);
            const uint32_t doneMs = millis();
            const uint8_t retryCap = keepIndef ? 250 : budget.maxNonCriticalRetries;
            dispatchCtrl_.reportMeshNoticeOutcome(item, ok, doneMs, retryCap);
            if (!ok) {
                if ((item.attempts + 1) >= retryCap) {
                    if (item.notice.type == MeshNoticeType::NEW_PENDING_POLE) {
                        poleRegistry_.markPendingNoticeQueued(
                            item.notice.poleId, false, "DISPATCH_RETRY_CAP_REARMED");
                    } else if (item.notice.type == MeshNoticeType::REDETECTED_DELETED_POLE) {
                        poleRegistry_.markRedetectNoticeQueued(
                            item.notice.poleId, false, "DISPATCH_RETRY_CAP_REARMED");
                    }
                }
                syncDiagCounters();
                return false;
            }
            ++sentInTier;
        }
        return true;
    };

    if (!flushTerminalCommandResults(adminChatId, millis(), budget.maxTerminalCmdPerStep)) {
        syncDiagCounters();
        return;
    }

    if (processPriorityTier(NoticePriority::PRIORITY_2_IMPORTANT, budget.maxPriority2PerStep)) {
        if ((millis() - startMs) < budget.backgroundTimeBudgetMs &&
            dispatchCtrl_.p1Depth() == 0 &&
            dispatchCtrl_.terminalCmdDepth() == 0) {
            (void)processPriorityTier(NoticePriority::PRIORITY_3_BACKGROUND, budget.maxPriority3PerStep);
        }
    }

    const uint32_t dur = millis() - startMs;
    lastNoticeDispatchDurationMs_ = dur;
    if (dur > maxNoticeDispatchDurationMs_) {
        maxNoticeDispatchDurationMs_ = dur;
    }
    syncDiagCounters();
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
        lastOnlineAttemptMs_ = 0;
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

    // 2. Send single Gateway Online notification per verified session (rate-limited, never blocking polling)
    bool onlineSendAttemptFailed = false;
    if (onlineTracker_.shouldSend(wifiSnap.connected, wifiSnap.sessionId, apiVerified_) &&
        (lastOnlineAttemptMs_ == 0 || (now - lastOnlineAttemptMs_) >= config::kTelegramVerifyRetryMs)) {
        lastOnlineAttemptMs_ = now;
        const std::string onlineMsg = router_.buildOnlineNotificationText(ctx);
        const std::string menuJson = router_.buildMainMenuKeyboardJson(ctx);
        if (sendChunkedMessage(cfg.telegramAdminChatId, onlineMsg, menuJson)) {
            onlineTracker_.markSent(wifiSnap.sessionId);
            Serial.printf("[Telegram] Gateway Online notification sent (session=%lu boot=%s).\n",
                          static_cast<unsigned long>(wifiSnap.sessionId),
                          ctx.bootSessionId.c_str());
            std::string otaVerifiedMsg;
            if (otaMgr_.confirmBootIfPending(otaVerifiedMsg)) {
                sendChunkedMessage(cfg.telegramAdminChatId, otaVerifiedMsg, menuJson);
            }
        } else {
            onlineSendAttemptFailed = true;
            Serial.println("[Telegram] Failed to send Gateway Online notification; polling continues and online notice will retry.");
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

    // 4. Dedicated High-Priority Path: Ingest & flush terminal Relay command results FIRST,
    //    followed by immediate action replies BEFORE Telegram getUpdates() polling/background notices.
    const TelegramDispatchBudget budget{};
    ingestQueuedNotices(millis(), nullptr);
    const bool cmdSendHealthy = flushTerminalCommandResults(
        cfg.telegramAdminChatId, millis(), budget.maxTerminalCmdPerStep);
    const bool p1SendHealthy = flushPriority1Replies(millis(), budget.maxPriority1PerStep);

    // 5. Poll Telegram updates BEFORE bounded background P2/P3 notices so incoming commands
    //    never wait behind a route/status notification backlog.
    const bool pollDue = immediatePollPending_ || (lastPollMs_ == 0) ||
                         ((now - lastPollMs_) >= config::kTelegramPollIntervalMs);
    bool handledUserUpdate = false;
    if (pollDue) {
        if (lastGetUpdatesAttemptMs_ != 0) {
            const uint32_t delayMs = now - lastGetUpdatesAttemptMs_;
            lastGetUpdatesDelayMs_ = delayMs;
            if (delayMs > maxGetUpdatesDelayMs_) {
                maxGetUpdatesDelayMs_ = delayMs;
            }
        }
        lastGetUpdatesAttemptMs_ = now;
        lastPollMs_ = now;

        const uint32_t pollStart = millis();
        const int numNewMessages = bot_->getUpdates(bot_->last_message_received + 1);
        immediatePollPending_ = (numNewMessages > 0);
        if (numNewMessages > 0) {
            handledUserUpdate = true;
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
        }
        lastPollDurationMs_ = millis() - pollStart;
    }

    // 5b. Post-poll terminal command & P1 flush: never allow continuous incoming Telegram
    //     user updates to starve Relay ACK/TIMEOUT results across poll iterations.
    ingestQueuedNotices(millis(), nullptr);
    const bool postCmdHealthy = flushTerminalCommandResults(
        cfg.telegramAdminChatId, millis(), budget.maxTerminalCmdPerStep);
    const bool postP1Healthy = flushPriority1Replies(millis(), budget.maxPriority1PerStep);

    // 6. Bounded Priority 2 (important alerts) & Priority 3 (background route status) dispatch.
    //    Skip background notices if high-priority send failed or another update is pending immediately.
    if (cmdSendHealthy && p1SendHealthy && postCmdHealthy && postP1Healthy &&
        !onlineSendAttemptFailed && !immediatePollPending_ && !handledUserUpdate) {
        dispatchMeshNotices(cfg.telegramAdminChatId, buildContext(wifiManager_.getSnapshot()));
    }
}

} // namespace mscb
