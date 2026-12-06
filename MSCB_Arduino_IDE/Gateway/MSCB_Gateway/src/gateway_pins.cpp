#include "gateway_pins.h"

#include <stdio.h>
#include <string.h>

namespace mscb {
namespace hardware {

namespace {

void addIssue(LoraPinValidationReport& report,
              const char* pinName,
              int8_t gpio,
              bool fatal,
              const char* reason) {
    if (report.issueCount >= (sizeof(report.issues) / sizeof(report.issues[0]))) {
        return;
    }
    PinValidationIssue& item = report.issues[report.issueCount++];
    snprintf(item.pinName, sizeof(item.pinName), "%s", pinName);
    item.gpio = gpio;
    item.fatal = fatal;
    snprintf(item.reason, sizeof(item.reason), "%s", reason);
    if (fatal) {
        report.validForBoard = false;
    } else {
        report.hasWarnings = true;
    }
}

} // namespace

bool isValidEsp32S3Gpio(int8_t gpio) {
    if (gpio < 0 || gpio > 48) {
        return false;
    }
    return (kEsp32S3ValidGpioMask & (1ULL << static_cast<uint8_t>(gpio))) != 0ULL;
}

LoraPinValidationReport validateGatewayLoraPins(const LoraPinAssignment& pins, bool nativeUsbActive) {
    LoraPinValidationReport report{};
    report.validForBoard = true;
    report.hasWarnings = false;
    report.issueCount = 0;

    struct PinEntry {
        const char* name;
        int8_t gpio;
    };

    const PinEntry entries[] = {
        {"NSS",  pins.nss},
        {"RST",  pins.rst},
        {"DIO0", pins.dio0},
        {"SCK",  pins.sck},
        {"MISO", pins.miso},
        {"MOSI", pins.mosi},
    };

    // 1. Validate each GPIO against ESP32-S3 silicon valid GPIO mask & reserved ranges
    for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); ++i) {
        const char* name = entries[i].name;
        const int8_t gpio = entries[i].gpio;

        if (!isValidEsp32S3Gpio(gpio)) {
            addIssue(report, name, gpio, true,
                     "GPIO does not exist / is invalid in ESP32-S3 SOC_GPIO_VALID_GPIO_MASK");
            continue;
        }

        // SPI0/SPI1 internal flash lines (GPIO 26..32 always internal; 33..37 used on Octal PSRAM/Flash modules)
        if (gpio >= kEsp32S3OctalSpiStart && gpio <= 32) {
            addIssue(report, name, gpio, true,
                     "Reserved for ESP32-S3 internal SPI flash/PSRAM");
        } else if (gpio >= 33 && gpio <= kEsp32S3OctalSpiEnd) {
            addIssue(report, name, gpio, false,
                     "Used by Octal Flash/PSRAM on N8R8/N16R8 WROOM variants");
        }

        // Native USB D- / D+ conflict check (GPIO 19/20)
        if (gpio == kEsp32S3UsbDmPin || gpio == kEsp32S3UsbDpPin) {
            if (nativeUsbActive) {
                addIssue(report, name, gpio, true,
                         "Conflicts with ESP32-S3 native USB D-/D+ (ARDUINO_USB_MODE=1)");
            } else {
                addIssue(report, name, gpio, false,
                         "Shared with ESP32-S3 native USB D-/D+ pins; breaks USB CDC/JTAG if wired");
            }
        }

        // Strapping pins check (GPIO 0, 3, 45, 46)
        if (gpio == 0 || gpio == 3 || gpio == 45 || gpio == 46) {
            addIssue(report, name, gpio, false,
                     "ESP32-S3 boot strapping pin; external pull-up/down may affect boot");
        }

        // UART0 console pins check (GPIO 43/44)
        if (gpio == 43 || gpio == 44) {
            addIssue(report, name, gpio, false,
                     "Shared with ESP32-S3 UART0 TX/RX console");
        }
    }

    // 2. Duplicate pin assignment check
    for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); ++i) {
        for (size_t j = i + 1; j < sizeof(entries) / sizeof(entries[0]); ++j) {
            if (entries[i].gpio == entries[j].gpio) {
                char msg[96];
                snprintf(msg, sizeof(msg), "Duplicate GPIO assignment also used by %s", entries[i].name);
                addIssue(report, entries[j].name, entries[j].gpio, true, msg);
            }
        }
    }

    return report;
}

} // namespace hardware
} // namespace mscb
