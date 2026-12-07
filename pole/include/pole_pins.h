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

// Relay hardware configuration (owner-locked):
// Classic ESP32 DevKit V1 (esp32dev): Relay is on GPIO 26, ACTIVE_HIGH (HIGH = ON, LOW = OFF).
// GPIO 28 is NOT valid on classic ESP32 (internal SPI flash range).
// Saved NVS `rel_pol` MUST NOT silently downgrade runtime behavior to ACTIVE_LOW.
#define MSCB_RELAY_POLARITY_UNCONFIRMED 0
#define MSCB_RELAY_POLARITY_ACTIVE_HIGH 1
#define MSCB_RELAY_POLARITY_ACTIVE_LOW  2

#ifndef POLE_RELAY_PIN
#define POLE_RELAY_PIN 26
#endif

#ifndef POLE_RELAY_POLARITY
#define POLE_RELAY_POLARITY MSCB_RELAY_POLARITY_ACTIVE_HIGH
#endif

#ifndef POLE_RELAY_OWNER_LOCKED_ACTIVE_HIGH
#define POLE_RELAY_OWNER_LOCKED_ACTIVE_HIGH 1
#endif

// Three-Phase ZMPT101B AC Voltage Sensor configuration (owner-locked):
//   R Phase (ZMPT101B #1) : GPIO 34 (ADC1_CH6, input-only)
//   Y Phase (ZMPT101B #2) : GPIO 35 (ADC1_CH7, input-only)
//   B Phase (ZMPT101B #3) : GPIO 32 (ADC1_CH4, ADC1 input)
// SAFETY NOTES FOR HARDWARE WIRING:
// 1. GPIO 34 and GPIO 35 are input-only on classic ESP32 (no internal pull-up/pull-down,
//    must NEVER be configured as outputs). GPIO 32 is configured solely as ADC1 input.
// 2. Do NOT assume a ZMPT101B module powered at 5V produces a 3.3V-safe analog output;
//    verify VCC/bias/clamp/divider conditioning with a meter/scope before connecting to ESP32 ADC1.
// 3. Calibration MUST be measured independently per phase (R/Y/B); do NOT fabricate 230V or
//    copy one sensor's sensitivity factor to the other two phases.
#ifndef POLE_ZMPT_R_ADC_PIN
#define POLE_ZMPT_R_ADC_PIN 34
#endif

#ifndef POLE_ZMPT_Y_ADC_PIN
#define POLE_ZMPT_Y_ADC_PIN 35
#endif

#ifndef POLE_ZMPT_B_ADC_PIN
#define POLE_ZMPT_B_ADC_PIN 32
#endif

// Documented backward-compatible alias for R Phase ADC pin.
#ifndef POLE_ZMPT_ADC_PIN
#define POLE_ZMPT_ADC_PIN POLE_ZMPT_R_ADC_PIN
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

#ifndef POLE_ZMPT_R_CALIBRATION_VERIFIED
#define POLE_ZMPT_R_CALIBRATION_VERIFIED POLE_ZMPT_CALIBRATION_VERIFIED
#endif

#ifndef POLE_ZMPT_R_SENSITIVITY
#define POLE_ZMPT_R_SENSITIVITY POLE_ZMPT_SENSITIVITY
#endif

#ifndef POLE_ZMPT_R_VREF
#define POLE_ZMPT_R_VREF POLE_ZMPT_VREF
#endif

#ifndef POLE_ZMPT_Y_CALIBRATION_VERIFIED
#define POLE_ZMPT_Y_CALIBRATION_VERIFIED 0
#endif

#ifndef POLE_ZMPT_Y_SENSITIVITY
#define POLE_ZMPT_Y_SENSITIVITY 0.0f
#endif

#ifndef POLE_ZMPT_Y_VREF
#define POLE_ZMPT_Y_VREF 3.3f
#endif

#ifndef POLE_ZMPT_B_CALIBRATION_VERIFIED
#define POLE_ZMPT_B_CALIBRATION_VERIFIED 0
#endif

#ifndef POLE_ZMPT_B_SENSITIVITY
#define POLE_ZMPT_B_SENSITIVITY 0.0f
#endif

#ifndef POLE_ZMPT_B_VREF
#define POLE_ZMPT_B_VREF 3.3f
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

struct PoleZmptPins {
    int8_t r;
    int8_t y;
    int8_t b;
};

// Owner-locked 3-phase ZMPT101B ADC1 pinout on classic ESP32 DevKit V1 (esp32dev)
constexpr PoleZmptPins kOwnerLockedPoleZmptPins = {
    /* r */ 34, // ADC1_CH6 (input-only)
    /* y */ 35, // ADC1_CH7 (input-only)
    /* b */ 32  // ADC1_CH4 (ADC1 input)
};

constexpr PoleZmptPins kConfigurablePoleZmptPins = {
    POLE_ZMPT_R_ADC_PIN,
    POLE_ZMPT_Y_ADC_PIN,
    POLE_ZMPT_B_ADC_PIN
};

inline bool isValidPoleEsp32Adc1Pin(int8_t gpio) {
    return gpio == 32 || gpio == 33 || gpio == 34 || gpio == 35 || gpio == 36 || gpio == 39;
}

inline bool validatePoleZmptPins(const PoleZmptPins& zmpt,
                                 const PoleLoraPins& lora = kConfigurablePoleLoraPins,
                                 int8_t relayPin = POLE_RELAY_PIN) {
    if (!isValidPoleEsp32Adc1Pin(zmpt.r) ||
        !isValidPoleEsp32Adc1Pin(zmpt.y) ||
        !isValidPoleEsp32Adc1Pin(zmpt.b)) {
        return false;
    }
    if (zmpt.r == zmpt.y || zmpt.r == zmpt.b || zmpt.y == zmpt.b) {
        return false;
    }
    const int8_t z[3] = {zmpt.r, zmpt.y, zmpt.b};
    const int8_t used[7] = {lora.nss, lora.rst, lora.dio0, lora.sck, lora.miso, lora.mosi, relayPin};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 7; ++j) {
            if (z[i] == used[j]) {
                return false;
            }
        }
    }
    return true;
}

inline bool matchesOwnerLockedPoleZmptPins(const PoleZmptPins& pins) {
    return pins.r == kOwnerLockedPoleZmptPins.r &&
           pins.y == kOwnerLockedPoleZmptPins.y &&
           pins.b == kOwnerLockedPoleZmptPins.b;
}

} // namespace pole
} // namespace mscb
