#pragma once

/**
 * @file zmpt_sensor.h
 * @brief Independent 3-phase ZMPT101B AC voltage sensor drivers (R/Y/B) and
 *        bounded, non-blocking interleaved sampling scheduler for ESP32 ADC1.
 *
 * Owner-locked Phase Pin Mapping (ESP32 DevKit V1 / esp32dev):
 *   - R Phase (ZMPT101B #1) : GPIO 34 (ADC1_CH6, input-only)
 *   - Y Phase (ZMPT101B #2) : GPIO 35 (ADC1_CH7, input-only)
 *   - B Phase (ZMPT101B #3) : GPIO 32 (ADC1_CH4, ADC1 input)
 *
 * Electrical Safety & ADC Calibration Notes:
 *   - Do NOT configure GPIO 34 or GPIO 35 as OUTPUT or assume internal pull resistors.
 *   - Configure 12-bit ADC resolution and ADC_11db attenuation independently per pin.
 *   - Do NOT assume a ZMPT101B powered from 5V outputs a 3.3V-safe signal; verify analog
 *     bias/swing with an isolated meter/scope and add verified resistor divider/clamping
 *     externally if required before wiring to ESP32 ADC1.
 *   - Each channel has independent calibration state and sensitivity factor; never copy
 *     one channel's calibration or fabricate a default 230V reading.
 */

#include <stddef.h>
#include <stdint.h>

#include "mesh_protocol.h"
#include "pole_pins.h"

namespace mscb {
namespace pole {

enum class ZmptPhaseId : uint8_t {
    PHASE_R = 0,
    PHASE_Y = 1,
    PHASE_B = 2
};

enum class ZmptFaultDetail : uint8_t {
    NONE              = 0,
    OK                = 1,
    INVALID_PIN       = 2,
    UNCALIBRATED      = 3,
    DISCONNECTED_LOW  = 4,
    DISCONNECTED_HIGH = 5,
    FLOATING          = 6,
    OUT_OF_RANGE      = 7,
    INCOMPLETE_WINDOW = 8,
    INTERRUPTED       = 9
};

struct ZmptMeasurement {
    mesh::VoltageSensorStatus status = mesh::VoltageSensorStatus::UNCALIBRATED;
    ZmptFaultDetail faultDetail      = ZmptFaultDetail::UNCALIBRATED;
    bool     valid           = false;
    uint16_t voltageDeciV    = 0;     // e.g., 2304 -> 230.4 V (ONLY when status == VALID)
    uint32_t sampleTimeMs    = 0;
    float    adcRmsVolts     = 0.0f;
    float    meanAdcRaw      = 0.0f;
    uint16_t minAdcRaw       = 0;
    uint16_t maxAdcRaw       = 0;
    uint16_t sampleCount     = 0;
    uint32_t windowDurationMs = 0;
};

class ZmptVoltageSensor {
public:
    ZmptVoltageSensor(int8_t adcPin = POLE_ZMPT_R_ADC_PIN,
                      bool calibrationVerified = (POLE_ZMPT_R_CALIBRATION_VERIFIED != 0),
                      float sensitivity = POLE_ZMPT_R_SENSITIVITY,
                      float vref = POLE_ZMPT_R_VREF,
                      ZmptPhaseId phaseId = ZmptPhaseId::PHASE_R);

    void setConfig(int8_t adcPin, bool calibrationVerified, float sensitivity, float vref = 3.3f);
    void setPhaseId(ZmptPhaseId phaseId) { phaseId_ = phaseId; }
    bool begin();

    // Legacy single-channel blocking 40 ms sampler (kept only for isolated hardware test helpers;
    // runtime Pole main loop uses ThreePhaseZmptSampler non-blocking interleaved scheduler).
    ZmptMeasurement sampleHardware(uint32_t nowMs);

    // Pure sample-processing kernel (shared by non-blocking sampler, hardware helper, and unit tests).
    // Rejects incomplete windows (< 16 samples or collapsed windowDurationMs when checking completeness)
    // and interrupted windows without fabricating valid voltage.
    ZmptMeasurement processRawSamples(const uint16_t* samples,
                                      size_t count,
                                      uint32_t nowMs,
                                      uint32_t windowDurationMs = 40UL,
                                      bool interrupted = false);

    // Explicitly mark this channel's capture attempt as rejected (incomplete/interrupted).
    ZmptMeasurement recordRejectedWindow(uint16_t collectedSamples,
                                         uint32_t windowDurationMs,
                                         bool interrupted,
                                         uint32_t nowMs);

    static bool isValidEsp32Adc1Pin(int8_t gpio);
    static const char* phaseName(ZmptPhaseId phaseId);
    static const char* faultDetailToString(ZmptFaultDetail detail);
    static const char* adcCalibrationApproach();

