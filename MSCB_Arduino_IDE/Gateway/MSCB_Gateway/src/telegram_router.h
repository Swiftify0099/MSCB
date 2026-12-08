#pragma once

/**
 * @file telegram_router.h
 * @brief Centralized Telegram message/callback router, authorization guard,
 *        Wi-Fi configuration state machine, Online notification tracker,
 *        Phase 2 Pole Registration/Mesh, and Phase 3 Directory/Control/ACK status.
 */

#include <stdint.h>
#include <string>
#include <vector>

#include "command_manager.h"
#include "config_store.h"
#include "ota_protocol.h"
#include "pole_registry.h"
#include "telegram_paginator.h"

namespace mscb {

enum class AdminInputState : uint8_t {
    NONE = 0,
    AWAITING_SSID,
    AWAITING_PASS,
    AWAITING_BOTH_SSID,
    AWAITING_BOTH_PASS,
    AWAITING_POLE_NAME,
    AWAITING_POLE_LOCATION,
    AWAITING_POLE_PARENT,
    AWAITING_POLE_CONFIRM,
    AWAITING_POLE_SCHEDULE,
    AWAITING_GW_OTA_SOURCE,
    AWAITING_POLE_OTA_SOURCE
};

enum class RouterActionType : uint8_t {
    NONE = 0,
    UPDATE_WIFI,
    RECONNECT_WIFI,
    REGISTER_POLE,
    DELETE_POLE,
    RESTORE_POLE,
    REREGISTER_POLE,
    MESH_PING_POLE,
    POLE_ON,
    POLE_OFF,
    BRANCH_ON,
    BRANCH_OFF,
    ALL_ON,
    ALL_OFF,
    SET_POLE_SCHEDULE,
    ENABLE_POLE_SCHEDULE,
    DISABLE_POLE_SCHEDULE,
    START_GW_OTA_URL,
    STAGE_POLE_OTA_URL,
    START_POLE_OTA_ONE,
    START_POLE_OTA_ALL
};

struct RouterInputContext {
    std::string gatewayId;
    std::string firmwareVersion;
    std::string authorizedAdminChatId;

    // Current Wi-Fi state (never expose wifiPassword in replies)
    bool wifiConnected = false;
    std::string currentSsid;
    std::string currentIp;
    int32_t currentRssi = 0;
    uint32_t wifiUptimeSec = 0;
    uint32_t wifiDisconnectCount = 0;
    bool hasStoredPassword = false;

    // Current LoRa hardware/init & security state
    std::string loraSummary;
    bool meshSecurityReady = false;
    uint32_t freeHeapBytes = 0;

    // Phase 4 time context
    bool gatewayTimeValid = false;
    uint32_t gatewayUnixEpochSec = 0;
    int32_t tzOffsetSec = 19800;
    uint32_t currentMillis = 0;
    std::string bootSessionId = "B0-00000000";
    std::string resetReason = "UNKNOWN";
    bool brownoutDetected = false;

    // Phase 5 OTA context
    bool stagedPoleOtaReady = false;
    uint32_t stagedPoleOtaBytes = 0;
    uint16_t stagedPoleOtaChunks = 0;
    std::string stagedPoleOtaShaPrefix;
    std::string configuredGwOtaUrl;
    std::string configuredPoleOtaUrl;
    bool poleOtaRunning = false;

    // Phase 2, 3, 4, 5 snapshots
    std::vector<PoleRecord> poles;
    std::vector<PoleCommandRecord> recentCommands;
    std::vector<ota::OtaPoleJob> otaJobs;
};

struct RouterOutput {
    bool shouldReply = false;
    std::string replyText;
    std::string inlineKeyboardJson; // Empty if plain text reply
    bool ackCallbackOnly = false;   // True for noop pagination indicator

    RouterActionType action = RouterActionType::NONE;
    std::string newWifiSsid;
    std::string newWifiPassword;
    bool keepExistingPassword = false;

