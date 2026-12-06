#pragma once

/**
 * @file ota_boot_validator.h
 * @brief Testable OTA trial-boot state machine, local health validation,
 *        rollback decision engine, and ESP-IDF OTA platform abstraction.
 *
 * Separates local firmware health validation (NVS, config, NonceManager/crypto,
 * radio, mesh/protocol, partition/session consistency) from external Gateway
 * connectivity / OTA_VERIFY_ACK confirmation.
 */

#include <stdint.h>
#include <string>

namespace mscb {
namespace ota {

enum class OtaBootState : uint8_t {
    UNINITIALIZED = 0,
    NORMAL_VALID_BOOT,
    TRIAL_BOOT_FIRST_BOOT,
    PENDING_VERIFICATION,
    LOCAL_HEALTH_RUNNING,
    LOCAL_HEALTH_PASSED,
    APP_MARKED_VALID,
    LOCAL_HEALTH_FAILED,
    ROLLBACK_REQUESTED,
    ROLLBACK_FAILED,
    GW_CONFIRM_PENDING,
    GW_CONFIRM_ACKNOWLEDGED,
    ROLLED_BACK_RECOVERY
};

enum class OtaPartitionImageState : uint8_t {
    UNKNOWN = 0,
    NOT_FOUND,       // ESP_ERR_NOT_FOUND (e.g. initial UART flash, no otadata record yet)
    UNDEFINED,       // ESP_OTA_IMG_UNDEFINED
    NEW,             // ESP_OTA_IMG_NEW
    PENDING_VERIFY,  // ESP_OTA_IMG_PENDING_VERIFY (trial boot)
    VALID,           // ESP_OTA_IMG_VALID
    INVALID,         // ESP_OTA_IMG_INVALID
    ABORTED          // ESP_OTA_IMG_ABORTED
};

struct OtaRunningPartitionInfo {
    bool        valid           = false;
    uint32_t    address         = 0;
    uint8_t     subtype         = 0;
    std::string label;
    bool        appDescReadable = false;
    std::string appVersion;
};

struct OtaLocalHealthChecks {
    // A. Firmware and partition
    bool runningPartitionValid = false;
    bool appDescReadable       = false;
    bool sessionMatchesTarget  = true;

    // B. NVS and configuration
    bool nvsAccessible         = false;
    bool identityValid         = false;
    bool configValid           = false;

    // C. Cryptographic security
    bool securityRequired      = true;
    bool meshKeyLoaded         = false;
    bool nonceManagerReady     = false;

    // D. Radio / Storage
    bool radioRequired         = true;
    bool radioInitialized      = false;
    bool storageHealthy        = true;

    // E. Mesh and protocol
    bool meshInitialized       = false;
    bool servicesInitialized   = true;

    // Immediate fatal error or completed-init failure flag
    bool        fatalInitError = false;
    std::string fatalReason;

    bool allRequiredPassed() const;
    std::string describeFailure() const;
};

struct OtaBootValidatorConfig {
    uint32_t healthCheckTimeoutMs = 10000;
};

class IOtaBootPlatform {
public:
    virtual ~IOtaBootPlatform() = default;
    virtual bool getRunningPartitionInfo(OtaRunningPartitionInfo& outInfo) const = 0;
    virtual OtaPartitionImageState getRunningPartitionState() const = 0;
    virtual uint32_t getLastInvalidPartitionAddress() const = 0;
    virtual bool isRollbackPossible() const = 0;
    virtual bool markAppValidCancelRollback(int32_t& outErrCode) = 0;
    virtual bool markAppInvalidRollbackAndReboot(int32_t& outErrCode) = 0;
};

#if !defined(MSCB_NATIVE_TEST)
class Esp32OtaBootPlatform final : public IOtaBootPlatform {
public:
    bool getRunningPartitionInfo(OtaRunningPartitionInfo& outInfo) const override;
    OtaPartitionImageState getRunningPartitionState() const override;
    uint32_t getLastInvalidPartitionAddress() const override;
    bool isRollbackPossible() const override;
    bool markAppValidCancelRollback(int32_t& outErrCode) override;
    bool markAppInvalidRollbackAndReboot(int32_t& outErrCode) override;
};
#endif

class OtaBootValidator {
public:
    using PreRollbackCallback = void (*)(uint32_t sessionId, void* ctx);

