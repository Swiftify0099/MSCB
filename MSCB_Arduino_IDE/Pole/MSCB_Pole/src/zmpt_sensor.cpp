#include "zmpt_sensor.h"

#include <algorithm>
#include <cmath>

#if !defined(MSCB_NATIVE_TEST)
#include <Arduino.h>
#endif

namespace mscb {
namespace pole {

namespace {
// On a biased 3.3V ZMPT101B module, idle DC midpoint sits around ~1.65V (~2048 raw 12-bit).
// Readings stuck near GND (< 400) or VCC (> 3700) indicate missing/disconnected/shorted sensor.
constexpr float    kMinBiasAdcRaw        = 400.0f;
constexpr float    kMaxBiasAdcRaw        = 3700.0f;
constexpr uint16_t kMax12BitAdcRaw       = 4095U;
constexpr uint16_t kLowRailThreshold     = 5U;
constexpr uint16_t kHighRailThreshold    = 4090U;
constexpr size_t   kMinAbsoluteSamples   = 16U;
constexpr uint32_t kMinAcceptedWindowMs  = 20UL;
} // namespace

ZmptVoltageSensor::ZmptVoltageSensor(int8_t adcPin,
                                     bool calibrationVerified,
                                     float sensitivity,
                                     float vref,
                                     ZmptPhaseId phaseId)
    : phaseId_(phaseId),
      adcPin_(adcPin),
      calibrationVerified_(calibrationVerified),
      sensitivity_(sensitivity),
      vref_(vref > 0.0f ? vref : 3.3f) {
    latest_.status = isValidEsp32Adc1Pin(adcPin_)
        ? (isCalibrationVerified() ? mesh::VoltageSensorStatus::UNCALIBRATED
                                   : mesh::VoltageSensorStatus::UNCALIBRATED)
        : mesh::VoltageSensorStatus::INVALID_PIN;
    latest_.faultDetail = isValidEsp32Adc1Pin(adcPin_)
        ? ZmptFaultDetail::UNCALIBRATED
        : ZmptFaultDetail::INVALID_PIN;
}

void ZmptVoltageSensor::setConfig(int8_t adcPin,
                                  bool calibrationVerified,
                                  float sensitivity,
                                  float vref) {
    const bool configChanged = (adcPin_ != adcPin) ||
                               (calibrationVerified_ != calibrationVerified) ||
                               (std::fabs(sensitivity_ - sensitivity) > 1e-6f);
    adcPin_              = adcPin;
    calibrationVerified_ = calibrationVerified;
    sensitivity_         = sensitivity;
    vref_                = vref > 0.0f ? vref : 3.3f;

    if (configChanged && !isCalibrationVerified()) {
        hasLastValid_   = false;
        lastValidDeciV_ = 0;
        lastValidMs_    = 0;
    }

    latest_ = ZmptMeasurement{};
    if (!isValidEsp32Adc1Pin(adcPin_)) {
        latest_.status      = mesh::VoltageSensorStatus::INVALID_PIN;
        latest_.faultDetail = ZmptFaultDetail::INVALID_PIN;
    } else if (!isCalibrationVerified()) {
        latest_.status      = mesh::VoltageSensorStatus::UNCALIBRATED;
        latest_.faultDetail = ZmptFaultDetail::UNCALIBRATED;
    }
}

bool ZmptVoltageSensor::isValidEsp32Adc1Pin(int8_t gpio) {
    // ESP32 DevKit V1 ADC1 channels: GPIO 32, 33, 34, 35, 36, 39
    // (safe alongside Wi-Fi / LoRa SPI; avoids ADC2 GPIO conflicts)
    return gpio == 32 || gpio == 33 || gpio == 34 || gpio == 35 || gpio == 36 || gpio == 39;
}

const char* ZmptVoltageSensor::phaseName(ZmptPhaseId phaseId) {
    switch (phaseId) {
        case ZmptPhaseId::PHASE_R: return "R";
        case ZmptPhaseId::PHASE_Y: return "Y";
        case ZmptPhaseId::PHASE_B: return "B";
        default:                   return "?";
    }
}

const char* ZmptVoltageSensor::faultDetailToString(ZmptFaultDetail detail) {
    switch (detail) {
        case ZmptFaultDetail::OK:                return "OK";
        case ZmptFaultDetail::INVALID_PIN:       return "INVALID_PIN";
        case ZmptFaultDetail::UNCALIBRATED:      return "UNCALIBRATED";
        case ZmptFaultDetail::DISCONNECTED_LOW:  return "DISCONNECTED_LOW";
        case ZmptFaultDetail::DISCONNECTED_HIGH: return "DISCONNECTED_HIGH";
        case ZmptFaultDetail::FLOATING:          return "FLOATING";
        case ZmptFaultDetail::OUT_OF_RANGE:      return "OUT_OF_RANGE";
        case ZmptFaultDetail::INCOMPLETE_WINDOW: return "INCOMPLETE_WINDOW";
        case ZmptFaultDetail::INTERRUPTED:       return "INTERRUPTED";
        case ZmptFaultDetail::NONE:
        default:                                 return "NONE";
    }
}

const char* ZmptVoltageSensor::adcCalibrationApproach() {
    return "ADC1 12-bit (0..4095), ADC_11db per pin, DC-mean removal, independent phase sensitivity";
}

bool ZmptVoltageSensor::begin() {
    if (!isValidEsp32Adc1Pin(adcPin_)) {
        latest_.status      = mesh::VoltageSensorStatus::INVALID_PIN;
        latest_.faultDetail = ZmptFaultDetail::INVALID_PIN;
        latest_.valid       = false;
        latest_.voltageDeciV = 0;
        return false;
    }
#if !defined(MSCB_NATIVE_TEST)
    // GPIO 34 and GPIO 35 are input-only on classic ESP32 with no internal pull resistors;
    // never configure them as OUTPUT or INPUT_PULLUP/INPUT_PULLDOWN. For GPIO 32 (and 33),
    // explicitly configure INPUT to ensure internal pull-ups/pull-downs remain disabled.
    if (adcPin_ < 34) {
        pinMode(adcPin_, INPUT);
    }
    analogReadResolution(12);
    analogSetPinAttenuation(adcPin_, ADC_11db);
#endif
    if (!isCalibrationVerified()) {
        latest_.status      = mesh::VoltageSensorStatus::UNCALIBRATED;
        latest_.faultDetail = ZmptFaultDetail::UNCALIBRATED;
    }
    return true;
}

ZmptMeasurement ZmptVoltageSensor::recordRejectedWindow(uint16_t collectedSamples,
                                                        uint32_t windowDurationMs,
                                                        bool interrupted,
                                                        uint32_t nowMs) {
    ZmptMeasurement m{};
    m.sampleTimeMs     = nowMs;
    m.sampleCount      = collectedSamples;
    m.windowDurationMs = windowDurationMs;
    m.valid            = false;
    m.voltageDeciV     = 0;

    if (!isValidEsp32Adc1Pin(adcPin_)) {
        m.status      = mesh::VoltageSensorStatus::INVALID_PIN;
        m.faultDetail = ZmptFaultDetail::INVALID_PIN;
    } else if (!isCalibrationVerified()) {
        m.status      = mesh::VoltageSensorStatus::UNCALIBRATED;
        m.faultDetail = interrupted ? ZmptFaultDetail::INTERRUPTED
                                    : ZmptFaultDetail::INCOMPLETE_WINDOW;
    } else {
        m.status      = mesh::VoltageSensorStatus::DISCONNECTED;
        m.faultDetail = interrupted ? ZmptFaultDetail::INTERRUPTED
                                    : ZmptFaultDetail::INCOMPLETE_WINDOW;
    }

    latest_ = m;
    return m;
}

ZmptMeasurement ZmptVoltageSensor::processRawSamples(const uint16_t* samples,
                                                     size_t count,
                                                     uint32_t nowMs,
                                                     uint32_t windowDurationMs,
                                                     bool interrupted) {
    ZmptMeasurement m{};
    m.sampleTimeMs     = nowMs;
    m.sampleCount      = static_cast<uint16_t>(std::min<size_t>(count, 65535U));
    m.windowDurationMs = windowDurationMs;

    if (!isValidEsp32Adc1Pin(adcPin_)) {
        m.status      = mesh::VoltageSensorStatus::INVALID_PIN;
        m.faultDetail = ZmptFaultDetail::INVALID_PIN;
        latest_       = m;
        return m;
    }
    if (interrupted) {
        return recordRejectedWindow(m.sampleCount, windowDurationMs, true, nowMs);
    }
    if (!samples || count < kMinAbsoluteSamples || windowDurationMs < kMinAcceptedWindowMs) {
        return recordRejectedWindow(m.sampleCount, windowDurationMs, false, nowMs);
    }

    double   sum           = 0.0;
    uint16_t minRaw        = kMax12BitAdcRaw;
    uint16_t maxRaw        = 0;
    size_t   outOfRangeCnt = 0;
    size_t   lowRailCnt    = 0;
    size_t   highRailCnt   = 0;

    for (size_t i = 0; i < count; ++i) {
        const uint16_t s = samples[i];
        if (s > kMax12BitAdcRaw) {
            ++outOfRangeCnt;
        }
        if (s < minRaw) minRaw = s;
        if (s > maxRaw) maxRaw = s;
        if (s <= kLowRailThreshold)  ++lowRailCnt;
        if (s >= kHighRailThreshold) ++highRailCnt;
        sum += static_cast<double>(s);
    }

    m.minAdcRaw  = minRaw;
    m.maxAdcRaw  = maxRaw;
    const double mean = sum / static_cast<double>(count);
    m.meanAdcRaw = static_cast<float>(mean);

    if (outOfRangeCnt > 0) {
        m.status      = mesh::VoltageSensorStatus::DISCONNECTED;
        m.faultDetail = ZmptFaultDetail::OUT_OF_RANGE;
        latest_       = m;
        return m;
    }

    // Check DC bias window to catch disconnected, unpowered, or shorted sensor pins
    if (mean < kMinBiasAdcRaw) {
        m.status      = mesh::VoltageSensorStatus::DISCONNECTED;
        m.faultDetail = ZmptFaultDetail::DISCONNECTED_LOW;
        latest_       = m;
        return m;
    }
    if (mean > kMaxBiasAdcRaw) {
        m.status      = mesh::VoltageSensorStatus::DISCONNECTED;
        m.faultDetail = ZmptFaultDetail::DISCONNECTED_HIGH;
        latest_       = m;
        return m;
    }
    // Simultaneous low + high rail clipping indicates floating pin or analog over-swing (>3.3V)
    if (lowRailCnt > 0 && highRailCnt > 0) {
        m.status      = mesh::VoltageSensorStatus::DISCONNECTED;
        m.faultDetail = ZmptFaultDetail::FLOATING;
        latest_       = m;
        return m;
    }

    if (!calibrationVerified_ || sensitivity_ <= 0.0f) {
        m.status      = mesh::VoltageSensorStatus::UNCALIBRATED;
        m.faultDetail = ZmptFaultDetail::UNCALIBRATED;
        latest_       = m;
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
    if (!std::isfinite(acVolts) || acVolts < 0.0 || acVolts > 600.0) {
        m.status      = mesh::VoltageSensorStatus::DISCONNECTED;
        m.faultDetail = ZmptFaultDetail::OUT_OF_RANGE;
        latest_       = m;
        return m;
    }

    m.status       = mesh::VoltageSensorStatus::VALID;
    m.faultDetail  = ZmptFaultDetail::OK;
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
        m.status       = mesh::VoltageSensorStatus::INVALID_PIN;
        m.faultDetail  = ZmptFaultDetail::INVALID_PIN;
        m.sampleTimeMs = nowMs;
        latest_        = m;
        return m;
    }
    // Sample over 40 ms (2 full 50 Hz cycles) at ~2 kHz -> 80 samples
    constexpr size_t kSamples = 80;
    uint16_t buf[kSamples];
    const uint32_t startMs = millis();
    const uint32_t startUs = micros();
    for (size_t i = 0; i < kSamples; ++i) {
        buf[i] = static_cast<uint16_t>(analogRead(adcPin_));
        while (static_cast<uint32_t>(micros() - startUs) < ((i + 1) * 500UL)) {
            // Short deterministic spacing (standalone diagnostic use only)
        }
    }
    const uint32_t durMs = static_cast<uint32_t>(millis() - startMs);
    return processRawSamples(buf, kSamples, nowMs, durMs > 0 ? durMs : 40UL, false);
#else
    ZmptMeasurement m{};
    m.sampleTimeMs = nowMs;
    m.status = isCalibrationVerified() ? mesh::VoltageSensorStatus::DISCONNECTED
                                       : mesh::VoltageSensorStatus::UNCALIBRATED;
    m.faultDetail = isCalibrationVerified() ? ZmptFaultDetail::INCOMPLETE_WINDOW
                                            : ZmptFaultDetail::UNCALIBRATED;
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

// ============================================================================
// ThreePhaseZmptSampler — Bounded Non-Blocking Interleaved Scheduler
// ============================================================================

ThreePhaseZmptSampler::ThreePhaseZmptSampler() {
    configureOwnerLockedDefaults();
}

void ThreePhaseZmptSampler::configureOwnerLockedDefaults() {
    channels_[0] = ZmptVoltageSensor(POLE_ZMPT_R_ADC_PIN,
                                     (POLE_ZMPT_R_CALIBRATION_VERIFIED != 0),
                                     POLE_ZMPT_R_SENSITIVITY,
                                     POLE_ZMPT_R_VREF,
                                     ZmptPhaseId::PHASE_R);
    channels_[1] = ZmptVoltageSensor(POLE_ZMPT_Y_ADC_PIN,
                                     (POLE_ZMPT_Y_CALIBRATION_VERIFIED != 0),
                                     POLE_ZMPT_Y_SENSITIVITY,
                                     POLE_ZMPT_Y_VREF,
                                     ZmptPhaseId::PHASE_Y);
    channels_[2] = ZmptVoltageSensor(POLE_ZMPT_B_ADC_PIN,
                                     (POLE_ZMPT_B_CALIBRATION_VERIFIED != 0),
                                     POLE_ZMPT_B_SENSITIVITY,
                                     POLE_ZMPT_B_VREF,
                                     ZmptPhaseId::PHASE_B);
}

void ThreePhaseZmptSampler::configurePhase(ZmptPhaseId phaseId,
                                           int8_t adcPin,
                                           bool calibrationVerified,
                                           float sensitivity,
                                           float vref) {
    ZmptVoltageSensor& ch = phase(phaseId);
    ch.setPhaseId(phaseId);
    ch.setConfig(adcPin, calibrationVerified, sensitivity, vref);
}

bool ThreePhaseZmptSampler::beginAll() {
    bool allOk = true;
    for (size_t i = 0; i < 3; ++i) {
        pinBegun_[i] = channels_[i].begin();
        if (!pinBegun_[i]) {
            allOk = false;
        }
    }
    return allOk;
}

bool ThreePhaseZmptSampler::allPinsValid() const {
    return ZmptVoltageSensor::isValidEsp32Adc1Pin(channels_[0].adcPin()) &&
           ZmptVoltageSensor::isValidEsp32Adc1Pin(channels_[1].adcPin()) &&
           ZmptVoltageSensor::isValidEsp32Adc1Pin(channels_[2].adcPin()) &&
           channels_[0].adcPin() != channels_[1].adcPin() &&
           channels_[0].adcPin() != channels_[2].adcPin() &&
           channels_[1].adcPin() != channels_[2].adcPin();
}

ZmptVoltageSensor& ThreePhaseZmptSampler::phase(ZmptPhaseId phaseId) {
    const uint8_t idx = static_cast<uint8_t>(phaseId);
    return channels_[idx < 3 ? idx : 0];
}

const ZmptVoltageSensor& ThreePhaseZmptSampler::phase(ZmptPhaseId phaseId) const {
    const uint8_t idx = static_cast<uint8_t>(phaseId);
    return channels_[idx < 3 ? idx : 0];
}

bool ThreePhaseZmptSampler::startWindow(uint32_t nowMs, uint32_t nowUs) {
    samplingActive_ = true;
    sampleIndex_    = 0;
    windowStartMs_  = nowMs;
    windowStartUs_  = nowUs;
    lastStepUs_     = nowUs;
    return true;
}

void ThreePhaseZmptSampler::abortWindow(uint32_t nowMs, bool interrupted) {
    if (!samplingActive_) {
        return;
    }
    const uint32_t durationMs = (nowMs >= windowStartMs_) ? (nowMs - windowStartMs_) : 0UL;
    const uint16_t collected  = sampleIndex_;
    samplingActive_         = false;
    sampleIndex_            = 0;
    hasCompletedOnce_       = true;
    lastAttemptCompletedMs_ = nowMs;
    ++stats_.rejectedWindows;
    stats_.lastWindowDurationMs = durationMs;
    stats_.lastSampleCount      = collected;

    for (size_t i = 0; i < 3; ++i) {
        channels_[i].recordRejectedWindow(collected, durationMs, interrupted, nowMs);
    }
}

void ThreePhaseZmptSampler::finalizeWindow(uint32_t nowMs) {
    const uint32_t durationMs = (nowMs >= windowStartMs_) ? (nowMs - windowStartMs_) : 0UL;
    const uint16_t collected  = sampleIndex_;
    samplingActive_           = false;
    sampleIndex_              = 0;
    hasCompletedOnce_         = true;
    lastAttemptCompletedMs_   = nowMs;
    stats_.lastWindowDurationMs = durationMs;
    stats_.lastSampleCount      = collected;

    if (collected < kMinValidSamples || durationMs < kMinWindowMs) {
        ++stats_.rejectedWindows;
        for (size_t i = 0; i < 3; ++i) {
            channels_[i].recordRejectedWindow(collected, durationMs, false, nowMs);
        }
        return;
    }

    ++stats_.completedWindows;
    for (size_t i = 0; i < 3; ++i) {
        channels_[i].processRawSamples(buffers_[i], collected, nowMs, durationMs, false);
    }
}

bool ThreePhaseZmptSampler::stepSample(uint16_t rawR,
                                       uint16_t rawY,
                                       uint16_t rawB,
                                       uint32_t nowMs,
                                       uint32_t nowUs) {
    if (!samplingActive_) {
        return false;
    }

    // Detect interrupted / severely stalled sampling window before accepting new samples
    const uint32_t stepGapUs = static_cast<uint32_t>(nowUs - lastStepUs_);
    if (sampleIndex_ > 0 && stepGapUs > kMaxStepGapUs) {
        abortWindow(nowMs, true);
        return true; // Window finalized (rejected honestly as INTERRUPTED)
    }

    const uint32_t targetOffsetUs = static_cast<uint32_t>(sampleIndex_) * kSampleIntervalUs;
    const uint32_t elapsedUs      = static_cast<uint32_t>(nowUs - windowStartUs_);
    if (elapsedUs < targetOffsetUs) {
        return false;
    }

    buffers_[0][sampleIndex_] = rawR;
    buffers_[1][sampleIndex_] = rawY;
    buffers_[2][sampleIndex_] = rawB;
    lastStepUs_ = nowUs;
    ++sampleIndex_;

    if (sampleIndex_ >= kSamplesPerChannel) {
        finalizeWindow(nowMs);
        return true;
    }
    return false;
}

bool ThreePhaseZmptSampler::poll(uint32_t nowMs,
                                 uint32_t nowUs,
                                 bool deferSampling,
                                 uint32_t measureCadenceMs) {
    if (!samplingActive_) {
        if (deferSampling) {
            ++stats_.deferredPolls;
            return false;
        }
        if (hasCompletedOnce_ &&
            static_cast<uint32_t>(nowMs - lastAttemptCompletedMs_) < measureCadenceMs) {
            return false;
        }
        startWindow(nowMs, nowUs);
    }

    // Prioritize LoRa RX/critical servicing: skip taking an ADC sample on deferred ticks,
    // and abort cleanly if deferral stalled the 50 Hz window past kMaxStepGapUs.
    if (deferSampling) {
        ++stats_.deferredPolls;
        if (sampleIndex_ > 0 &&
            static_cast<uint32_t>(nowUs - lastStepUs_) > kMaxStepGapUs) {
            abortWindow(nowMs, true);
            return true;
        }
        return false;
    }

    // Check interruption even when waiting for next step
    if (sampleIndex_ > 0 &&
        static_cast<uint32_t>(nowUs - lastStepUs_) > kMaxStepGapUs) {
        abortWindow(nowMs, true);
        return true;
    }

    const uint32_t targetOffsetUs = static_cast<uint32_t>(sampleIndex_) * kSampleIntervalUs;
    const uint32_t elapsedUs      = static_cast<uint32_t>(nowUs - windowStartUs_);
    if (elapsedUs < targetOffsetUs) {
        return false;
    }

#if !defined(MSCB_NATIVE_TEST)
    const uint16_t rawR = ZmptVoltageSensor::isValidEsp32Adc1Pin(channels_[0].adcPin())
        ? static_cast<uint16_t>(analogRead(channels_[0].adcPin())) : 0U;
    const uint16_t rawY = ZmptVoltageSensor::isValidEsp32Adc1Pin(channels_[1].adcPin())
        ? static_cast<uint16_t>(analogRead(channels_[1].adcPin())) : 0U;
    const uint16_t rawB = ZmptVoltageSensor::isValidEsp32Adc1Pin(channels_[2].adcPin())
        ? static_cast<uint16_t>(analogRead(channels_[2].adcPin())) : 0U;
    return stepSample(rawR, rawY, rawB, nowMs, nowUs);
#else
    return false;
#endif
}

} // namespace pole
} // namespace mscb
