#pragma once

/**
 * @file wifi_manager.h
 * @brief Non-blocking ESP32-S3 Wi-Fi connection manager with persistent credential
 *        updates, automatic reconnection backoff, and safe fallback reporting.
 */

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <stdint.h>
#include <string>

#include "config_store.h"

namespace mscb {

enum class WifiState : uint8_t {
    UNCONFIGURED = 0,
    CONNECTING,
    CONNECTED,
    RECONNECT_WAIT,
    APPLYING_UPDATE
};

struct WifiSnapshot {
    WifiState state = WifiState::UNCONFIGURED;
    bool connected = false;
    std::string ssid;
    std::string ip;
    int32_t rssi = 0;
    uint32_t sessionId = 0;
    uint32_t disconnectCount = 0;
    uint32_t uptimeSec = 0;
};

struct WifiUpdateReport {
    bool hasReport = false;
    bool success = false;
    std::string targetSsid;
    std::string ip;
    int32_t rssi = 0;
    std::string message;
};

class WifiManager {
public:
    explicit WifiManager(ConfigStore& configStore);

    void begin();
    void poll();

    // Initiates a non-blocking credential update initiated via Telegram.
    // Validates, persists to NVS, and reconnects using updated credentials.
    bool requestCredentialUpdate(const std::string& newSsid,
                                 const std::string& newPassword,
                                 std::string& outError);

    void requestReconnect();

    WifiSnapshot getSnapshot() const;
    bool consumeUpdateReport(WifiUpdateReport& outReport);

private:
    ConfigStore& configStore_;
    mutable SemaphoreHandle_t mutex_ = nullptr;

    WifiState state_ = WifiState::UNCONFIGURED;
    uint32_t stateEnteredMs_ = 0;
    uint32_t connectedAtMs_ = 0;
    uint32_t backoffMs_ = 0;
    uint32_t sessionId_ = 0;
    uint32_t disconnectCount_ = 0;

    // Credential update state
    bool hasFallback_ = false;
    std::string fallbackSsid_;
    std::string fallbackPass_;
    std::string pendingSsid_;
    WifiUpdateReport pendingReport_{};

    void startConnect(const std::string& ssid, const std::string& pass, WifiState nextState);
    const char* wifiStatusToString(int wlStatus) const;
};

} // namespace mscb
