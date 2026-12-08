#include "lora_radio.h"

#include <LoRa.h>
#include <SPI.h>
#include <cstdio>
#include "arduino_lora_rx_bus.h"
#include "lora_radio_config.h"

namespace mscb {

bool LoraRadio::begin() {
    const auto& pins = hardware::kGatewayLoraPins;

#if defined(ARDUINO_USB_MODE) && (ARDUINO_USB_MODE == 1)
    const bool nativeUsbActive = true;
#else
    const bool nativeUsbActive = false;
#endif

    pinReport_ = hardware::validateGatewayLoraPins(pins, nativeUsbActive);

    Serial.println("[LoRa] Validating Gateway RA-02 pin configuration:");
    Serial.printf("       Resolved pins: NSS=%d RST=%d DIO0=%d SCK=%d MISO=%d MOSI=%d (VCC=3.3V)\n",
                  pins.nss, pins.rst, pins.dio0, pins.sck, pins.miso, pins.mosi);

    for (size_t i = 0; i < pinReport_.issueCount; ++i) {
        const auto& issue = pinReport_.issues[i];
        Serial.printf("       [%s] %s (GPIO %d): %s\n",
                      issue.fatal ? "CONFLICT" : "WARNING",
                      issue.pinName,
                      issue.gpio,
                      issue.reason);
    }

    Serial.printf("[LoRa] Pin validation result: %s (issues=%u)\n",
                  pinReport_.validForBoard ? "PASS" : "FAIL",
                  static_cast<unsigned>(pinReport_.issueCount));

    if (!pinReport_.validForBoard) {
        status_ = LoraInitStatus::PIN_CONFLICT;
        Serial.println("[LoRa] ERROR: Board-level GPIO conflict detected on ESP32-S3. "
                       "SPI/LoRa hardware init skipped to avoid invalid GPIO access.");
        return false;
    }

    // Validated pins: initialize custom FSPI bus and SX1278 radio with locked RF parameters
    if (!SPI.begin(pins.sck, pins.miso, pins.mosi, pins.nss)) {
        status_ = LoraInitStatus::RADIO_INIT_FAILED;
        Serial.println("[LoRa] ERROR: SPI.begin() failed for Gateway RA-02.");
        return false;
    }
    LoRa.setPins(pins.nss, pins.rst, pins.dio0);

    const auto& rf = lora::kActiveRadioConfig;

    if (!LoRa.begin(rf.frequencyHz)) {
        status_ = LoraInitStatus::RADIO_INIT_FAILED;
        Serial.println("[LoRa] ERROR: LoRa.begin(433E6) failed. Check RA-02 3.3V power, SPI wiring, and reset pin.");
        return false;
    }

    LoRa.setSpreadingFactor(rf.spreadingFactor);
    LoRa.setSignalBandwidth(rf.signalBandwidth);
    LoRa.setCodingRate4(rf.codingRateDenom);
    LoRa.setPreambleLength(rf.preambleSymbols);
    LoRa.setTxPower(rf.txPowerDbm);
    LoRa.setSyncWord(rf.syncWord);
    if (rf.crcEnabled) {
        LoRa.enableCrc();
    } else {
        LoRa.disableCrc();
    }

    LoRa.setGain(0);
    LoRa.receive();
    status_ = LoraInitStatus::READY;

    lora::ArduinoSx1278RxBus regBus(pins.nss);
    const uint8_t regVer  = regBus.readRegister(lora::sx1278::kRegVersion);
    const uint8_t regMode = regBus.readRegister(lora::sx1278::kRegOpMode);
    const uint8_t regMc1  = regBus.readRegister(0x1DU);
    const uint8_t regMc2  = regBus.readRegister(0x1EU);
    const uint8_t regSync = regBus.readRegister(0x39U);

    Serial.printf("[LoRa] LoRa.begin() SUCCESS -> Ready: freq=%ld Hz SF%u BW=%ld Hz CR=4/%u Preamble=%u CRC=%s TX=%u dBm Sync=0x%02X "
                  "(reg_ver=0x%02X op_mode=0x%02X mc1=0x%02X mc2=0x%02X sync_rb=0x%02X)\n",
                  rf.frequencyHz,
                  rf.spreadingFactor,
                  rf.signalBandwidth,
                  rf.codingRateDenom,
                  static_cast<unsigned>(rf.preambleSymbols),
                  rf.crcEnabled ? "ON" : "OFF",
                  rf.txPowerDbm,
                  rf.syncWord,
                  static_cast<unsigned>(regVer),
                  static_cast<unsigned>(regMode),
                  static_cast<unsigned>(regMc1),
                  static_cast<unsigned>(regMc2),
                  static_cast<unsigned>(regSync));
    return true;
}

void LoraRadio::poll() {
    // Frame consumption is driven by GatewayMesh::poll() via receiveFrame().
}

bool LoraRadio::receiveFrame(LoraRxFrame& outFrame) {
    if (status_ != LoraInitStatus::READY) {
        lastPollOutcome_ = lora::Sx1278PollOutcome::NO_RX_DONE;
        return false;
    }
    lora::ArduinoSx1278RxBus rxBus(hardware::kGatewayLoraPins.nss);
    size_t readLen = 0;
    const lora::Sx1278PollOutcome outcome =
        lora::pollSx1278OneFrame(rxBus, outFrame.data, sizeof(outFrame.data), readLen, rxDiag_);
    lastPollOutcome_ = outcome;
    if (outcome != lora::Sx1278PollOutcome::FRAME_READ_OK) {
        return false;
    }
    outFrame.len  = readLen;
    outFrame.rssi = rxDiag_.calculatedRssi;
    outFrame.snr  = rxDiag_.calculatedSnr;
    return outFrame.len > 0;
}

bool LoraRadio::sendFrame(const uint8_t* data, size_t len) {
    if (status_ != LoraInitStatus::READY) {
        std::snprintf(lastTxDetail_, sizeof(lastTxDetail_), "RADIO_NOT_READY");
        return false;
    }
    if (!data || len == 0 || len > 255) {
        std::snprintf(lastTxDetail_, sizeof(lastTxDetail_), "INVALID_FRAME_LEN");
        return false;
    }
    if (!LoRa.beginPacket()) {
        LoRa.receive(); // Ensure SX1278 returns to RX listening mode
        std::snprintf(lastTxDetail_, sizeof(lastTxDetail_), "LORA_BEGIN_PACKET_FAILED");
        return false;
    }
    const size_t written = LoRa.write(data, len);
    if (written != len) {
        LoRa.receive(); // Abort uncommitted TX FIFO and return to RX listening mode
        std::snprintf(lastTxDetail_, sizeof(lastTxDetail_), "LORA_WRITE_SHORT");
        return false;
    }
    const int endRes = LoRa.endPacket();
    LoRa.receive(); // Return immediately to RX listening mode
    if (endRes != 1) {
        std::snprintf(lastTxDetail_, sizeof(lastTxDetail_), "LORA_END_PACKET_FAILED");
        return false;
    }
    std::snprintf(lastTxDetail_, sizeof(lastTxDetail_), "OK");
    return true;
}

String LoraRadio::statusSummary() const {
    switch (status_) {
        case LoraInitStatus::READY:
            return "Ready (433 MHz, SF7, BW 125 kHz, CR 4/5, 20 dBm, Sync 0x12)";
        case LoraInitStatus::PIN_CONFLICT:
            return "GPIO Conflict on ESP32-S3 (pin validation blocked SPI/LoRa init)";
        case LoraInitStatus::RADIO_INIT_FAILED:
            return "Radio Init Failed (SX1278/RA-02 not responding on SPI)";
        case LoraInitStatus::UNINITIALIZED:
        default:
            return "Uninitialized";
    }
}

} // namespace mscb