    // Phase 2, 3, 4, 5 Pole & OTA action payload
    uint64_t targetPoleId   = 0;
    uint64_t selectedParentId = mesh::kGatewayNodeId;
    std::string poleName;
    std::string poleLocation;
    PoleSchedule schedule{};
    std::string otaUrl;
    std::string otaExpectedSha256;
};

class OnlineNotificationTracker {
public:
    bool shouldSend(bool wifiConnected, uint32_t sessionId, bool telegramVerified) const;
    void markSent(uint32_t sessionId);
    void reset();
    uint32_t lastNotifiedSession() const { return lastNotifiedSession_; }

private:
    uint32_t lastNotifiedSession_ = 0;
};

class TelegramRouter {
public:
    bool isAuthorized(const std::string& chatId, const std::string& authorizedAdminChatId) const;

    RouterOutput handleIncoming(const std::string& chatId,
                                const std::string& text,
                                bool isCallbackQuery,
                                const RouterInputContext& ctx);

    std::string buildOnlineNotificationText(const RouterInputContext& ctx) const;
    std::string buildMainMenuKeyboardJson(const RouterInputContext& ctx) const;
    std::string buildMainMenuKeyboardJson() const;

    AdminInputState inputState() const { return inputState_; }
    void resetInputState();

private:
    AdminInputState inputState_ = AdminInputState::NONE;
    std::string stagedSsid_;

    uint64_t stagedPoleId_     = 0;
    bool     stagedIsReregister_ = false;
    std::string stagedPoleName_;
    std::string stagedPoleLoc_;
    uint64_t stagedParentId_   = mesh::kGatewayNodeId;

    RouterOutput buildMainMenu(const RouterInputContext& ctx) const;
    RouterOutput buildStatusReply(const RouterInputContext& ctx) const;
    RouterOutput buildWifiMenu(const RouterInputContext& ctx) const;
    RouterOutput buildLoraReply(const RouterInputContext& ctx) const;

    RouterOutput buildPendingList(size_t page, const RouterInputContext& ctx) const;
    RouterOutput buildPendingDetail(uint64_t poleId, const RouterInputContext& ctx) const;
    RouterOutput buildActiveList(size_t page, const RouterInputContext& ctx) const;
    RouterOutput buildActiveDetail(uint64_t poleId, size_t childPage, const RouterInputContext& ctx) const;
    RouterOutput buildScheduleMenu(uint64_t poleId, const RouterInputContext& ctx) const;
    RouterOutput buildCommandStatusList(size_t page, const RouterInputContext& ctx) const;
    RouterOutput buildDeleteConfirm(uint64_t poleId, const RouterInputContext& ctx) const;
    RouterOutput buildDeletedList(size_t page, const RouterInputContext& ctx) const;
    RouterOutput buildDeletedDetail(uint64_t poleId, const RouterInputContext& ctx) const;
    RouterOutput buildMeshTopology(size_t page, const RouterInputContext& ctx) const;
    RouterOutput buildParentSelector(size_t page, const RouterInputContext& ctx) const;
    RouterOutput buildRegistrationConfirm(const RouterInputContext& ctx) const;

    // Phase 5 OTA menus
    RouterOutput buildOtaMenu(const RouterInputContext& ctx) const;
    RouterOutput buildOtaIndividualList(size_t page, const RouterInputContext& ctx) const;
    RouterOutput buildOtaAllConfirm(const RouterInputContext& ctx) const;
    RouterOutput buildOtaStatusList(size_t page, const RouterInputContext& ctx) const;

    RouterOutput handleDirectWifiCommand(const std::string& text, const RouterInputContext& ctx);
    RouterOutput handlePendingInput(const std::string& text, const RouterInputContext& ctx);

    static const PoleRecord* findPole(const RouterInputContext& ctx, uint64_t poleId);
    static std::vector<PoleRecord> collectDescendants(const RouterInputContext& ctx, uint64_t rootParentId);
    static const char* relayStateTag(uint8_t confirmedRelayState);
    static std::string describePoleLabel(const RouterInputContext& ctx, uint64_t nodeId);
    static bool parsePageSuffix(const std::string& text, const char* prefix, size_t& outPage);
    static bool parseChildPageCallback(const std::string& text, uint64_t& outPoleId, size_t& outPage);
};

} // namespace mscb
