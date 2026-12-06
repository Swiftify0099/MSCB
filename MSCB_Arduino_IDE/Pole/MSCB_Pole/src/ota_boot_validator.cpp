#include "ota_boot_validator.h"

#if !defined(MSCB_NATIVE_TEST)
#include <esp_app_desc.h>
#include <esp_ota_ops.h>
#endif

namespace mscb {
namespace ota {

bool OtaLocalHealthChecks::allRequiredPassed() const {
    if (fatalInitError) {
        return false;
    }
    if (!runningPartitionValid || !appDescReadable || !sessionMatchesTarget) {
        return false;
    }
    if (!nvsAccessible || !identityValid || !configValid) {
        return false;
    }
    if (securityRequired && (!meshKeyLoaded || !nonceManagerReady)) {
        return false;
    }
    if (radioRequired && !radioInitialized) {
        return false;
    }
    if (!storageHealthy || !meshInitialized || !servicesInitialized) {
        return false;
    }
    return true;
}

std::string OtaLocalHealthChecks::describeFailure() const {
    if (fatalInitError && !fatalReason.empty()) {
        return fatalReason;
    }
    if (!runningPartitionValid) return "Invalid running OTA partition";
    if (!appDescReadable) return "Firmware app descriptor unreadable";
    if (!sessionMatchesTarget) return "Running partition does not match pending OTA session";
    if (!nvsAccessible) return "NVS namespace inaccessible";
    if (!identityValid) return "Persistent device identity invalid";
    if (!configValid) return "Critical configuration invalid";
    if (securityRequired && !meshKeyLoaded) return "AES-128 mesh key missing or rejected";
    if (securityRequired && !nonceManagerReady) return "NonceManager state missing, corrupt, or failed";
    if (radioRequired && !radioInitialized) return "LoRa radio initialization failed";
    if (!storageHealthy) return "Local storage (LittleFS) failed";
    if (!meshInitialized) return "Mesh/protocol components not operational";
    if (!servicesInitialized) return "Core system services not operational";
    if (fatalInitError) return "Fatal boot initialization error";
    return "";
}

#if !defined(MSCB_NATIVE_TEST)
namespace {
OtaPartitionImageState mapEspOtaState(esp_ota_img_states_t st) {
    switch (st) {
        case ESP_OTA_IMG_NEW:            return OtaPartitionImageState::NEW;
        case ESP_OTA_IMG_PENDING_VERIFY: return OtaPartitionImageState::PENDING_VERIFY;
        case ESP_OTA_IMG_VALID:          return OtaPartitionImageState::VALID;
        case ESP_OTA_IMG_INVALID:        return OtaPartitionImageState::INVALID;
        case ESP_OTA_IMG_ABORTED:        return OtaPartitionImageState::ABORTED;
        case ESP_OTA_IMG_UNDEFINED:      return OtaPartitionImageState::UNDEFINED;
        default:                         return OtaPartitionImageState::UNKNOWN;
    }
}
} // namespace

bool Esp32OtaBootPlatform::getRunningPartitionInfo(OtaRunningPartitionInfo& outInfo) const {
    outInfo = OtaRunningPartitionInfo{};
    const esp_partition_t* running = esp_ota_get_running_partition();
    if (!running) {
        return false;
    }
    outInfo.valid   = true;
    outInfo.address = running->address;
    outInfo.subtype = static_cast<uint8_t>(running->subtype);
    outInfo.label   = running->label;

    esp_app_desc_t desc{};
    if (esp_ota_get_partition_description(running, &desc) == ESP_OK) {
        outInfo.appDescReadable = true;
        outInfo.appVersion      = desc.version;
    }
    return true;
}

OtaPartitionImageState Esp32OtaBootPlatform::getRunningPartitionState() const {
    const esp_partition_t* running = esp_ota_get_running_partition();
    if (!running) {
        return OtaPartitionImageState::UNKNOWN;
    }
    esp_ota_img_states_t rawState = ESP_OTA_IMG_UNDEFINED;
    const esp_err_t err = esp_ota_get_state_partition(running, &rawState);
    if (err == ESP_ERR_NOT_FOUND) {
        return OtaPartitionImageState::NOT_FOUND;
    }
    if (err != ESP_OK) {
        return OtaPartitionImageState::UNKNOWN;
    }
    return mapEspOtaState(rawState);
}

uint32_t Esp32OtaBootPlatform::getLastInvalidPartitionAddress() const {
    const esp_partition_t* lastInv = esp_ota_get_last_invalid_partition();
    return lastInv ? lastInv->address : 0;
}

bool Esp32OtaBootPlatform::isRollbackPossible() const {
    return esp_ota_check_rollback_is_possible();
}

bool Esp32OtaBootPlatform::markAppValidCancelRollback(int32_t& outErrCode) {
    const esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    outErrCode = static_cast<int32_t>(err);
    if (err != ESP_OK) {
        return false;
    }
    const esp_partition_t* running = esp_ota_get_running_partition();
    if (!running) {
        outErrCode = static_cast<int32_t>(ESP_FAIL);
        return false;
    }
    esp_ota_img_states_t postState = ESP_OTA_IMG_UNDEFINED;
    const esp_err_t stErr = esp_ota_get_state_partition(running, &postState);
    if (stErr == ESP_OK && postState == ESP_OTA_IMG_PENDING_VERIFY) {
        outErrCode = static_cast<int32_t>(ESP_ERR_INVALID_STATE);
        return false;
    }
    return true;
}

bool Esp32OtaBootPlatform::markAppInvalidRollbackAndReboot(int32_t& outErrCode) {
    if (!esp_ota_check_rollback_is_possible()) {
        outErrCode = static_cast<int32_t>(ESP_ERR_OTA_ROLLBACK_FAILED);
        return false;
    }
    const esp_err_t err = esp_ota_mark_app_invalid_rollback_and_reboot();
    // Only returns on failure; on success ESP-IDF restarts the chip immediately.
    outErrCode = static_cast<int32_t>(err);
    return false;
}
#endif

OtaBootValidator::OtaBootValidator(IOtaBootPlatform* platform, OtaBootValidatorConfig cfg)
    : platform_(platform), cfg_(cfg) {}

OtaBootState OtaBootValidator::begin(uint32_t nowMs,
                                     uint32_t pendingSessionId,
                                     uint32_t expectedTargetPartitionAddr,
                                     uint32_t priorRolledBackSessionId) {
    validationStartMs_       = nowMs;
    pendingConfirmSessionId_ = pendingSessionId;
    expectedTargetPartAddr_  = expectedTargetPartitionAddr;
    rolledBackSessionId_     = priorRolledBackSessionId;
    markValidCalls_          = 0;
    rollbackCalls_           = 0;
    lastApiError_            = 0;
    failureReason_.clear();
    runningInfo_             = OtaRunningPartitionInfo{};
    initialImageState_       = OtaPartitionImageState::UNKNOWN;

    if (platform_) {
        platform_->getRunningPartitionInfo(runningInfo_);
        initialImageState_ = platform_->getRunningPartitionState();
    }

    // Genuine trial boot: bootloader transitioned ESP_OTA_IMG_NEW -> ESP_OTA_IMG_PENDING_VERIFY
    if (initialImageState_ == OtaPartitionImageState::PENDING_VERIFY) {
        state_ = OtaBootState::TRIAL_BOOT_FIRST_BOOT;
        return state_;
    }

    // Not in PENDING_VERIFY: check if an earlier OTA attempt rolled back to this valid image.
    if (priorRolledBackSessionId != 0) {
        pendingConfirmSessionId_ = 0;
        rolledBackSessionId_     = priorRolledBackSessionId;
        state_                   = OtaBootState::ROLLED_BACK_RECOVERY;
        return state_;
    }

    if (pendingSessionId != 0) {
        const uint32_t lastInvalidAddr = platform_ ? platform_->getLastInvalidPartitionAddress() : 0;
        const bool targetMismatch =
            (expectedTargetPartitionAddr != 0 && runningInfo_.valid &&
             runningInfo_.address != expectedTargetPartitionAddr);
        const bool legacyInvalidSlot =
            (expectedTargetPartitionAddr == 0 && lastInvalidAddr != 0);

        if (targetMismatch || legacyInvalidSlot) {
            pendingConfirmSessionId_ = 0;
            rolledBackSessionId_     = pendingSessionId;
            state_                   = OtaBootState::ROLLED_BACK_RECOVERY;
            return state_;
        }

        // Already marked valid earlier, rebooted before Gateway ACK arrived
        state_ = OtaBootState::GW_CONFIRM_PENDING;
        return state_;
    }

    state_ = OtaBootState::NORMAL_VALID_BOOT;
    return state_;
}

void OtaBootValidator::enterPendingVerification() {
    if (state_ == OtaBootState::TRIAL_BOOT_FIRST_BOOT) {
        state_ = OtaBootState::PENDING_VERIFICATION;
    }
}

OtaBootState OtaBootValidator::evaluate(const OtaLocalHealthChecks& checks, uint32_t nowMs) {
    if (state_ == OtaBootState::TRIAL_BOOT_FIRST_BOOT) {
        state_ = OtaBootState::PENDING_VERIFICATION;
    }
    if (state_ != OtaBootState::PENDING_VERIFICATION &&
        state_ != OtaBootState::LOCAL_HEALTH_RUNNING) {
        return state_;
    }

    state_ = OtaBootState::LOCAL_HEALTH_RUNNING;

    OtaLocalHealthChecks effective = checks;
    if (pendingConfirmSessionId_ != 0 && expectedTargetPartAddr_ != 0 &&
        runningInfo_.valid && runningInfo_.address != expectedTargetPartAddr_) {
        effective.sessionMatchesTarget = false;
    }

    if (effective.fatalInitError) {
        failureReason_ = effective.describeFailure();
        state_ = OtaBootState::LOCAL_HEALTH_FAILED;
        executeRollback();
        return state_;
    }

    if (effective.allRequiredPassed()) {
        state_ = OtaBootState::LOCAL_HEALTH_PASSED;

        if (!platform_) {
            failureReason_ = "OTA boot platform unavailable";
            state_ = OtaBootState::LOCAL_HEALTH_FAILED;
            executeRollback();
            return state_;
        }

        ++markValidCalls_;
        int32_t apiErr = 0;
        if (!platform_->markAppValidCancelRollback(apiErr)) {
            lastApiError_  = apiErr;
            failureReason_ = "esp_ota_mark_app_valid_cancel_rollback failed";
            state_ = OtaBootState::LOCAL_HEALTH_FAILED;
            executeRollback();
            return state_;
        }

        state_ = OtaBootState::APP_MARKED_VALID;
        if (pendingConfirmSessionId_ != 0) {
            state_ = OtaBootState::GW_CONFIRM_PENDING;
        }
        return state_;
    }

    // Bounded timeout for trial boot health checks
    if ((nowMs - validationStartMs_) >= cfg_.healthCheckTimeoutMs) {
        failureReason_ = effective.describeFailure();
        if (failureReason_.empty()) {
            failureReason_ = "Local boot health validation timed out";
        }
        state_ = OtaBootState::LOCAL_HEALTH_FAILED;
        executeRollback();
        return state_;
    }

    return state_;
}

void OtaBootValidator::executeRollback() {
    // Safety guard: never roll back an image that wasn't in PENDING_VERIFY
    if (initialImageState_ != OtaPartitionImageState::PENDING_VERIFY) {
        state_ = OtaBootState::ROLLBACK_FAILED;
        return;
    }
    if (!platform_ || !platform_->isRollbackPossible()) {
        lastApiError_ = -1;
        if (failureReason_.empty()) {
            failureReason_ = "Rollback not possible (no valid passive OTA partition)";
        } else {
            failureReason_ += "; rollback not possible (no valid passive OTA partition)";
        }
        state_ = OtaBootState::ROLLBACK_FAILED;
        return;
    }

    state_ = OtaBootState::ROLLBACK_REQUESTED;
    ++rollbackCalls_;
    if (preRollbackCb_ && pendingConfirmSessionId_ != 0) {
        preRollbackCb_(pendingConfirmSessionId_, preRollbackCtx_);
    }
    int32_t apiErr = 0;
    if (!platform_->markAppInvalidRollbackAndReboot(apiErr)) {
        lastApiError_ = apiErr;
        if (failureReason_.empty()) {
            failureReason_ = "esp_ota_mark_app_invalid_rollback_and_reboot failed";
        } else {
            failureReason_ += "; rollback API failed";
        }
        state_ = OtaBootState::ROLLBACK_FAILED;
    }
}

void OtaBootValidator::onGatewayVerifyAcked(uint32_t sessionId) {
    if (sessionId != 0 &&
        (pendingConfirmSessionId_ == 0 || pendingConfirmSessionId_ == sessionId) &&
        (state_ == OtaBootState::GW_CONFIRM_PENDING || state_ == OtaBootState::APP_MARKED_VALID)) {
        pendingConfirmSessionId_ = 0;
        state_ = OtaBootState::GW_CONFIRM_ACKNOWLEDGED;
    }
}

void OtaBootValidator::clearRolledBackSession() {
    rolledBackSessionId_ = 0;
}

bool OtaBootValidator::isLocalValidationComplete() const {
    return state_ == OtaBootState::NORMAL_VALID_BOOT ||
           state_ == OtaBootState::APP_MARKED_VALID ||
           state_ == OtaBootState::GW_CONFIRM_PENDING ||
           state_ == OtaBootState::GW_CONFIRM_ACKNOWLEDGED ||
           state_ == OtaBootState::ROLLED_BACK_RECOVERY;
}

bool OtaBootValidator::isAppValidForMessaging() const {
    return state_ == OtaBootState::NORMAL_VALID_BOOT ||
           state_ == OtaBootState::APP_MARKED_VALID ||
           state_ == OtaBootState::GW_CONFIRM_PENDING ||
           state_ == OtaBootState::GW_CONFIRM_ACKNOWLEDGED;
}

bool OtaBootValidator::canSendInstalledVerified() const {
    return (state_ == OtaBootState::APP_MARKED_VALID ||
            state_ == OtaBootState::GW_CONFIRM_PENDING) &&
           pendingConfirmSessionId_ != 0;
}

const char* OtaBootValidator::stateToString(OtaBootState st) {
    switch (st) {
        case OtaBootState::UNINITIALIZED:           return "UNINITIALIZED";
        case OtaBootState::NORMAL_VALID_BOOT:       return "NORMAL_VALID_BOOT";
        case OtaBootState::TRIAL_BOOT_FIRST_BOOT:   return "TRIAL_BOOT_FIRST_BOOT";
        case OtaBootState::PENDING_VERIFICATION:    return "PENDING_VERIFICATION";
        case OtaBootState::LOCAL_HEALTH_RUNNING:    return "LOCAL_HEALTH_RUNNING";
        case OtaBootState::LOCAL_HEALTH_PASSED:     return "LOCAL_HEALTH_PASSED";
        case OtaBootState::APP_MARKED_VALID:        return "APP_MARKED_VALID";
        case OtaBootState::LOCAL_HEALTH_FAILED:     return "LOCAL_HEALTH_FAILED";
        case OtaBootState::ROLLBACK_REQUESTED:      return "ROLLBACK_REQUESTED";
        case OtaBootState::ROLLBACK_FAILED:         return "ROLLBACK_FAILED";
        case OtaBootState::GW_CONFIRM_PENDING:      return "GW_CONFIRM_PENDING";
        case OtaBootState::GW_CONFIRM_ACKNOWLEDGED: return "GW_CONFIRM_ACKNOWLEDGED";
        case OtaBootState::ROLLED_BACK_RECOVERY:    return "ROLLED_BACK_RECOVERY";
        default:                                    return "UNKNOWN";
    }
}

const char* OtaBootValidator::imageStateToString(OtaPartitionImageState st) {
    switch (st) {
        case OtaPartitionImageState::NOT_FOUND:      return "NOT_FOUND";
        case OtaPartitionImageState::UNDEFINED:      return "UNDEFINED";
        case OtaPartitionImageState::NEW:            return "NEW";
        case OtaPartitionImageState::PENDING_VERIFY: return "PENDING_VERIFY";
        case OtaPartitionImageState::VALID:          return "VALID";
        case OtaPartitionImageState::INVALID:        return "INVALID";
        case OtaPartitionImageState::ABORTED:        return "ABORTED";
        case OtaPartitionImageState::UNKNOWN:
        default:                                     return "UNKNOWN";
    }
}

} // namespace ota
} // namespace mscb
