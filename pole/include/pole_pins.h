#pragma once

/**
 * @file pole_pins.h
 * @brief Authoritative ESP32 DevKit V1 <-> LoRa SX1278 RA-02 pin definitions for Pole nodes.
 *
 * Physical connections verified against owner-locked Pole ESP32 DevKit wiring:
 *   NSS / CS : GPIO 5
 *   RESET    : GPIO 14
 *   DIO0     : GPIO 2  (owner-locked; do NOT change)
 *   SCK      : GPIO 18
 *   MISO     : GPIO 19
 *   MOSI     : GPIO 23
 *   Relay    : GPIO 26 (POLE_RELAY_PIN = 26)
 *   VCC      : 3.3V ONLY (never 5V)
 *   GND      : Common GND
 *
 * Unused RA-02 DIO1-DIO5 pins must remain unassigned unless explicitly required.
 * Build-time overrides via PlatformIO `build_flags` remain supported, with the
 * authoritative defaults below matching the owner-locked Pole hardware wiring.
 */

#include <stdint.h>

#ifndef POLE_LORA_NSS
#define POLE_LORA_NSS 5
#endif

#ifndef POLE_LORA_RST
#define POLE_LORA_RST 14
#endif

#ifndef POLE_LORA_DIO0
#define POLE_LORA_DIO0 2
#endif

#ifndef POLE_LORA_SCK
#define POLE_LORA_SCK 18
#endif

#ifndef POLE_LORA_MISO
#define POLE_LORA_MISO 19
#endif

#ifndef POLE_LORA_MOSI
#define POLE_LORA_MOSI 23
#endif

// Relay hardware configuration:
// Pole relay is connected to either GPIO 26 or GPIO 28 per actual wiring.
// On classic ESP32 DevKit (esp32dev), GPIO 26 is a valid output GPIO while
// GPIO 28 is excluded from SOC_GPIO_VALID_GPIO_MASK (internal SPI flash range).
// Do NOT assume relay active-high or active-low without checking your module.
#define MSCB_RELAY_POLARITY_UNCONFIRMED 0
#define MSCB_RELAY_POLARITY_ACTIVE_HIGH 1
#define MSCB_RELAY_POLARITY_ACTIVE_LOW  2

#ifndef POLE_RELAY_PIN
#define POLE_RELAY_PIN 26
#endif

#ifndef POLE_RELAY_POLARITY
#define POLE_RELAY_POLARITY MSCB_RELAY_POLARITY_UNCONFIRMED
#endif

// ZMPT101B AC Voltage Sensor configuration:
// GPIO 34 is an ESP32 DevKit ADC1 input-only pin (safe with no pull-up conflicts).
// Calibration MUST match the physical ZMPT101B trimmer & mains transformer ratio;
// do NOT fabricate a default 230V reading when uncalibrated or disconnected.
#ifndef POLE_ZMPT_ADC_PIN
#define POLE_ZMPT_ADC_PIN 34
#endif

#ifndef POLE_ZMPT_CALIBRATION_VERIFIED
#define POLE_ZMPT_CALIBRATION_VERIFIED 0
#endif

#ifndef POLE_ZMPT_SENSITIVITY
#define POLE_ZMPT_SENSITIVITY 0.0f
#endif

#ifndef POLE_ZMPT_VREF
#define POLE_ZMPT_VREF 3.3f
#endif

namespace mscb {
namespace pole {

struct PoleLoraPins {
    int8_t nss;
    int8_t rst;
    int8_t dio0;
    int8_t sck;
    int8_t miso;
    int8_t mosi;
};

// Authoritative owner-locked ESP32 DevKit V1 <-> SX1278 RA-02 pinout
constexpr PoleLoraPins kEasyEdaPoleLoraPins = {
    /* nss  */ 5,
    /* rst  */ 14,
    /* dio0 */ 2,
    /* sck  */ 18,
    /* miso */ 19,
    /* mosi */ 23
};

constexpr PoleLoraPins kConfigurablePoleLoraPins = {
    POLE_LORA_NSS,
    POLE_LORA_RST,
    POLE_LORA_DIO0,
    POLE_LORA_SCK,
    POLE_LORA_MISO,
    POLE_LORA_MOSI
};

inline bool isValidPoleEsp32Gpio(int8_t gpio, bool outputRequired) {
    if (gpio < 0 || gpio > 39) {
        return false;
    }
    // Internal SPI flash (6..11) and unbonded pads (24, 28..31)
    if ((gpio >= 6 && gpio <= 11) || gpio == 24 || (gpio >= 28 && gpio <= 31)) {
        return false;
    }
    // GPIO 34..39 are input-only on classic ESP32
    if (outputRequired && gpio >= 34) {
        return false;
    }
    return true;
}

inline bool validatePoleLoraPins(const PoleLoraPins& pins) {
    if (!isValidPoleEsp32Gpio(pins.nss, true) ||
        !isValidPoleEsp32Gpio(pins.rst, true) ||
        !isValidPoleEsp32Gpio(pins.dio0, false) ||
        !isValidPoleEsp32Gpio(pins.sck, true) ||
        !isValidPoleEsp32Gpio(pins.miso, false) ||
        !isValidPoleEsp32Gpio(pins.mosi, true)) {
        return false;
    }
    const int8_t all[6] = {pins.nss, pins.rst, pins.dio0, pins.sck, pins.miso, pins.mosi};
    for (int i = 0; i < 6; ++i) {
        for (int j = i + 1; j < 6; ++j) {
            if (all[i] == all[j]) {
                return false;
            }
        }
    }
    return true;
}

inline bool matchesEasyEdaPoleLoraPins(const PoleLoraPins& pins) {
    return pins.nss == kEasyEdaPoleLoraPins.nss &&
           pins.rst == kEasyEdaPoleLoraPins.rst &&
           pins.dio0 == kEasyEdaPoleLoraPins.dio0 &&
           pins.sck == kEasyEdaPoleLoraPins.sck &&
           pins.miso == kEasyEdaPoleLoraPins.miso &&
           pins.mosi == kEasyEdaPoleLoraPins.mosi;
}

} // namespace pole
} // namespace mscb