    ZmptPhaseId phaseId() const { return phaseId_; }
    const ZmptMeasurement& latest() const { return latest_; }
    bool hasLastValid() const { return hasLastValid_; }
    uint16_t lastValidDeciV() const { return lastValidDeciV_; }
    uint32_t lastValidMs() const { return lastValidMs_; }
    uint32_t lastValidAgeSec(uint32_t nowMs) const;

    int8_t adcPin() const { return adcPin_; }
    bool isCalibrationVerified() const { return calibrationVerified_ && sensitivity_ > 0.0f; }
    float sensitivity() const { return sensitivity_; }
    float vref() const { return vref_; }

private:
    ZmptPhaseId phaseId_ = ZmptPhaseId::PHASE_R;
    int8_t adcPin_ = POLE_ZMPT_R_ADC_PIN;
    bool calibrationVerified_ = false;
    float sensitivity_ = 0.0f;
    float vref_ = 3.3f;

    ZmptMeasurement latest_{};
    bool hasLastValid_ = false;
    uint16_t lastValidDeciV_ = 0;
    uint32_t lastValidMs_ = 0;
};

struct ThreePhaseSamplerStats {
    uint32_t completedWindows   = 0;
    uint32_t rejectedWindows    = 0;
    uint32_t deferredPolls      = 0;
    uint32_t lastWindowDurationMs = 0;
    uint16_t lastSampleCount    = 0;
};

/**
 * @brief Non-blocking interleaved 3-phase ADC1 sampling state machine.
 *
 * Samples R (GPIO34), Y (GPIO35), and B (GPIO32) in ~500 us interleaved triplets
 * across a nominal 40 ms window (80 samples/channel = 2 full 50 Hz AC cycles) so
 * main loop iterations stay well under 1 ms and never starve LoRa RX/TX/routing.
 */
class ThreePhaseZmptSampler {
public:
    static constexpr size_t   kSamplesPerChannel   = 80;
    static constexpr size_t   kMinValidSamples     = 64;     // >= 80% of 80 samples required
    static constexpr uint32_t kSampleIntervalUs    = 500UL;  // 2 kHz per phase -> 80 samples in ~40 ms
    static constexpr uint32_t kMinWindowMs         = 28UL;   // reject collapsed/fake window timing
    static constexpr uint32_t kMaxStepGapUs        = 5000UL; // reject stalled/interrupted capture
    static constexpr uint32_t kDefaultMeasureCadenceMs = 1000UL;

    ThreePhaseZmptSampler();

    void configureOwnerLockedDefaults();
    void configurePhase(ZmptPhaseId phaseId,
                        int8_t adcPin,
                        bool calibrationVerified,
                        float sensitivity,
                        float vref = 3.3f);

    bool beginAll();

    // Non-blocking poll invoked from main loop AFTER servicing LoRa RX.
    // Returns true if a measurement window finalized (completed or cleanly rejected) on this call.
    bool poll(uint32_t nowMs,
              uint32_t nowUs,
              bool deferSampling = false,
              uint32_t measureCadenceMs = kDefaultMeasureCadenceMs);

    // Deterministic step injection for unit tests or hardware-abstracted harnesses.
    bool startWindow(uint32_t nowMs, uint32_t nowUs);
    bool stepSample(uint16_t rawR, uint16_t rawY, uint16_t rawB, uint32_t nowMs, uint32_t nowUs);
    void abortWindow(uint32_t nowMs, bool interrupted);

    bool isSamplingActive() const { return samplingActive_; }
    uint16_t currentSampleIndex() const { return sampleIndex_; }
    bool allPinsValid() const;

    ZmptVoltageSensor& phase(ZmptPhaseId phaseId);
    const ZmptVoltageSensor& phase(ZmptPhaseId phaseId) const;
    ZmptVoltageSensor& phaseR() { return channels_[0]; }
    ZmptVoltageSensor& phaseY() { return channels_[1]; }
    ZmptVoltageSensor& phaseB() { return channels_[2]; }
    const ZmptVoltageSensor& phaseR() const { return channels_[0]; }
    const ZmptVoltageSensor& phaseY() const { return channels_[1]; }
    const ZmptVoltageSensor& phaseB() const { return channels_[2]; }

    const ThreePhaseSamplerStats& stats() const { return stats_; }

private:
    ZmptVoltageSensor channels_[3];
    bool     pinBegun_[3]          = {false, false, false};
    uint16_t buffers_[3][kSamplesPerChannel]{};
    bool     samplingActive_       = false;
    uint16_t sampleIndex_          = 0;
    uint32_t windowStartMs_        = 0;
    uint32_t windowStartUs_        = 0;
    uint32_t lastStepUs_           = 0;
    uint32_t lastAttemptCompletedMs_ = 0;
    bool     hasCompletedOnce_     = false;
    ThreePhaseSamplerStats stats_{};

    void finalizeWindow(uint32_t nowMs);
};

} // namespace pole
} // namespace mscb
