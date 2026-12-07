#include "offline_monitor.h"

namespace mscb {

void OfflineMonitor::grantChildrenRecoveryGrace(PoleRegistry& registry,
                                                uint64_t parentPoleId,
                                                uint32_t nowMs) {
    const auto descendants = registry.getDescendantsOf(parentPoleId, true);
    const uint32_t graceUntil = nowMs + cfg_.routeRecoveryGraceMs;
    for (const auto& d : descendants) {
        PoleRecord* rec = registry.findMutable(d.poleId);
        if (rec && rec->recoveryGraceUntilMs < graceUntil) {
            rec->recoveryGraceUntilMs = graceUntil;
        }
    }
}

bool OfflineMonitor::onPoleCommunication(PoleRegistry& registry,
                                         uint64_t poleId,
                                         uint32_t nowMs,
                                         uint32_t nowEpochSec,
                                         HealthAlertEvent& outRecoveryAlert) {
    PoleRecord* rec = registry.findMutable(poleId);
    if (!rec || rec->state != PoleRegState::ACTIVE) {
        return false;
    }

    const bool wasConfirmedOffline = (rec->onlineState == PoleOnlineState::CONFIRMED_OFFLINE);
    rec->onlineState              = PoleOnlineState::ONLINE;
    rec->lastHeartbeatMs          = nowMs;
    rec->lastSuccessfulCommMs     = nowMs;
    rec->lastSuccessfulCommEpochSec = nowEpochSec;
    rec->recoveryGraceUntilMs     = 0;

    if (wasConfirmedOffline && rec->offlineAlertSent) {
        rec->offlineAlertSent = false;
        outRecoveryAlert.type        = HealthAlertType::POLE_RECOVERED;
        outRecoveryAlert.poleId      = rec->poleId;
        outRecoveryAlert.poleName    = rec->name;
        outRecoveryAlert.parentId    = rec->parentId;
        outRecoveryAlert.hopCount    = rec->hopCount;
        outRecoveryAlert.linkScore   = rec->linkScore;
        outRecoveryAlert.lastCommEpochSec = nowEpochSec;
        outRecoveryAlert.offlineDurationSec =
            (rec->offlineSinceMs > 0 && nowMs >= rec->offlineSinceMs)
                ? ((nowMs - rec->offlineSinceMs) / 1000UL)
                : 0;
        outRecoveryAlert.hasLastKnownVoltage   = rec->lastKnownVoltageValid;
        outRecoveryAlert.lastKnownVoltageDeciV = rec->lastKnownVoltageDeciV;
        rec->offlineSinceMs = 0;
        return true;
    }
    return false;
}

std::vector<HealthAlertEvent> OfflineMonitor::evaluate(PoleRegistry& registry,
                                                       uint32_t nowMs,
                                                       uint32_t nowEpochSec) {
    std::vector<HealthAlertEvent> alerts;

    // First pass: if any Parent Pole has just gone past timeout, grant route-recovery
    // grace to its descendants BEFORE evaluating them so a parent outage never
    // produces premature false Offline alerts for reachable children.
    const auto activeCopy = registry.listByState(PoleRegState::ACTIVE);
    for (const auto& p : activeCopy) {
        if (p.onlineState == PoleOnlineState::ONLINE &&
            p.lastHeartbeatMs > 0 &&
            (nowMs - p.lastHeartbeatMs) >= cfg_.heartbeatTimeoutMs) {
            grantChildrenRecoveryGrace(registry, p.poleId, nowMs);
        }
    }

    // Second pass: transition ONLINE -> CONFIRMED_OFFLINE when both heartbeat timeout
    // and any route-recovery grace window have elapsed without communication.
    for (const auto& snap : activeCopy) {
        PoleRecord* rec = registry.findMutable(snap.poleId);
        if (!rec || rec->state != PoleRegState::ACTIVE) {
            continue;
        }
        if (rec->onlineState != PoleOnlineState::ONLINE || rec->lastHeartbeatMs == 0) {
            continue;
        }
        if (rec->recoveryGraceUntilMs > 0 && nowMs < rec->recoveryGraceUntilMs) {
            continue; // Still inside route recovery grace window
        }
        if ((nowMs - rec->lastHeartbeatMs) < cfg_.heartbeatTimeoutMs) {
            continue;
        }

        rec->onlineState        = PoleOnlineState::CONFIRMED_OFFLINE;
        rec->offlineSinceMs     = nowMs;
        // Clear current live voltages across all 3 phases — stale readings must NOT be presented as live
        rec->currentVoltageValid  = false;
        rec->phaseY.currentValid  = false;
        rec->phaseB.currentValid  = false;

        if (!rec->offlineAlertSent) {
            rec->offlineAlertSent = true;
            HealthAlertEvent ev;
            ev.type                 = HealthAlertType::POLE_OFFLINE;
            ev.poleId               = rec->poleId;
            ev.poleName             = rec->name;
            ev.parentId             = rec->parentId;
            ev.hopCount             = rec->hopCount;
            ev.linkScore            = rec->linkScore;
            ev.lastCommEpochSec     = rec->lastSuccessfulCommEpochSec;
            ev.offlineDurationSec   = (nowMs - rec->lastHeartbeatMs) / 1000UL;
            ev.hasLastKnownVoltage  = rec->lastKnownVoltageValid;
            ev.lastKnownVoltageDeciV = rec->lastKnownVoltageDeciV;
            alerts.push_back(ev);
        }
        (void)nowEpochSec;
    }

    return alerts;
}

} // namespace mscb
