#pragma once

/**
 * @file pole_pins.h
 * @brief Configurable ESP32 DevKit <-> LoRa RA-02 pin definitions for Pole nodes.
 *
 * IMPORTANT: Pole-side physical wiring is configurable at build time via
 * PlatformIO `build_flags` (e.g., `-DPOLE_LORA_NSS=5`) or in this header.
 * Defaults below follow standard ESP32 DevKit VSPI GPIO numbers as a
 * configurable baseline and must be verified against your Pole PCB/breadboard
 * before powering the RA-02 (3.3V ONLY — never 5V).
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

constexpr PoleLoraPins kConfigurablePoleLoraPins = {
    POLE_LORA_NSS,
    POLE_LORA_RST,
    POLE_LORA_DIO0,
    POLE_LORA_SCK,
    POLE_LORA_MISO,
    POLE_LORA_MOSI
};

} // namespace pole
} // namespace mscb
