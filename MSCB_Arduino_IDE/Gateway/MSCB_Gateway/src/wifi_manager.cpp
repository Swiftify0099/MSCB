#include "wifi_manager.h"

#include <WiFi.h>
#include "app_config.h"

namespace mscb {

WifiManager::WifiManager(ConfigStore& configStore)
    : configStore_(configStore) {
    mutex_ = xSemaphoreCreateMutex();
}

void WifiManager::begin() {
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(false); // Managed explicitly for deterministic state & notifications
    WiFi.persistent(false);       // NVS managed solely by ConfigStore

    const auto& cfg = configStore_.get();
    if (!cfg.hasWifiCredentials()) {
        WiFi.disconnect(true, true); // Also clear any stale STA credentials in IDF nvs.net80211
        state_ = WifiState::UNCONFIGURED;
        Serial.println("[WiFi] No SSID configured yet (wifi_source=UNSET; NVS & driver STA cache clean). Waiting for provisioning.");
        return;
    }

    backoffMs_ = config::kWifiReconnectBaseMs;
    startConnect(cfg.wifiSsid, cfg.wifiPassword, WifiState::CONNECTING);
}

void WifiManager::startConnect(const std::string& ssid, const std::string& pass, WifiState nextState) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    state_ = nextState;
    stateEnteredMs_ = millis();
    xSemaphoreGive(mutex_);

    WiFi.disconnect(true, false);
    if (pass.empty()) {
        WiFi.begin(ssid.c_str());
    } else {
        WiFi.begin(ssid.c_str(), pass.c_str());
    }

    Serial.printf("[WiFi] Connecting to SSID '%s'...\n", ssid.c_str());
}

void WifiManager::poll() {
    const uint32_t now = millis();
    const wl_status_t wl = WiFi.status();

    if (!configStore_.get().hasWifiCredentials()) {
        if (state_ != WifiState::UNCONFIGURED) {
            WiFi.disconnect(true, true); // Disconnect and clear driver STA cache on CLEAR_WIFI/CLEAR_CONFIG
            xSemaphoreTake(mutex_, portMAX_DELAY);
            state_ = WifiState::UNCONFIGURED;
            hasFallback_ = false;
            fallbackSsid_.clear();
            fallbackPass_.clear();
            pendingSsid_.clear();
            pendingReport_ = WifiUpdateReport{};
            xSemaphoreGive(mutex_);
            Serial.println("[WiFi] Credentials cleared; disconnected and wiped driver STA cache. Waiting for provisioning.");
        }
        return;
    }

    if (state_ == WifiState::UNCONFIGURED) {
        if (configStore_.get().hasWifiCredentials()) {
            const auto& cfg = configStore_.get();
            backoffMs_ = config::kWifiReconnectBaseMs;
            startConnect(cfg.wifiSsid, cfg.wifiPassword, WifiState::CONNECTING);
        }
        return;
    }

    if (state_ == WifiState::CONNECTED) {
        if (wl != WL_CONNECTED) {
            xSemaphoreTake(mutex_, portMAX_DELAY);
            state_ = WifiState::RECONNECT_WAIT;
            stateEnteredMs_ = now;
            ++disconnectCount_;
            xSemaphoreGive(mutex_);
            Serial.printf("[WiFi] Connection lost (wl_status=%s). Reconnecting in %lu ms.\n",
                          wifiStatusToString(wl),
                          static_cast<unsigned long>(backoffMs_));
        }
        return;
    }

    if (state_ == WifiState::CONNECTING || state_ == WifiState::APPLYING_UPDATE) {
        if (wl == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0)) {
            const bool wasUpdate = (state_ == WifiState::APPLYING_UPDATE);

            xSemaphoreTake(mutex_, portMAX_DELAY);
            state_ = WifiState::CONNECTED;
            connectedAtMs_ = now;
            backoffMs_ = config::kWifiReconnectBaseMs;
            ++sessionId_;
            if (wasUpdate) {
                hasFallback_ = false;
                fallbackSsid_.clear();
                fallbackPass_.clear();
                pendingReport_.hasReport = true;
                pendingReport_.success = true;
                pendingReport_.targetSsid = configStore_.get().wifiSsid;
                pendingReport_.ip = WiFi.localIP().toString().c_str();
                pendingReport_.rssi = WiFi.RSSI();
                pendingReport_.message = "Wi-Fi credentials updated, saved persistently, and connected.";
            }
            xSemaphoreGive(mutex_);

            Serial.printf("[WiFi] Connected! SSID='%s' IP=%s RSSI=%d dBm (session=%lu)\n",
                          configStore_.get().wifiSsid.c_str(),
                          WiFi.localIP().toString().c_str(),
                          WiFi.RSSI(),
                          static_cast<unsigned long>(sessionId_));
            // Trigger SNTP synchronization when Wi-Fi connects (UTC epoch; TZ offset applied for schedules)
            configTime(0, 0, "pool.ntp.org", "time.nist.gov");
            return;
        }

        if (now - stateEnteredMs_ >= config::kWifiConnectTimeoutMs) {
            if (state_ == WifiState::APPLYING_UPDATE) {
                const std::string failedSsid = pendingSsid_;
                const char* reason = wifiStatusToString(wl);
                Serial.printf("[WiFi] Update failed for SSID '%s' (reason=%s).\n",
                              failedSsid.c_str(), reason);

                if (hasFallback_) {
                    // Restore previous working credentials so the Gateway remains reachable
                    // to report the actual failure over Telegram.
                    configStore_.saveWifiCredentials(fallbackSsid_, fallbackPass_);
                    xSemaphoreTake(mutex_, portMAX_DELAY);
                    pendingReport_.hasReport = true;
                    pendingReport_.success = false;
                    pendingReport_.targetSsid = failedSsid;
                    pendingReport_.ip.clear();
                    pendingReport_.rssi = 0;
                    pendingReport_.message =
                        std::string("Failed to connect to updated SSID '") + failedSsid +
                        "' (" + reason + "). Reverted to previous working Wi-Fi.";
                    hasFallback_ = false;
                    xSemaphoreGive(mutex_);

                    startConnect(fallbackSsid_, fallbackPass_, WifiState::CONNECTING);
                    return;
                }
            }

            xSemaphoreTake(mutex_, portMAX_DELAY);
            state_ = WifiState::RECONNECT_WAIT;
            stateEnteredMs_ = now;
            xSemaphoreGive(mutex_);
            Serial.printf("[WiFi] Connect timeout (%s). Retrying in %lu ms.\n",
                          wifiStatusToString(wl),
                          static_cast<unsigned long>(backoffMs_));
        }
        return;
    }

    if (state_ == WifiState::RECONNECT_WAIT) {
        if (now - stateEnteredMs_ >= backoffMs_) {
            backoffMs_ = min(backoffMs_ * 2, config::kWifiReconnectMaxMs);
            const auto& cfg = configStore_.get();
            if (cfg.hasWifiCredentials()) {
                startConnect(cfg.wifiSsid, cfg.wifiPassword, WifiState::CONNECTING);
            } else {
                xSemaphoreTake(mutex_, portMAX_DELAY);
                state_ = WifiState::UNCONFIGURED;
                xSemaphoreGive(mutex_);
            }
        }
    }
}

