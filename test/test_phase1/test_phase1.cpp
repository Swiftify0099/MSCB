#include <unity.h>

#include <string>
#include <vector>

#include "config_store.h"
#include "gateway_pins.h"
#include "lora_radio_config.h"
#include "telegram_limits.h"
#include "telegram_paginator.h"
#include "telegram_router.h"

using namespace mscb;

void setUp() {}
void tearDown() {}

void test_fixed_lora_parameters() {
    TEST_ASSERT_EQUAL_INT32(433000000L, lora::kFrequencyHz);
    TEST_ASSERT_EQUAL_UINT8(7, lora::kSpreadingFactor);
    TEST_ASSERT_EQUAL_INT32(125000L, lora::kSignalBandwidth);
    TEST_ASSERT_EQUAL_UINT8(5, lora::kCodingRateDenom);
    TEST_ASSERT_EQUAL_UINT8(20, lora::kTxPowerDbm);
    TEST_ASSERT_EQUAL_UINT8(0x12, lora::kSyncWord);
    TEST_ASSERT_TRUE(lora::kEnableCrc);
}

void test_supplied_gateway_pins_preserved_and_conflicts_detected() {
    const auto& pins = hardware::kSuppliedGatewayLoraPins;
    TEST_ASSERT_EQUAL_INT8(5, pins.nss);
    TEST_ASSERT_EQUAL_INT8(14, pins.rst);
    TEST_ASSERT_EQUAL_INT8(2, pins.dio0);
    TEST_ASSERT_EQUAL_INT8(18, pins.sck);
    TEST_ASSERT_EQUAL_INT8(19, pins.miso);
    TEST_ASSERT_EQUAL_INT8(23, pins.mosi);

    // On ESP32-S3, GPIO 23 does not exist in SOC_GPIO_VALID_GPIO_MASK and GPIO 19 is USB D-.
    const auto report = hardware::validateGatewayLoraPins(pins, true);
    TEST_ASSERT_FALSE(report.validForBoard);
    TEST_ASSERT_TRUE(report.issueCount >= 2);

    bool foundGpio23 = false;
    bool foundGpio19 = false;
    for (size_t i = 0; i < report.issueCount; ++i) {
        if (report.issues[i].gpio == 23 && report.issues[i].fatal) {
            foundGpio23 = true;
        }
        if (report.issues[i].gpio == 19 && report.issues[i].fatal) {
            foundGpio19 = true;
        }
    }
    TEST_ASSERT_TRUE(foundGpio23);
    TEST_ASSERT_TRUE(foundGpio19);

    // Sanity check: an explicitly valid ESP32-S3 SPI pin set passes validation
    const hardware::LoraPinAssignment validPins{10, 14, 4, 12, 13, 11};
    const auto validReport = hardware::validateGatewayLoraPins(validPins, true);
    TEST_ASSERT_TRUE(validReport.validForBoard);
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(validReport.issueCount));
}

void test_credential_validation_and_redaction() {
    TEST_ASSERT_TRUE(validateWifiSsid("MSCB-StreetLight-AP").ok);
    TEST_ASSERT_FALSE(validateWifiSsid("").ok);
    TEST_ASSERT_FALSE(validateWifiSsid(std::string(33, 'A')).ok);
    TEST_ASSERT_FALSE(validateWifiSsid("Bad\nSSID").ok);

    TEST_ASSERT_TRUE(validateWifiPassword("").ok); // Open network allowed
    TEST_ASSERT_TRUE(validateWifiPassword("StrongPass123").ok);
    TEST_ASSERT_FALSE(validateWifiPassword("short").ok);
    TEST_ASSERT_FALSE(validateWifiPassword(std::string(64, 'z')).ok); // non-hex 64 chars
    TEST_ASSERT_TRUE(validateWifiPassword(std::string(64, 'a')).ok);  // valid 64-hex PSK

    TEST_ASSERT_TRUE(validateBotToken("123456789:ABCdefGHIjklMNOpqrsTUVwxyz12345").ok);
    TEST_ASSERT_FALSE(validateBotToken("invalidtoken").ok);
    TEST_ASSERT_TRUE(validateAdminChatId("987654321").ok);
    TEST_ASSERT_TRUE(validateAdminChatId("-100123456789").ok);
    TEST_ASSERT_FALSE(validateAdminChatId("abc123").ok);

    TEST_ASSERT_EQUAL_STRING("<unset>", redactSecret("").c_str());
    TEST_ASSERT_EQUAL_STRING("<configured>", redactSecret("MySecretPass!").c_str());
}

