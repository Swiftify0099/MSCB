#include "relay_driver.h"

#if !defined(MSCB_NATIVE_TEST)
#include <Arduino.h>
#include "driver/gpio.h"
#include "esp_bit_defs.h"
#include "soc/soc_caps.h"
#endif

namespace mscb {
namespace pole {

namespace {
#if defined(SOC_GPIO_VALID_OUTPUT_GPIO_MASK) && !defined(MSCB_NATIVE_TEST)
constexpr uint64_t kEsp32OutputMask = SOC_GPIO_VALID_OUTPUT_GPIO_MASK;
#else
// Exact ESP32 (esp32dev) valid output mask from soc_caps.h:
// GPIOs 0..33 excluding 24, 28, 29, 30, 31 (and input-only 34..39).
constexpr uint64_t kEsp32OutputMask =
    (0xFFFFFFFFFFULL & ~(0ULL | (1ULL << 24) | (1ULL << 28) | (1ULL << 29) |
                         (1ULL << 30) | (1ULL << 31) |
                         (1ULL << 34) | (1ULL << 35) | (1ULL << 36) |
                         (1ULL << 37) | (1ULL << 38) | (1ULL << 39)));
#endif
} // namespace

RelayDriver::RelayDriver(int8_t pin, RelayPolarity polarity)
    : pin_(pin), polarity_(polarity) {
    pinValid_ = isValidEsp32OutputGpio(pin_);
}

void RelayDriver::setConfig(int8_t pin, RelayPolarity polarity) {
    pin_      = pin;
    polarity_ = polarity;
    pinValid_ = isValidEsp32OutputGpio(pin_);
    initialized_ = false;
    state_ = security::RelayOutputState::UNKNOWN;
}

#if defined(MSCB_NATIVE_TEST)
void RelayDriver::setSimulatedReadbackOverride(bool enabled, uint8_t forcedLevel) {
    simulatedReadOverride_ = enabled;
    simulatedReadOverrideLevel_ = forcedLevel;
}
#endif

const char* RelayDriver::polarityToString(RelayPolarity polarity) {
    switch (polarity) {
        case RelayPolarity::ACTIVE_HIGH: return "ACTIVE_HIGH";
        case RelayPolarity::ACTIVE_LOW:  return "ACTIVE_LOW";
        case RelayPolarity::UNCONFIRMED:
        default:                         return "UNCONFIRMED";
    }
}

bool RelayDriver::isValidEsp32OutputGpio(int8_t gpio) {
    if (gpio < 0 || gpio > 39) {
        return false;
    }
    return (kEsp32OutputMask & (1ULL << static_cast<uint8_t>(gpio))) != 0ULL;
}

void RelayDriver::writeHardwareLevel(uint8_t level) {
    simulatedPinLevel_ = level ? 1 : 0;
#if !defined(MSCB_NATIVE_TEST)
    digitalWrite(pin_, level ? HIGH : LOW);
#endif
}

uint8_t RelayDriver::readHardwareLevel() const {
#if !defined(MSCB_NATIVE_TEST)
    if (!pinValid_ || !initialized_) {
        return 0xFF;
    }
    return digitalRead(pin_) == HIGH ? 1 : 0;
#else
    if (!pinValid_ || !initialized_) {
        return 0xFF;
    }
    if (simulatedReadOverride_) {
        return simulatedReadOverrideLevel_;
    }
    return simulatedPinLevel_;
#endif
}

bool RelayDriver::begin() {
    pinValid_ = isValidEsp32OutputGpio(pin_);
    if (!pinValid_) {
        initialized_ = false;
        state_ = security::RelayOutputState::UNKNOWN;
        return false;
    }
    if (polarity_ == RelayPolarity::UNCONFIRMED) {
        // Do not drive an unconfirmed active-high/active-low relay module
        initialized_ = false;
        state_ = security::RelayOutputState::UNKNOWN;
        return false;
    }

    // Safe default OFF level matching confirmed polarity
    const uint8_t offLevel = (polarity_ == RelayPolarity::ACTIVE_LOW) ? 1 : 0;
#if !defined(MSCB_NATIVE_TEST)
    // Pre-load the output latch before enabling OUTPUT mode so an ACTIVE_LOW
    // module never experiences a brief LOW boot pulse.
    gpio_set_level(static_cast<gpio_num_t>(pin_), offLevel);
    pinMode(pin_, OUTPUT);
#endif
    initialized_ = true;
    writeHardwareLevel(offLevel);

    const uint8_t rb = readHardwareLevel();
    if (rb != offLevel) {
        initialized_ = false;
        state_ = security::RelayOutputState::UNKNOWN;
        return false;
    }
    state_ = security::RelayOutputState::OFF;
    return true;
}

RelayApplyResult RelayDriver::applyCommand(bool turnOn) {
    RelayApplyResult res;
    pinValid_ = isValidEsp32OutputGpio(pin_);
    if (!pinValid_) {
        state_           = security::RelayOutputState::UNKNOWN;
        res.execStatus   = security::AckExecStatus::INVALID_GPIO;
        res.relayState   = security::RelayOutputState::UNKNOWN;
        res.gpioReadback = 0xFF;
        return res;
    }
    if (polarity_ == RelayPolarity::UNCONFIRMED) {
        state_           = security::RelayOutputState::UNKNOWN;
        res.execStatus   = security::AckExecStatus::RELAY_UNCONFIGURED;
        res.relayState   = security::RelayOutputState::UNKNOWN;
        res.gpioReadback = 0xFF;
        return res;
    }
    if (!initialized_ && !begin()) {
        state_           = security::RelayOutputState::UNKNOWN;
        res.execStatus   = security::AckExecStatus::GPIO_READBACK_MISMATCH;
        res.relayState   = security::RelayOutputState::UNKNOWN;
        res.gpioReadback = readHardwareLevel();
        return res;
    }

    const uint8_t targetLevel = (polarity_ == RelayPolarity::ACTIVE_HIGH)
        ? (turnOn ? 1 : 0)
        : (turnOn ? 0 : 1);
    writeHardwareLevel(targetLevel);

    const uint8_t readback = readHardwareLevel();
    if (readback != targetLevel) {
        state_           = security::RelayOutputState::UNKNOWN;
        res.execStatus   = security::AckExecStatus::GPIO_READBACK_MISMATCH;
        res.relayState   = security::RelayOutputState::UNKNOWN;
        res.gpioReadback = readback;
        return res;
    }

    const bool matchesOn = (polarity_ == RelayPolarity::ACTIVE_HIGH) ? (readback == 1) : (readback == 0);
    state_ = matchesOn ? security::RelayOutputState::ON : security::RelayOutputState::OFF;

    res.execStatus   = security::AckExecStatus::OK;
    res.relayState   = state_;
    res.gpioReadback = readback;
    return res;
}

uint8_t RelayDriver::readbackLevel() const {
    return readHardwareLevel();
}

RelayPolarityResolution resolveOwnerLockedRelayPolarity(bool nvsKeyPresent,
                                                        uint8_t nvsPolRaw,
                                                        bool ownerLockedActiveHigh) {
    RelayPolarityResolution res{};
    res.nvsKeyPresent = nvsKeyPresent;
    if (nvsPolRaw == MSCB_RELAY_POLARITY_ACTIVE_HIGH) {
        res.savedNvsPolarity = RelayPolarity::ACTIVE_HIGH;
    } else if (nvsPolRaw == MSCB_RELAY_POLARITY_ACTIVE_LOW) {
        res.savedNvsPolarity = RelayPolarity::ACTIVE_LOW;
    } else {
        res.savedNvsPolarity = RelayPolarity::UNCONFIRMED;
    }

    if (!ownerLockedActiveHigh) {
        res.effectivePolarity = res.savedNvsPolarity;
        res.conflictDetected  = false;
        res.nvsWriteRequired  = false;
        res.diagnosticMessage = "Non-locked relay polarity mode from NVS";
        return res;
    }

    res.effectivePolarity = RelayPolarity::ACTIVE_HIGH;
    if (!nvsKeyPresent) {
        res.conflictDetected  = false;
        res.nvsWriteRequired  = true;
        res.diagnosticMessage = "NVS rel_pol absent; applying & persisting owner-locked ACTIVE_HIGH";
        return res;
    }

    if (res.savedNvsPolarity == RelayPolarity::ACTIVE_LOW) {
        res.conflictDetected  = true;
        res.nvsWriteRequired  = true;
        res.diagnosticMessage =
            "CONFLICT: saved NVS rel_pol=ACTIVE_LOW violates owner-locked ACTIVE_HIGH; refusing ACTIVE_LOW and enforcing ACTIVE_HIGH";
        return res;
    }

    if (res.savedNvsPolarity != RelayPolarity::ACTIVE_HIGH) {
        res.conflictDetected  = (nvsPolRaw != MSCB_RELAY_POLARITY_UNCONFIRMED);
        res.nvsWriteRequired  = true;
        res.diagnosticMessage =
            "NVS rel_pol UNCONFIRMED/invalid; applying & persisting owner-locked ACTIVE_HIGH";
        return res;
    }

    res.conflictDetected  = false;
    res.nvsWriteRequired  = false;
    res.diagnosticMessage = "OK: saved NVS rel_pol=ACTIVE_HIGH verified";
    return res;
}

} // namespace pole
} // namespace mscb
