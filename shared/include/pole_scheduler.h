#pragma once

/**
 * @file pole_scheduler.h
 * @brief Individual per-Pole ON/OFF schedule validation, local time conversion,
 *        and boundary-triggered schedule execution.
 */

#include <stdint.h>
#include <string>

namespace mscb {

struct PoleSchedule {
    bool     enabled     = false;
    uint8_t  onHour      = 18;
    uint8_t  onMinute    = 0;
    uint8_t  offHour     = 6;
    uint8_t  offMinute   = 0;
    uint32_t scheduleSeq = 0;
};

struct ScheduleTransition {
    bool triggered = false;
    bool turnOn    = false;
};

bool validatePoleSchedule(const PoleSchedule& sched, std::string& outError);
bool parseScheduleText(const std::string& input, PoleSchedule& outSched, std::string& outError);
bool isScheduleWindowOn(const PoleSchedule& sched, uint8_t hour, uint8_t minute);
void epochToLocalHm(uint32_t unixEpochSec, int32_t tzOffsetSec, uint8_t& outHour, uint8_t& outMinute);

class PoleScheduler {
public:
    void setSchedule(const PoleSchedule& sched);
    const PoleSchedule& schedule() const { return schedule_; }

    // Evaluates local wall-clock time; returns transition only on boundary/activation change
    ScheduleTransition evaluate(bool timeValid, uint32_t localUnixEpochSec, int32_t tzOffsetSec);
    void resetEvaluationTracking();

private:
    PoleSchedule schedule_{};
    int8_t lastEvaluatedState_ = -1; // -1 = unknown, 0 = OFF window, 1 = ON window
};

} // namespace mscb