void test_telegram_paginator_enforces_limits_and_navigation() {
    std::vector<telegram::MenuButtonItem> items;
    for (int i = 1; i <= 250; ++i) {
        items.push_back({"Pole-" + std::to_string(i), "pole:" + std::to_string(i)});
    }

    telegram::PaginationOptions opts;
    opts.pageCallbackPrefix = "pg:poles:";
    opts.pageSize = 10;
    opts.columnsPerRow = 2;
    opts.backLabel = "Back";
    opts.backCallback = "cmd:menu";

    // Page 0: no Prev, has Next, 10 items + Page + Next + Back = 13 buttons
    const auto p0 = telegram::TelegramPaginator::buildPage(items, 0, opts);
    TEST_ASSERT_TRUE(p0.ok);
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(p0.currentPage));
    TEST_ASSERT_EQUAL_UINT32(25, static_cast<uint32_t>(p0.totalPages));
    TEST_ASSERT_TRUE(p0.totalButtons <= telegram::kMaxInlineButtonsPerMsg);
    TEST_ASSERT_EQUAL_UINT32(13, static_cast<uint32_t>(p0.totalButtons));
    TEST_ASSERT_TRUE(p0.toInlineKeyboardJson().find("pg:poles:1") != std::string::npos);
    TEST_ASSERT_TRUE(p0.toInlineKeyboardJson().find("< Prev") == std::string::npos);

    // Middle page 12: both Prev (11) and Next (13)
    const auto p12 = telegram::TelegramPaginator::buildPage(items, 12, opts);
    TEST_ASSERT_TRUE(p12.ok);
    TEST_ASSERT_EQUAL_UINT32(14, static_cast<uint32_t>(p12.totalButtons));
    TEST_ASSERT_TRUE(p12.toInlineKeyboardJson().find("pg:poles:11") != std::string::npos);
    TEST_ASSERT_TRUE(p12.toInlineKeyboardJson().find("pg:poles:13") != std::string::npos);

    // Last page 24: has Prev (23), no Next
    const auto p24 = telegram::TelegramPaginator::buildPage(items, 24, opts);
    TEST_ASSERT_TRUE(p24.ok);
    TEST_ASSERT_TRUE(p24.toInlineKeyboardJson().find("pg:poles:23") != std::string::npos);
    TEST_ASSERT_TRUE(p24.toInlineKeyboardJson().find("Next >") == std::string::npos);

    // Oversized pageSize is dynamically clamped below 100 buttons
    opts.pageSize = 200;
    const auto clamped = telegram::TelegramPaginator::buildPage(items, 0, opts);
    TEST_ASSERT_TRUE(clamped.ok);
    TEST_ASSERT_TRUE(clamped.totalButtons <= telegram::kMaxInlineButtonsPerMsg);
    TEST_ASSERT_TRUE(clamped.effectivePageSize < 100);

    // Reject callback_data > 64 bytes
    std::vector<telegram::MenuButtonItem> badItems = {
        {"Bad", std::string(65, 'x')}
    };
    const auto bad = telegram::TelegramPaginator::buildPage(badItems, 0, opts);
    TEST_ASSERT_FALSE(bad.ok);

    // Split text > 4096 chars
    std::string longText;
    for (int i = 0; i < 200; ++i) {
        longText += "Line " + std::to_string(i) + " - diagnostic status payload line.\n";
    }
    const auto chunks = telegram::TelegramPaginator::splitMessageText(longText);
    TEST_ASSERT_TRUE(chunks.size() >= 2);
    for (const auto& c : chunks) {
        TEST_ASSERT_TRUE(c.size() <= telegram::kMaxMessageTextChars);
    }
}

