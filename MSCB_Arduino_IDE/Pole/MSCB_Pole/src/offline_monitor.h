#pragma once

/**
 * @file offline_monitor.h
 * @brief Configurable Pole Offline detection, route-recovery grace protection
 *        (prevents false Child Offline cascades when a Parent fails or reroutes),
 *        and single-fire Offline / Recovery notification gating.
 */

#include <stdint.h>
#include <vector>

#include "pole_registry.h"

namespace mscb {

struct OfflineMonitorConfig {
    uint32_t heartbeatTimeoutMs     = 50000; // >3 missed 15s heartbeats + margin
    uint32_t routeRecoveryGraceMs   = 20000; // Extra grace when Parent fails or route shifts
};

enum class HealthAlertType : uint8_t {
    POLE_OFFLINE = 1,
    POLE_RECOVERED
};

struct HealthAlertEvent {
    HealthAlertType type = HealthAlertType::POLE_OFFLINE;
    uint64_t poleId = 0;
    std::string poleName;
    uint64_t parentId = 0;
    uint8_t hopCount = 0;
    uint8_t linkScore = 0;
    uint32_t lastCommEpochSec = 0;
    uint32_t offlineDurationSec = 0;
    bool hasLastKnownVoltage = false;
    uint16_t lastKnownVoltageDeciV = 0;
};

class OfflineMonitor {
public:
    explicit OfflineMonitor(OfflineMonitorConfig cfg = OfflineMonitorConfig{}) : cfg_(cfg) {}

    void setConfig(OfflineMonitorConfig cfg) { cfg_ = cfg; }
    const OfflineMonitorConfig& config() const { return cfg_; }

    // Evaluates Active Poles against heartbeat timeouts and route-recovery grace.
    // Returns zero or more single-fire Offline alerts.
    std::vector<HealthAlertEvent> evaluate(PoleRegistry& registry,
                                           uint32_t nowMs,
                                           uint32_t nowEpochSec);

    // Grants temporary route-recovery grace to all Active children of a failing/re-routing Parent
    void grantChildrenRecoveryGrace(PoleRegistry& registry,
                                    uint64_t parentPoleId,
                                    uint32_t nowMs);

    // Processes an authentic heartbeat/communication from `poleId`; emits at most
    // one Recovery alert when transitioning from CONFIRMED_OFFLINE -> ONLINE.
    bool onPoleCommunication(PoleRegistry& registry,
                             uint64_t poleId,
                             uint32_t nowMs,
                             uint32_t nowEpochSec,
                             HealthAlertEvent& outRecoveryAlert);

private:
    OfflineMonitorConfig cfg_{};
};

} // namespace mscb
