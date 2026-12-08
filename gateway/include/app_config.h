#pragma once

/**
 * @file app_config.h
 * @brief Gateway system configuration constants and non-hardcoded secret hooks.
 */

#include <stddef.h>
#include <stdint.h>

#if !defined(MSCB_NATIVE_TEST) && defined(__has_include)
#if __has_include("secrets.h")
#include "secrets.h"
#endif
#endif

#ifndef MSCB_DEFAULT_WIFI_SSID
#define MSCB_DEFAULT_WIFI_SSID ""
#endif

#ifndef MSCB_DEFAULT_WIFI_PASSWORD
#define MSCB_DEFAULT_WIFI_PASSWORD ""
#endif

#ifndef MSCB_TELEGRAM_BOT_TOKEN
#define MSCB_TELEGRAM_BOT_TOKEN ""
#endif

#ifndef MSCB_TELEGRAM_ADMIN_CHAT_ID
#define MSCB_TELEGRAM_ADMIN_CHAT_ID ""
#endif

#ifndef MSCB_GATEWAY_ID
#define MSCB_GATEWAY_ID ""
#endif

#ifndef MSCB_MESH_AES_KEY_HEX
#define MSCB_MESH_AES_KEY_HEX ""
#endif

#ifndef MSCB_FW_VERSION
#define MSCB_FW_VERSION "5.0.0-phase5"
#endif

#ifndef MSCB_DEFAULT_TZ_OFFSET_SEC
#define MSCB_DEFAULT_TZ_OFFSET_SEC 19800 // +05:30 IST (configurable via Serial SET_TZ)
#endif

namespace mscb {
namespace config {

constexpr char kNvsNamespace[] = "mscb_gw_cfg";

// Timing intervals (non-blocking)
constexpr uint32_t kTelegramPollIntervalMs       = 500;    // ~500 ms polling interval for low latency
constexpr uint32_t kTelegramSocketTimeoutSec     = 3;      // Bounded TLS read timeout
constexpr uint32_t kTelegramVerifyRetryMs        = 3000;   // Retry getMe() if API temporarily unreachable
constexpr uint32_t kWifiConnectTimeoutMs         = 20000;  // Timeout per Wi-Fi connect/update attempt
constexpr uint32_t kWifiReconnectBaseMs          = 5000;   // Base reconnect wait
constexpr uint32_t kWifiReconnectMaxMs           = 30000;  // Max reconnect backoff
constexpr uint32_t kStatusHeartbeatLogMs         = 30000;  // Serial health heartbeat

// Credential validation bounds (IEEE 802.11 / Telegram)
constexpr size_t kMinSsidLen                     = 1;
constexpr size_t kMaxSsidLen                     = 32;
constexpr size_t kMinWpaPassLen                  = 8;
constexpr size_t kMaxWpaPassLen                  = 63;
constexpr size_t kMaxGatewayIdLen                = 32;
constexpr size_t kMaxBotTokenLen                 = 80;
constexpr size_t kMaxChatIdLen                   = 24;

// FreeRTOS task configuration for non-blocking Telegram HTTPS I/O (Core 0)
constexpr uint32_t kTelegramTaskStackBytes       = 12288;
constexpr uint8_t  kTelegramTaskPriority         = 1;
constexpr int      kTelegramTaskCore             = 0;

} // namespace config
} // namespace mscb