void test_telegram_router_auth_wifi_and_online_tracker() {
    OnlineNotificationTracker tracker;
    // Must NOT notify before Wi-Fi connected AND Telegram API verified
    TEST_ASSERT_FALSE(tracker.shouldSend(false, 1, false));
    TEST_ASSERT_FALSE(tracker.shouldSend(true, 1, false));
    TEST_ASSERT_FALSE(tracker.shouldSend(true, 0, true));
    TEST_ASSERT_TRUE(tracker.shouldSend(true, 1, true));
    tracker.markSent(1);
    // Must NOT send duplicate for the same connection session
    TEST_ASSERT_FALSE(tracker.shouldSend(true, 1, true));
    // Must send again after disconnect + new connection session
    TEST_ASSERT_TRUE(tracker.shouldSend(true, 2, true));

    TelegramRouter router;
    RouterInputContext ctx;
    ctx.gatewayId = "MSCB-GW-01";
    ctx.firmwareVersion = "1.0.0-phase1";
    ctx.authorizedAdminChatId = "10001";
    ctx.wifiConnected = true;
    ctx.currentSsid = "OfficeWiFi";
    ctx.currentIp = "192.168.1.50";
    ctx.currentRssi = -54;
    ctx.hasStoredPassword = true;
    ctx.loraSummary = "GPIO Conflict";

    // Unauthorized user blocked
    const auto unauth = router.handleIncoming("99999", "/status", false, ctx);
    TEST_ASSERT_TRUE(unauth.shouldReply);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(RouterActionType::NONE),
                            static_cast<uint8_t>(unauth.action));
    TEST_ASSERT_TRUE(unauth.replyText.find("Unauthorized") != std::string::npos);

    // Wi-Fi menu never exposes actual password
    const auto wifiMenu = router.handleIncoming("10001", "/wifi", false, ctx);
    TEST_ASSERT_TRUE(wifiMenu.shouldReply);
    TEST_ASSERT_TRUE(wifiMenu.replyText.find("<configured>") != std::string::npos);

    // Interactive SSID + Password update flow
    const auto step0 = router.handleIncoming("10001", "cmd:wifi_both", true, ctx);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(AdminInputState::AWAITING_BOTH_SSID),
                            static_cast<uint8_t>(router.inputState()));
    const auto step1 = router.handleIncoming("10001", "NewStreetAP", false, ctx);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(AdminInputState::AWAITING_BOTH_PASS),
                            static_cast<uint8_t>(router.inputState()));
    const auto step2 = router.handleIncoming("10001", "TopSecret99", false, ctx);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(RouterActionType::UPDATE_WIFI),
                            static_cast<uint8_t>(step2.action));
    TEST_ASSERT_EQUAL_STRING("NewStreetAP", step2.newWifiSsid.c_str());
    TEST_ASSERT_EQUAL_STRING("TopSecret99", step2.newWifiPassword.c_str());
    // Password must NOT be echoed back in Telegram reply
    TEST_ASSERT_TRUE(step2.replyText.find("TopSecret99") == std::string::npos);

    // Direct /set_ssid preserves existing password flag
    const auto directSsid = router.handleIncoming("10001", "/set_ssid DirectAP", false, ctx);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(RouterActionType::UPDATE_WIFI),
                            static_cast<uint8_t>(directSsid.action));
    TEST_ASSERT_TRUE(directSsid.keepExistingPassword);
    TEST_ASSERT_EQUAL_STRING("DirectAP", directSsid.newWifiSsid.c_str());
}

int main(int argc, char** argv) {
    UNITY_BEGIN();
    RUN_TEST(test_fixed_lora_parameters);
    RUN_TEST(test_supplied_gateway_pins_preserved_and_conflicts_detected);
    RUN_TEST(test_credential_validation_and_redaction);
    RUN_TEST(test_telegram_paginator_enforces_limits_and_navigation);
    RUN_TEST(test_telegram_router_auth_wifi_and_online_tracker);
    return UNITY_END();
}