bool WifiManager::requestCredentialUpdate(const std::string& newSsid,
                                          const std::string& newPassword,
                                          std::string& outError) {
    const auto vSsid = validateWifiSsid(newSsid);
    if (!vSsid.ok) {
        outError = vSsid.error;
        return false;
    }
    const auto vPass = validateWifiPassword(newPassword);
    if (!vPass.ok) {
        outError = vPass.error;
        return false;
    }

    const auto prev = configStore_.get();
    if (!configStore_.saveWifiCredentials(newSsid, newPassword)) {
        outError = "Failed to persist new Wi-Fi credentials to NVS.";
        return false;
    }

    xSemaphoreTake(mutex_, portMAX_DELAY);
    if (state_ == WifiState::CONNECTED && prev.hasWifiCredentials()) {
        hasFallback_ = true;
        fallbackSsid_ = prev.wifiSsid;
        fallbackPass_ = prev.wifiPassword;
    } else {
        hasFallback_ = false;
    }
    pendingSsid_ = newSsid;
    pendingReport_ = WifiUpdateReport{};
    xSemaphoreGive(mutex_);

    backoffMs_ = config::kWifiReconnectBaseMs;
    startConnect(newSsid, newPassword, WifiState::APPLYING_UPDATE);
    return true;
}

void WifiManager::requestReconnect() {
    const auto& cfg = configStore_.get();
    if (!cfg.hasWifiCredentials()) {
        return;
    }
    backoffMs_ = config::kWifiReconnectBaseMs;
    startConnect(cfg.wifiSsid, cfg.wifiPassword, WifiState::CONNECTING);
}

WifiSnapshot WifiManager::getSnapshot() const {
    WifiSnapshot snap;
    xSemaphoreTake(mutex_, portMAX_DELAY);
    snap.state = state_;
    snap.connected = (state_ == WifiState::CONNECTED) && (WiFi.status() == WL_CONNECTED);
    snap.ssid = configStore_.get().wifiSsid;
    snap.sessionId = sessionId_;
    snap.disconnectCount = disconnectCount_;
    if (snap.connected) {
        snap.ip = WiFi.localIP().toString().c_str();
        snap.rssi = WiFi.RSSI();
        snap.uptimeSec = (millis() - connectedAtMs_) / 1000UL;
    }
    xSemaphoreGive(mutex_);
    return snap;
}

bool WifiManager::consumeUpdateReport(WifiUpdateReport& outReport) {
    bool had = false;
    xSemaphoreTake(mutex_, portMAX_DELAY);
    if (pendingReport_.hasReport && state_ == WifiState::CONNECTED) {
        outReport = pendingReport_;
        pendingReport_ = WifiUpdateReport{};
        had = true;
    }
    xSemaphoreGive(mutex_);
    return had;
}

const char* WifiManager::wifiStatusToString(int wlStatus) const {
    switch (wlStatus) {
        case WL_IDLE_STATUS:     return "IDLE";
        case WL_NO_SSID_AVAIL:   return "SSID_NOT_FOUND";
        case WL_SCAN_COMPLETED:  return "SCAN_COMPLETED";
        case WL_CONNECTED:       return "CONNECTED";
        case WL_CONNECT_FAILED:  return "AUTH_OR_CONNECT_FAILED";
        case WL_CONNECTION_LOST: return "CONNECTION_LOST";
        case WL_DISCONNECTED:    return "DISCONNECTED";
        default:                 return "UNKNOWN";
    }
}

} // namespace mscb
