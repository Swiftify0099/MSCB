#pragma once

/**
 * @file lora_radio_config.h
 * @brief Fixed LoRa RA-02 (SX1278 433 MHz) RF parameters shared across
 *        Gateway (ESP32-S3) and Pole (ESP32 DevKit) firmware.
 *
 * These values are locked by system specification and must NOT be modified
 * independently between Gateway and Pole builds.
 */

#include <stddef.h>
#include <stdint.h>

namespace mscb {
namespace lora {

constexpr long     kFrequencyHz          = 433000000L; // 433E6 Hz
constexpr uint8_t  kSpreadingFactor      = 7;          // SF7
constexpr long     kSignalBandwidth      = 125000L;    // 125E3 Hz (125 kHz)
constexpr uint8_t  kCodingRateDenom      = 5;          // Coding Rate 4/5
constexpr uint8_t  kTxPowerDbm           = 20;         // 20 dBm (PA_BOOST)
constexpr uint8_t  kSyncWord             = 0x12;       // Private network sync word
constexpr bool     kEnableCrc            = true;       // Hardware payload CRC
constexpr uint16_t kPreambleSymbols      = 8;          // SX1278 reset default preamble length
constexpr bool     kImplicitHeader       = false;      // Explicit header mode
constexpr size_t   kMaxRadioPayloadBytes = 255;        // SX1278 FIFO physical payload limit

struct LoRaRadioConfig {
    long     frequencyHz     = kFrequencyHz;
    uint8_t  spreadingFactor = kSpreadingFactor;
    long     signalBandwidth = kSignalBandwidth;
    uint8_t  codingRateDenom = kCodingRateDenom;
    uint8_t  txPowerDbm      = kTxPowerDbm;
    uint8_t  syncWord        = kSyncWord;
    uint16_t preambleSymbols = kPreambleSymbols;
    bool     implicitHeader  = kImplicitHeader;
    bool     crcEnabled      = kEnableCrc;

    constexpr bool isLowDataRateOptimizeEnabled() const {
        return (spreadingFactor >= 6 && spreadingFactor <= 12 && signalBandwidth > 0)
            ? (((1ULL << spreadingFactor) * 1000ULL) >= (16ULL * static_cast<uint64_t>(signalBandwidth)))
            : false;
    }
};

constexpr LoRaRadioConfig kActiveRadioConfig{};

} // namespace lora
} // namespace mscb
