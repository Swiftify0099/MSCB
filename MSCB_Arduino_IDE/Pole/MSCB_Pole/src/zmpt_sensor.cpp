#include "zmpt_sensor.h"

#include <cmath>

#if !defined(MSCB_NATIVE_TEST)
#include <Arduino.h>
#endif

namespace mscb {
namespace pole {

namespace {
// On a biased 3.3V ZMPT101B module, the idle DC midpoint sits around ~1.65V (~2048 raw).
// Readings stuck near GND (< 400) or VCC (> 3700) indicate missing/disconnected/shorted sensor.
constexpr float kMinBiasAdcRaw = 400.0f;
constexpr float kMaxBiasAdcRaw = 3700.0f;
} // namespace

ZmptVoltageSensor::ZmptVoltageSensor(int8_t adcPin,
                                     bool calibrationVerified,
                                     float sensitivity,
                                     float vref)
    : adcPin_(adcPin),
      calibrationVerified_(calibrationVerified),
      sensitivity_(sensitivity),
      vref_(vref) {}

void ZmptVoltageSensor::setConfig(int8_t adcPin,
                                  bool calibrationVerified,
                                  float sensitivity,
                                  float vref) {
    adcPin_ = adcPin;
    calibrationVerified_ = calibrationVerified;
    sensitivity_ = sensitivity;
    vref_ = vref > 0.0f ? vref : 3.3f;
}

bool ZmptVoltageSensor::isValidEsp32Adc1Pin(int8_t gpio) {
    // ESP32 DevKit ADC1 channels: GPIO 32, 33, 34, 35, 36, 39 (safe alongside peripherals)
    return gpio == 32 || gpio == 33 || gpio == 34 || gpio == 35 || gpio == 36 || gpio == 39;
}

bool ZmptVoltageSensor::begin() {
    if (!isValidEsp32Adc1Pin(adcPin_)) {
        latest_.status = mesh::VoltageSensorStatus::INVALID_PIN;
        latest_.valid  = false;
        return false;
    }
#if !defined(MSCB_NATIVE_TEST)
    pinMode(adcPin_, INPUT);
    analogReadResolution(12);
    analogSetPinAttenuation(adcPin_, ADC_11db);
#endif
    return true;
}

ZmptMeasurement ZmptVoltageSensor::processRawSamples(const uint16_t* samples,
                                                     size_t count,
                                                     uint32_t nowMs) {
    ZmptMeasurement m{};
    m.sampleTimeMs = nowMs;

    if (!isValidEsp32Adc1Pin(adcPin_)) {
        m.status = mesh::VoltageSensorStatus::INVALID_PIN;
        latest_ = m;
        return m;
    }
    if (!samples || count < 16) {
        m.status = mesh::VoltageSensorStatus::DISCONNECTED;
        latest_ = m;
        return m;
    }

    double sum = 0.0;
    for (size_t i = 0; i < count; ++i) {
        sum += static_cast<double>(samples[i]);
    }
    const double mean = sum / static_cast<double>(count);
    m.meanAdcRaw = static_cast<float>(mean);

    // Check DC bias window to catch floating/shorted/unpowered sensor pins
    if (mean < kMinBiasAdcRaw || mean > kMaxBiasAdcRaw) {
        m.status = mesh::VoltageSensorStatus::DISCONNECTED;
        latest_ = m;
        return m;
    }

    if (!calibrationVerified_ || sensitivity_ <= 0.0f) {
        m.status = mesh::VoltageSensorStatus::UNCALIBRATED;
        latest_ = m;
        return m;
    }

    double sumSq = 0.0;
    for (size_t i = 0; i < count; ++i) {
        const double diff = static_cast<double>(samples[i]) - mean;
        sumSq += diff * diff;
    }
    const double rmsCounts = std::sqrt(sumSq / static_cast<double>(count));
    const double adcVrms   = rmsCounts * (static_cast<double>(vref_) / 4095.0);
    m.adcRmsVolts = static_cast<float>(adcVrms);

    const double acVolts = adcVrms * static_cast<double>(sensitivity_);
    if (acVolts < 0.0 || acVolts > 600.0) {
        m.status = mesh::VoltageSensorStatus::DISCONNECTED;
        latest_ = m;
        return m;
    }

    m.status       = mesh::VoltageSensorStatus::VALID;
    m.valid        = true;
    m.voltageDeciV = static_cast<uint16_t>(std::lround(acVolts * 10.0));

    latest_         = m;
    hasLastValid_   = true;
    lastValidDeciV_ = m.voltageDeciV;
    lastValidMs_    = nowMs;
    return m;
}

ZmptMeasurement ZmptVoltageSensor::sampleHardware(uint32_t nowMs) {
#if !defined(MSCB_NATIVE_TEST)
    if (!isValidEsp32Adc1Pin(adcPin_)) {
        ZmptMeasurement m{};
        m.status = mesh::VoltageSensorStatus::INVALID_PIN;
        m.sampleTimeMs = nowMs;
        latest_ = m;
        return m;
    }
    // Sample over 40 ms (2 full 50 Hz cycles) at ~2 kHz -> 80 samples
    constexpr size_t kSamples = 80;
    uint16_t buf[kSamples];
    const uint32_t startUs = micros();
    for (size_t i = 0; i < kSamples; ++i) {
        buf[i] = static_cast<uint16_t>(analogRead(adcPin_));
        while ((micros() - startUs) < ((i + 1) * 500UL)) {
            // Short deterministic spacing
        }
    }
    return processRawSamples(buf, kSamples, nowMs);
#else
    ZmptMeasurement m{};
    m.sampleTimeMs = nowMs;
    m.status = calibrationVerified_ ? mesh::VoltageSensorStatus::DISCONNECTED
                                    : mesh::VoltageSensorStatus::UNCALIBRATED;
    latest_ = m;
    return m;
#endif
}

uint32_t ZmptVoltageSensor::lastValidAgeSec(uint32_t nowMs) const {
    if (!hasLastValid_) {
        return 0xFFFFFFFFUL;
    }
    return (nowMs >= lastValidMs_) ? ((nowMs - lastValidMs_) / 1000UL) : 0UL;
}

} // namespace pole
} // namespace mscb
