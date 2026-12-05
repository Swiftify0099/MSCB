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

class RelayDriver {
public:
    RelayDriver(int8_t pin = POLE_RELAY_PIN,
                RelayPolarity polarity = static_cast<RelayPolarity>(POLE_RELAY_POLARITY));

    bool begin();
    RelayApplyResult applyCommand(bool turnOn);

    static bool isValidEsp32OutputGpio(int8_t gpio);

    int8_t pin() const { return pin_; }
    RelayPolarity polarity() const { return polarity_; }
    bool isPinValid() const { return pinValid_; }
    bool isPolarityConfirmed() const { return polarity_ != RelayPolarity::UNCONFIRMED; }
    security::RelayOutputState currentState() const { return state_; }
    uint8_t readbackLevel() const;

    void setConfig(int8_t pin, RelayPolarity polarity);

private:
    int8_t pin_ = POLE_RELAY_PIN;
    RelayPolarity polarity_ = RelayPolarity::UNCONFIRMED;
    bool pinValid_ = false;
    bool initialized_ = false;
    security::RelayOutputState state_ = security::RelayOutputState::UNKNOWN;
    uint8_t simulatedPinLevel_ = 0;

    void writeHardwareLevel(uint8_t level);
    uint8_t readHardwareLevel() const;
};

} // namespace pole
} // namespace mscb
