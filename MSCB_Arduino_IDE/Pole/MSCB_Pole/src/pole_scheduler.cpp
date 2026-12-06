#include "pole_scheduler.h"

#include <cstdio>
#include <cstdlib>

namespace mscb {

bool validatePoleSchedule(const PoleSchedule& sched, std::string& outError) {
    if (sched.onHour > 23 || sched.offHour > 23) {
        outError = "Hour must be 00-23.";
        return false;
    }
    if (sched.onMinute > 59 || sched.offMinute > 59) {
        outError = "Minute must be 00-59.";
        return false;
    }
    if (sched.onHour == sched.offHour && sched.onMinute == sched.offMinute) {
        outError = "ON time and OFF time cannot be identical.";
        return false;
    }
    return true;
}

bool parseScheduleText(const std::string& input, PoleSchedule& outSched, std::string& outError) {
    // Accepts "HH:MM HH:MM" or "HH:MM-HH:MM" or "HH:MM to HH:MM"
    int oh = -1, om = -1, fh = -1, fm = -1;
    if (std::sscanf(input.c_str(), "%d:%d %d:%d", &oh, &om, &fh, &fm) != 4 &&
        std::sscanf(input.c_str(), "%d:%d-%d:%d", &oh, &om, &fh, &fm) != 4 &&
        std::sscanf(input.c_str(), "%d:%d to %d:%d", &oh, &om, &fh, &fm) != 4) {
        outError = "Use 24-hour format: ON_HH:MM OFF_HH:MM (example: 18:30 06:00).";
        return false;
    }
    PoleSchedule s;
    s.enabled   = true;
    s.onHour    = static_cast<uint8_t>(oh);
    s.onMinute  = static_cast<uint8_t>(om);
    s.offHour   = static_cast<uint8_t>(fh);
    s.offMinute = static_cast<uint8_t>(fm);
    if (oh < 0 || oh > 23 || fh < 0 || fh > 23 || om < 0 || om > 59 || fm < 0 || fm > 59) {
        outError = "Invalid hour (00-23) or minute (00-59).";
        return false;
    }
    if (!validatePoleSchedule(s, outError)) {
        return false;
    }
    outSched = s;
    return true;
}

bool isScheduleWindowOn(const PoleSchedule& sched, uint8_t hour, uint8_t minute) {
    if (!sched.enabled) {
        return false;
    }
    const uint16_t nowMin = static_cast<uint16_t>(hour) * 60 + minute;
    const uint16_t onMin  = static_cast<uint16_t>(sched.onHour) * 60 + sched.onMinute;
    const uint16_t offMin = static_cast<uint16_t>(sched.offHour) * 60 + sched.offMinute;

    if (onMin < offMin) {
        return (nowMin >= onMin) && (nowMin < offMin);
    }
    // Overnight schedule (e.g. 18:30 -> 06:00)
    return (nowMin >= onMin) || (nowMin < offMin);
}

void epochToLocalHm(uint32_t unixEpochSec, int32_t tzOffsetSec, uint8_t& outHour, uint8_t& outMinute) {
    const int64_t localSec = static_cast<int64_t>(unixEpochSec) + static_cast<int64_t>(tzOffsetSec);
    int64_t daySec = localSec % 86400LL;
    if (daySec < 0) {
        daySec += 86400LL;
    }
    outHour   = static_cast<uint8_t>(daySec / 3600LL);
    outMinute = static_cast<uint8_t>((daySec % 3600LL) / 60LL);
}

void PoleScheduler::setSchedule(const PoleSchedule& sched) {
    schedule_ = sched;
    lastEvaluatedState_ = -1;
}

void PoleScheduler::resetEvaluationTracking() {
    lastEvaluatedState_ = -1;
}

ScheduleTransition PoleScheduler::evaluate(bool timeValid,
                                           uint32_t unixEpochSec,
                                           int32_t tzOffsetSec) {
    ScheduleTransition tr{};
    if (!timeValid || !schedule_.enabled) {
        return tr;
    }
    uint8_t h = 0, m = 0;
    epochToLocalHm(unixEpochSec, tzOffsetSec, h, m);
    const int8_t desired = isScheduleWindowOn(schedule_, h, m) ? 1 : 0;
    if (desired != lastEvaluatedState_) {
        lastEvaluatedState_ = desired;
        tr.triggered = true;
        tr.turnOn    = (desired == 1);
    }
    return tr;
}

} // namespace mscb
