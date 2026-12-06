#pragma once

/**
 * @file gateway_pins.h
 * @brief Authoritative Gateway LoRa RA-02 GPIO mapping and ESP32-S3 board-level validation.
 *
 * Active ESP32-S3 FSPI-aligned Gateway Pin Mapping (Repair 06):
 *   NSS / CS : GPIO 10
 *   RST      : GPIO 14
 *   DIO0     : GPIO 2
 *   SCK      : GPIO 12
 *   MISO     : GPIO 13
 *   MOSI     : GPIO 11
 *   VCC      : 3.3V (NEVER connect 5V to RA-02 VCC)
 *   GND      : Common GND
 *
 * Previous Legacy Mapping (deprecated — rejected by validator on ESP32-S3):
 *   NSS=5, RST=14, DIO0=2, SCK=18, MISO=19 (USB D-), MOSI=23 (unbonded silicon pad)
 */

#include <stddef.h>
#include <stdint.h>

#if !defined(MSCB_NATIVE_TEST) && defined(ESP32)
#include "esp_bit_defs.h"
#include "soc/soc_caps.h"
#endif

namespace mscb {
namespace hardware {

struct LoraPinAssignment {
    int8_t nss;
    int8_t rst;
    int8_t dio0;
    int8_t sck;
    int8_t miso;
    int8_t mosi;
};

// Authoritative ESP32-S3 FSPI-aligned Gateway LoRa RA-02 GPIO configuration (Repair 06).
// Physical Gateway wiring MUST match this table before enabling LoRa hardware.
constexpr LoraPinAssignment kGatewayLoraPins = {
    /* nss  */ 10,
    /* rst  */ 14,
    /* dio0 */ 2,
    /* sck  */ 12,
    /* miso */ 13,
    /* mosi */ 11
};

// Legacy original supplied Gateway LoRa RA-02 mapping (NOT used by LoraRadio::begin();
// retained solely for regression tests verifying GPIO 19/23 conflict rejection).
constexpr LoraPinAssignment kSuppliedGatewayLoraPins = {
    /* nss  */ 5,
    /* rst  */ 14,
    /* dio0 */ 2,
    /* sck  */ 18,
    /* miso */ 19,
    /* mosi */ 23
};

// ESP32-S3 silicon valid GPIO mask from Espressif soc_caps.h:
// GPIO 0..48 excluding unbonded/non-existent GPIOs 22, 23, 24, 25.
#if defined(SOC_GPIO_VALID_GPIO_MASK)
constexpr uint64_t kEsp32S3ValidGpioMask = SOC_GPIO_VALID_GPIO_MASK;
#else
constexpr uint64_t kEsp32S3ValidGpioMask =
    (0x1FFFFFFFFFFFFULL & ~(0ULL | (1ULL << 22) | (1ULL << 23) | (1ULL << 24) | (1ULL << 25)));
#endif

// ESP32-S3 native USB D- / D+ pads (USB Serial/JTAG and USB OTG)
constexpr int8_t kEsp32S3UsbDmPin = 19;
constexpr int8_t kEsp32S3UsbDpPin = 20;

// ESP32-S3 strapping pins (GPIO 0, 3, 45, 46) and internal Octal flash/PSRAM (26-37 on R8/N16R8)
constexpr int8_t kEsp32S3OctalSpiStart = 26;
constexpr int8_t kEsp32S3OctalSpiEnd   = 37;

struct PinValidationIssue {
    char pinName[12];
    int8_t gpio;
    bool fatal; // True = pin cannot be used (invalid GPIO / duplicate / internal flash)
    char reason[96];
};

struct LoraPinValidationReport {
    bool validForBoard;   // False if any fatal hardware conflict exists
    bool hasWarnings;     // True if shared-bus / USB / strapping warnings exist
    size_t issueCount;
    PinValidationIssue issues[8];
};

bool isValidEsp32S3Gpio(int8_t gpio);
LoraPinValidationReport validateGatewayLoraPins(const LoraPinAssignment& pins, bool nativeUsbActive = true);

} // namespace hardware
} // namespace mscb
