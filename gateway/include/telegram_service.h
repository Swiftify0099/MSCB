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
    uint32_t actionQueueDropCount() const { return actionQueueDropCount_; }
    uint32_t outboundNoticeDropCount() const { return outboundNoticeDropCount_; }

private:
    struct RetryableMeshNotice {
        MeshAdminNotice notice{};
        uint32_t nextAttemptMs = 0;
        uint8_t  attempts      = 0;
    };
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
    uint32_t lastSessionSeen_ = 0;
    uint32_t lastVerifyAttemptMs_ = 0;
    uint32_t lastPollMs_ = 0;
    uint32_t actionQueueDropCount_ = 0;
    uint32_t outboundNoticeDropCount_ = 0;
    CallbackDeduplicator callbackDedup_;
    std::vector<RetryableMeshNotice> noticeRetries_;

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
    void upsertRetryNotice(const MeshAdminNotice& notice, uint32_t nextAttemptMs, uint8_t attempts);
    void drainNoticesWhileOffline(const std::string& reason);
    void dispatchMeshNotices(const std::string& adminChatId, const RouterInputContext& ctx);
};

} // namespace mscb
