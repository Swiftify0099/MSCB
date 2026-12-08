#pragma once

/**
 * @file gateway_app.h
 * @brief Top-level Gateway application coordinator (Core 1 non-blocking loop).
 */

#include <stdint.h>
#include <string>

#include "ota_boot_validator.h"
#include "gateway_reliability.h"

#if !defined(MSCB_NATIVE_TEST)
#include "app_config.h"
#include "config_store.h"
#include "gateway_mesh.h"
#include "gateway_ota.h"
#include "lora_radio.h"
#include "nonce_manager.h"
#include "pole_registry_store.h"
#include "telegram_service.h"
#include "wifi_manager.h"
#endif

namespace mscb {

struct GatewayLoopHooks {
    void (*pollSerial)(void* ctx) = nullptr;
    void (*evaluateBootValidation)(void* ctx) = nullptr;
    void (*onBootHalted)(ota::OtaBootState state, const std::string& reason, void* ctx) = nullptr;
    void (*runNormalServices)(void* ctx) = nullptr;
    void* ctx = nullptr;
};

/**
 * @brief Authoritative Gateway main loop ordering:
 *  1. Poll and process safe Serial diagnostics/provisioning first.
 *  2. Evaluate OTA boot validation.
 *  3. Halt Wi-Fi, Telegram, command dispatch, and LoRa mesh whenever local boot
 *     validation is incomplete or fatally halted (LOCAL_HEALTH_FAILED / ROLLBACK_FAILED / ROLLBACK_REQUESTED).
 *  4. Run normal Gateway services only when local boot validation passes.
 */
inline bool executeGatewayLoopIteration(const ota::OtaBootValidator& validator,
                                        const GatewayLoopHooks& hooks) {
    if (hooks.pollSerial) {
        hooks.pollSerial(hooks.ctx);
    }
    if (hooks.evaluateBootValidation) {
        hooks.evaluateBootValidation(hooks.ctx);
    }
    const ota::OtaBootState st = validator.state();
    if (!validator.isLocalValidationComplete() ||
        st == ota::OtaBootState::LOCAL_HEALTH_FAILED ||
        st == ota::OtaBootState::ROLLBACK_FAILED ||
        st == ota::OtaBootState::ROLLBACK_REQUESTED) {
        if (hooks.onBootHalted) {
            hooks.onBootHalted(st, validator.failureReason(), hooks.ctx);
        }
        return false;
    }
    if (hooks.runNormalServices) {
        hooks.runNormalServices(hooks.ctx);
    }
    return true;
}

#if !defined(MSCB_NATIVE_TEST)

class GatewayApp {
public:
    GatewayApp();

    void begin();
    void loop();

private:
    security::Esp32NonceStore gwNonceStore_{"mscb_gw_nonce"};
    Esp32CommandIdStore gwCmdIdStore_{config::kNvsNamespace, "cmd_id_wm"};
    ConfigStore configStore_;
    WifiManager wifiManager_;
    LoraRadio loraRadio_;
    PoleRegistryStore poleRegistry_;
    GatewayOtaManager otaManager_;
    GatewayMesh gatewayMesh_;
    TelegramService telegramService_;

    uint32_t lastHeartbeatMs_ = 0;
    uint32_t lastLoraRetryMs_ = 0;
    uint32_t maxLoopDurationUs_ = 0;
    bool     configStoreOk_ = false;
    bool     poleRegistryOk_ = false;
    bool     telegramServiceOk_ = false;
    bool     bootFailureLogged_ = false;
    bool     normalLoopActive_  = false;
    ResetReasonCode bootResetReason_ = ResetReasonCode::UNKNOWN;

    void evaluateGatewayBootValidation();
    void processPendingTelegramActions();
    void runNormalLoopServices(uint32_t startUs);
    GatewayRuntimeDiagSnapshot buildDiagSnapshot() const;
};

#endif // !MSCB_NATIVE_TEST

} // namespace mscb
