#pragma once

/**
 * @file telegram_service.h
 * @brief Non-blocking FreeRTOS (Core 0) Telegram Bot service using
 *        UniversalTelegramBot + ArduinoJson v6 + WiFiClientSecure.
 */

#include <Arduino.h>
#include <NetworkClientSecure.h>
#include <WiFiClientSecure.h>
#include <UniversalTelegramBot.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include "config_store.h"
#include "gateway_mesh.h"
#include "gateway_ota.h"
#include "gateway_reliability.h"
#include "lora_radio.h"
#include "pole_registry_store.h"
#include "telegram_router.h"
#include "wifi_manager.h"

namespace mscb {

struct PendingGatewayAction {
    RouterActionType type = RouterActionType::NONE;
    char chatId[32]{};
    char ssid[36]{};
    char password[68]{};
    bool keepExistingPassword = false;

    uint64_t targetPoleId     = 0;
    uint64_t selectedParentId = 0;
    char poleName[100]{};
    char poleLocation[152]{};
    PoleSchedule schedule{};
};

class TelegramService {
public:
    TelegramService(ConfigStore& configStore,
                    WifiManager& wifiManager,
                    LoraRadio& loraRadio,
                    PoleRegistryStore& poleRegistry,
                    GatewayMesh& gatewayMesh,
                    GatewayOtaManager& otaMgr);

    bool begin();
    bool dequeueAction(PendingGatewayAction& outAction);
    void sendActionNotice(const char* chatId, const std::string& text, bool withMainMenu = false);

    bool isApiVerified() const { return apiVerified_; }
    bool isServiceInitialized() const {
        return actionQueue_ != nullptr && outboundNoticeQueue_ != nullptr && taskHandle_ != nullptr;
    }
    uint32_t lastPollDurationMs() const { return lastPollDurationMs_; }
    uint32_t lastGetUpdatesDelayMs() const { return lastGetUpdatesDelayMs_; }
    uint32_t maxGetUpdatesDelayMs() const { return maxGetUpdatesDelayMs_; }
    uint32_t lastNoticeDispatchDurationMs() const { return lastNoticeDispatchDurationMs_; }
    uint32_t maxNoticeDispatchDurationMs() const { return maxNoticeDispatchDurationMs_; }
    uint32_t actionQueueDropCount() const { return actionQueueDropCount_; }
    uint32_t outboundNoticeDropCount() const { return outboundNoticeDropCount_; }
    size_t   tgPriority1QueueDepth() const { return cachedP1Depth_; }
    size_t   tgPriority2QueueDepth() const { return cachedP2Depth_; }
    size_t   tgPriority3QueueDepth() const { return cachedP3Depth_; }
    uint32_t tgNoticeCoalescedCount() const { return cachedCoalescedCount_; }
    uint32_t tgNoticeCancelledCount() const { return cachedCancelledCount_; }
    uint32_t tgNoticeDroppedCount() const { return cachedDroppedCount_; }
    uint32_t tgDeliveryFailCount() const { return cachedDeliveryFailCount_; }
    uint32_t tgLastNoticeLatencyMs() const { return cachedLastLatencyMs_; }
    uint32_t tgMaxNoticeLatencyMs() const { return cachedMaxLatencyMs_; }

private:
    ConfigStore& configStore_;
    WifiManager& wifiManager_;
    LoraRadio& loraRadio_;
    PoleRegistryStore& poleRegistry_;
    GatewayMesh& gatewayMesh_;
    GatewayOtaManager& otaMgr_;

    WiFiClientSecure securedClient_;
    UniversalTelegramBot* bot_ = nullptr;
    TelegramRouter router_;
    OnlineNotificationTracker onlineTracker_;

    TaskHandle_t taskHandle_ = nullptr;
    QueueHandle_t actionQueue_ = nullptr;
    QueueHandle_t outboundNoticeQueue_ = nullptr;

    std::string activeToken_;
    volatile bool apiVerified_ = false;
    volatile uint32_t lastPollDurationMs_ = 0;
    volatile uint32_t lastGetUpdatesDelayMs_ = 0;
    volatile uint32_t maxGetUpdatesDelayMs_ = 0;
    volatile uint32_t lastNoticeDispatchDurationMs_ = 0;
    volatile uint32_t maxNoticeDispatchDurationMs_ = 0;
    volatile size_t   cachedP1Depth_ = 0;
    volatile size_t   cachedP2Depth_ = 0;
    volatile size_t   cachedP3Depth_ = 0;
    volatile uint32_t cachedCoalescedCount_ = 0;
    volatile uint32_t cachedCancelledCount_ = 0;
    volatile uint32_t cachedDroppedCount_ = 0;
    volatile uint32_t cachedDeliveryFailCount_ = 0;
    volatile uint32_t cachedLastLatencyMs_ = 0;
    volatile uint32_t cachedMaxLatencyMs_ = 0;
    uint32_t lastSessionSeen_ = 0;
    uint32_t lastVerifyAttemptMs_ = 0;
    uint32_t lastOnlineAttemptMs_ = 0;
    uint32_t lastPollMs_ = 0;
    uint32_t lastGetUpdatesAttemptMs_ = 0;
    bool     immediatePollPending_ = false;
    uint32_t actionQueueDropCount_ = 0;
    uint32_t outboundNoticeDropCount_ = 0;
    CallbackDeduplicator callbackDedup_;
    TelegramDispatchController dispatchCtrl_;

    static void taskTrampoline(void* arg);
    void runTaskLoop();
    void step();

    RouterInputContext buildContext(const WifiSnapshot& wifiSnap) const;
    bool sendChunkedMessage(const std::string& chatId,
                            const std::string& text,
                            const std::string& inlineKeyboardJson);
    bool deliverMeshNotice(const std::string& adminChatId,
                           const RouterInputContext& ctx,
                           const MeshAdminNotice& notice);
    void ingestQueuedNotices(uint32_t nowMs, const std::string* offlineReason = nullptr);
    bool isMeshNoticeStillValid(const MeshAdminNotice& notice, bool& outKeepIndefinitely);
    bool flushTerminalCommandResults(const std::string& adminChatId, uint32_t nowMs, uint8_t maxCount);
    bool flushPriority1Replies(uint32_t nowMs, uint8_t maxCount);
    void drainNoticesWhileOffline(const std::string& reason);
    void dispatchMeshNotices(const std::string& adminChatId, const RouterInputContext& ctx);
    void syncDiagCounters();
};

} // namespace mscb
