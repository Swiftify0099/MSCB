#pragma once

/**
 * @file arduino_lora_rx_bus.h
 * @brief Shared Arduino SPI + sandeepmistry/LoRa 0.8.0 adapter for ISx1278RxBus.
 *
 * Used identically on Gateway (ESP32-S3) and Pole (ESP32) hardware builds.
 * Excluded on native tests where mock ISx1278RxBus implementations are used.
 */

#if !defined(MSCB_NATIVE_TEST)

#include <Arduino.h>
#include <LoRa.h>
#include <SPI.h>

#include "sx1278_rx_diag.h"

namespace mscb {
namespace lora {

class ArduinoSx1278RxBus : public ISx1278RxBus {
public:
    explicit ArduinoSx1278RxBus(int8_t nssPin) : nssPin_(nssPin) {}

    uint8_t readRegister(uint8_t reg) override {
        if (nssPin_ < 0) {
            return 0;
        }
        digitalWrite(static_cast<uint8_t>(nssPin_), LOW);
        SPI.beginTransaction(SPISettings(8000000UL, MSBFIRST, SPI_MODE0));
        SPI.transfer(static_cast<uint8_t>(reg & 0x7FU));
        const uint8_t resp = SPI.transfer(0x00U);
        SPI.endTransaction();
        digitalWrite(static_cast<uint8_t>(nssPin_), HIGH);
        return resp;
    }

    void writeRegister(uint8_t reg, uint8_t value) override {
        if (nssPin_ < 0) {
            return;
        }
        digitalWrite(static_cast<uint8_t>(nssPin_), LOW);
        SPI.beginTransaction(SPISettings(8000000UL, MSBFIRST, SPI_MODE0));
        SPI.transfer(static_cast<uint8_t>(reg | 0x80U));
        SPI.transfer(value);
        SPI.endTransaction();
        digitalWrite(static_cast<uint8_t>(nssPin_), HIGH);
    }

    int parsePacket() override {
        return LoRa.parsePacket();
    }

    int available() override {
        return LoRa.available();
    }

    int readByte() override {
        return LoRa.read();
    }

    int packetRssi() override {
        return LoRa.packetRssi();
    }

    float packetSnr() override {
        return LoRa.packetSnr();
    }

    void enterRxContinuous() override {
        LoRa.receive();
    }

private:
    int8_t nssPin_ = -1;
};

} // namespace lora
} // namespace mscb

#endif // !MSCB_NATIVE_TEST