    explicit OtaBootValidator(IOtaBootPlatform* platform = nullptr,
                              OtaBootValidatorConfig cfg = OtaBootValidatorConfig{});

    void setPlatform(IOtaBootPlatform* platform) { platform_ = platform; }
    void setConfig(const OtaBootValidatorConfig& cfg) { cfg_ = cfg; }
    void setPreRollbackCallback(PreRollbackCallback cb, void* ctx) {
        preRollbackCb_ = cb;
        preRollbackCtx_ = ctx;
    }

    // Inspects partition & session state at startup. Never calls mark-valid on normal boot.
    OtaBootState begin(uint32_t nowMs,
                       uint32_t pendingSessionId,
                       uint32_t expectedTargetPartitionAddr,
                       uint32_t priorRolledBackSessionId = 0);

    // Explicit transition from TRIAL_BOOT_FIRST_BOOT -> PENDING_VERIFICATION.
    void enterPendingVerification();

    // Runs / progresses local health checks during trial boot; enforces bounded timeout,
    // marks valid only after all checks pass, or requests rollback on failure.
    OtaBootState evaluate(const OtaLocalHealthChecks& checks, uint32_t nowMs);

    // Notified when Gateway OTA_VERIFY_ACK is authenticated and ota_psess is cleared.
    void onGatewayVerifyAcked(uint32_t sessionId);

    // Notified when ROLLBACK_DETECTED notice has been dispatched/completed.
    void clearRolledBackSession();

    OtaBootState state() const { return state_; }
    OtaPartitionImageState initialImageState() const { return initialImageState_; }
    const OtaRunningPartitionInfo& runningPartition() const { return runningInfo_; }

    bool isTrialBoot() const { return initialImageState_ == OtaPartitionImageState::PENDING_VERIFY; }
    bool isLocalValidationComplete() const;
    bool isAppValidForMessaging() const;
    bool canSendInstalledVerified() const;
    bool isRolledBackRecovery() const { return state_ == OtaBootState::ROLLED_BACK_RECOVERY; }

    uint32_t pendingConfirmSessionId() const { return pendingConfirmSessionId_; }
    uint32_t rolledBackSessionId() const { return rolledBackSessionId_; }
    uint32_t markValidCallCount() const { return markValidCalls_; }
    uint32_t rollbackCallCount() const { return rollbackCalls_; }
    int32_t  lastApiError() const { return lastApiError_; }
    const std::string& failureReason() const { return failureReason_; }

    static const char* stateToString(OtaBootState st);
    static const char* imageStateToString(OtaPartitionImageState st);

private:
    IOtaBootPlatform*       platform_ = nullptr;
    OtaBootValidatorConfig  cfg_{};
    OtaBootState            state_ = OtaBootState::UNINITIALIZED;
    OtaPartitionImageState  initialImageState_ = OtaPartitionImageState::UNKNOWN;
    OtaRunningPartitionInfo runningInfo_{};

    uint32_t validationStartMs_       = 0;
    uint32_t pendingConfirmSessionId_ = 0;
    uint32_t expectedTargetPartAddr_  = 0;
    uint32_t rolledBackSessionId_     = 0;
    uint32_t markValidCalls_          = 0;
    uint32_t rollbackCalls_           = 0;
    int32_t  lastApiError_            = 0;
    std::string failureReason_;
    PreRollbackCallback preRollbackCb_ = nullptr;
    void* preRollbackCtx_ = nullptr;

    void executeRollback();
};

} // namespace ota
} // namespace mscb
