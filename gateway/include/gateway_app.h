#pragma once

/**
 * @file gateway_app.h
 * @brief Top-level Gateway application coordinator (Core 1 non-blocking loop).
 */

#include <stdint.h>

#include "config_store.h"
#include "gateway_mesh.h"
#include "gateway_ota.h"
#include "lora_radio.h"
#include "nonce_manager.h"
#include "pole_registry_store.h"
#include "telegram_service.h"
#include "wifi_manager.h"

namespace mscb {

class GatewayApp {
public:
    GatewayApp();

    void begin();
    void loop();

private:
    security::Esp32NonceStore gwNonceStore_{"mscb_gw_nonce"};
    ConfigStore configStore_;
    WifiManager wifiManager_;
    LoraRadio loraRadio_;
    PoleRegistryStore poleRegistry_;
    GatewayOtaManager otaManager_;
    GatewayMesh gatewayMesh_;
    TelegramService telegramService_;

    uint32_t lastHeartbeatMs_ = 0;
    uint32_t maxLoopDurationUs_ = 0;
    bool     configStoreOk_ = false;
    bool     poleRegistryOk_ = false;
    bool     telegramServiceOk_ = false;
    bool     bootFailureLogged_ = false;

    void evaluateGatewayBootValidation();
    void processPendingTelegramActions();
};

} // namespace mscb
