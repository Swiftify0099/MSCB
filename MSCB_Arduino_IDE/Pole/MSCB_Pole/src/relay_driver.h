#pragma once

/**
 * @file relay_driver.h
 * @brief Configurable Pole street-light relay driver with ESP32 GPIO output
 *        validation and explicit active-high / active-low polarity enforcement.
 */

#include <stdint.h>

#include "pole_pins.h"
#include "secure_mesh.h"

namespace mscb {
namespace pole {

enum class RelayPolarity : uint8_t {
    UNCONFIRMED = MSCB_RELAY_POLARITY_UNCONFIRMED,
    ACTIVE_HIGH = MSCB_RELAY_POLARITY_ACTIVE_HIGH,
    ACTIVE_LOW  = MSCB_RELAY_POLARITY_ACTIVE_LOW
};

struct RelayApplyResult {
    security::AckExecStatus execStatus       = security::AckExecStatus::RELAY_UNCONFIGURED;
    security::RelayOutputState relayState    = security::RelayOutputState::UNKNOWN;
    uint8_t gpioReadback                     = 0xFF;
};

struct RelaySelfTestResult {
    bool                    attempted               = false;
    bool                    passed                  = false;
    bool                    step1OffOk              = false;
    uint8_t                 step1OffReadback        = 0xFF;
    bool                    step2OnOk               = false;
    uint8_t                 step2OnReadback         = 0xFF;
    bool                    step3ReturnOffOk        = false;
    uint8_t                 step3ReturnOffReadback  = 0xFF;
    security::AckExecStatus failureReason           = security::AckExecStatus::RELAY_UNCONFIGURED;
    char                    summary[160]            = "NOT_RUN";
};

struct RelayPolarityResolution {
    RelayPolarity savedNvsPolarity    = RelayPolarity::UNCONFIRMED;
    RelayPolarity effectivePolarity   = RelayPolarity::ACTIVE_HIGH;
    bool          nvsKeyPresent       = false;
    bool          conflictDetected    = false;
    bool          nvsWriteRequired    = false;
    const char*   diagnosticMessage   = "";
};

RelayPolarityResolution resolveOwnerLockedRelayPolarity(
    bool nvsKeyPresent,
    uint8_t nvsPolRaw,
    bool ownerLockedActiveHigh = (POLE_RELAY_OWNER_LOCKED_ACTIVE_HIGH != 0));

class RelayDriver {
public:
    RelayDriver(int8_t pin = POLE_RELAY_PIN,
                RelayPolarity polarity = static_cast<RelayPolarity>(POLE_RELAY_POLARITY));

    bool begin();
    RelayApplyResult applyCommand(bool turnOn);
    RelaySelfTestResult runControlledSelfTest(bool explicitLocalRequest,
                                              bool liveLoadDisconnectedAck);
    const RelaySelfTestResult& lastSelfTestResult() const { return lastSelfTestResult_; }

    static bool isValidEsp32OutputGpio(int8_t gpio);
    static const char* polarityToString(RelayPolarity polarity);

    int8_t pin() const { return pin_; }
    RelayPolarity polarity() const { return polarity_; }
    bool isPinValid() const { return pinValid_; }
    bool isInitialized() const { return initialized_; }
    bool isPolarityConfirmed() const { return polarity_ != RelayPolarity::UNCONFIRMED; }
    security::RelayOutputState currentState() const { return state_; }
    uint8_t readbackLevel() const;

    void setConfig(int8_t pin, RelayPolarity polarity);
#if defined(MSCB_NATIVE_TEST)
    void setSimulatedReadbackOverride(bool enabled, uint8_t forcedLevel = 0xFF);
#endif

private:
    int8_t pin_ = POLE_RELAY_PIN;
    RelayPolarity polarity_ = RelayPolarity::UNCONFIRMED;
    bool pinValid_ = false;
    bool initialized_ = false;
    security::RelayOutputState state_ = security::RelayOutputState::UNKNOWN;
    uint8_t simulatedPinLevel_ = 0;
    RelaySelfTestResult lastSelfTestResult_{};
#if defined(MSCB_NATIVE_TEST)
    bool simulatedReadOverride_ = false;
    uint8_t simulatedReadOverrideLevel_ = 0xFF;
#endif

    void writeHardwareLevel(uint8_t level);
    uint8_t readHardwareLevel() const;
};

} // namespace pole
} // namespace mscb
