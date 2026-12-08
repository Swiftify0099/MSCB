#pragma once

/**
 * @file lora_radio.h
 * @brief Gateway LoRa RA-02 hardware initialization and non-blocking radio hook.
 *
 * Uses exact supplied pins from `gateway_pins.h` and exact RF parameters from
 * `shared/include/lora_radio_config.h`. Validates pins against the ESP32-S3
 * board configuration before touching SPI/GPIO hardware.
 */

#include <Arduino.h>
#include <stddef.h>
#include <stdint.h>
#include "gateway_pins.h"
#include "sx1278_rx_diag.h"

namespace mscb {

struct LoraRxFrame {
    size_t len = 0;
    uint8_t data[255]{};
    int rssi = -127;
    float snr = 0.0f;
};

enum class LoraInitStatus : uint8_t {
    UNINITIALIZED = 0,
    READY,
    PIN_CONFLICT,
    RADIO_INIT_FAILED
};

class LoraRadio {
public:
    LoraRadio() = default;

    bool begin();
    void poll();
    bool receiveFrame(LoraRxFrame& outFrame);
    bool sendFrame(const uint8_t* data, size_t len);

    LoraInitStatus status() const { return status_; }
    bool isReady() const { return status_ == LoraInitStatus::READY; }
    const hardware::LoraPinValidationReport& pinReport() const { return pinReport_; }
    const hardware::LoraPinAssignment& resolvedPins() const { return hardware::kGatewayLoraPins; }
    const char* lastTxDetail() const { return lastTxDetail_; }
    const lora::Sx1278RxDiagState& rxDiagState() const { return rxDiag_; }
    lora::Sx1278PollOutcome lastPollOutcome() const { return lastPollOutcome_; }
    String statusSummary() const;

private:
    LoraInitStatus status_ = LoraInitStatus::UNINITIALIZED;
    hardware::LoraPinValidationReport pinReport_{};
    char lastTxDetail_[40] = "NONE";
    lora::Sx1278RxDiagState rxDiag_{};
    lora::Sx1278PollOutcome lastPollOutcome_ = lora::Sx1278PollOutcome::NO_RX_DONE;
};

} // namespace mscb
