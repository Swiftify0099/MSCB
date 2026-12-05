#pragma once

/**
 * @file zmpt_sensor.h
 * @brief Configurable ZMPT101B AC voltage sensor driver with honest
 *        uncalibrated/disconnected detection (never fabricates 230V defaults).
 */

#include <stddef.h>
#include <stdint.h>

#include "mesh_protocol.h"
#include "pole_pins.h"

namespace mscb {
namespace pole {

struct ZmptMeasurement {
    mesh::VoltageSensorStatus status = mesh::VoltageSensorStatus::UNCALIBRATED;
    bool     valid           = false;
    uint16_t voltageDeciV    = 0;     // e.g., 2304 -> 230.4 V
    uint32_t sampleTimeMs    = 0;
    float    adcRmsVolts     = 0.0f;
    float    meanAdcRaw      = 0.0f;
};

class ZmptVoltageSensor {
public:
    ZmptVoltageSensor(int8_t adcPin = POLE_ZMPT_ADC_PIN,
                      bool calibrationVerified = (POLE_ZMPT_CALIBRATION_VERIFIED != 0),
                      float sensitivity = POLE_ZMPT_SENSITIVITY,
                      float vref = POLE_ZMPT_VREF);

    void setConfig(int8_t adcPin, bool calibrationVerified, float sensitivity, float vref = 3.3f);
    bool begin();

    // Samples physical ADC on ESP32 hardware over a 40 ms window (2 AC cycles @ 50 Hz)
    ZmptMeasurement sampleHardware(uint32_t nowMs);

    // Pure sample-processing kernel (shared by hardware sampling and host unit tests)
    ZmptMeasurement processRawSamples(const uint16_t* samples, size_t count, uint32_t nowMs);

    static bool isValidEsp32Adc1Pin(int8_t gpio);

    const ZmptMeasurement& latest() const { return latest_; }
    bool hasLastValid() const { return hasLastValid_; }
    uint16_t lastValidDeciV() const { return lastValidDeciV_; }
    uint32_t lastValidAgeSec(uint32_t nowMs) const;

    int8_t adcPin() const { return adcPin_; }
    bool isCalibrationVerified() const { return calibrationVerified_ && sensitivity_ > 0.0f; }

private:
    int8_t adcPin_ = POLE_ZMPT_ADC_PIN;
    bool calibrationVerified_ = false;
    float sensitivity_ = 0.0f;
    float vref_ = 3.3f;

    ZmptMeasurement latest_{};
    bool hasLastValid_ = false;
    uint16_t lastValidDeciV_ = 0;
    uint32_t lastValidMs_ = 0;
};

} // namespace pole
} // namespace mscb
