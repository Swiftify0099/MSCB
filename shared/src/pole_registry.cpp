#include "pole_registry.h"

#include <algorithm>
#include <cctype>
#include "secure_mesh.h"
#include "telegram_paginator.h"

namespace mscb {

void PoleRegistry::clear() {
    records_.clear();
}

const PoleRecord* PoleRegistry::find(uint64_t poleId) const {
    for (const auto& r : records_) {
        if (r.poleId == poleId) {
            return &r;
        }
    }
    return nullptr;
}

PoleRecord* PoleRegistry::findMutable(uint64_t poleId) {
    for (auto& r : records_) {
        if (r.poleId == poleId) {
            return &r;
        }
    }
    return nullptr;
}

std::vector<PoleRecord> PoleRegistry::listByState(PoleRegState state) const {
    std::vector<PoleRecord> out;
    for (const auto& r : records_) {
        if (r.state == state) {
            out.push_back(r);
        }
    }
    return out;
}

std::vector<PoleRecord> PoleRegistry::getChildrenOf(uint64_t parentId, bool activeOnly) const {
    std::vector<PoleRecord> out;
    for (const auto& r : records_) {
        if (activeOnly && r.state != PoleRegState::ACTIVE) {
            continue;
        }
        if (r.parentId == parentId) {
            out.push_back(r);
        }
    }
    return out;
}

std::vector<PoleRecord> PoleRegistry::getDescendantsOf(uint64_t rootParentId, bool activeOnly) const {
    std::vector<PoleRecord> out;
    std::vector<uint64_t> queue;
    queue.push_back(rootParentId);

    size_t head = 0;
    while (head < queue.size() && out.size() < records_.size()) {
        const uint64_t curr = queue[head++];
        const auto directChildren = getChildrenOf(curr, activeOnly);
        for (const auto& c : directChildren) {
            // Guard against cycles
            bool already = (c.poleId == rootParentId);
            for (const auto& existing : out) {
                if (existing.poleId == c.poleId) {
                    already = true;
                    break;
                }
            }
            if (!already) {
                out.push_back(c);
                queue.push_back(c.poleId);
            }
        }
    }
    return out;
}

const char* PoleRegistry::relayFeedbackSourceToString(RelayFeedbackSource src) {
    switch (src) {
        case RelayFeedbackSource::HEARTBEAT:         return "HEARTBEAT";
        case RelayFeedbackSource::RELAY_ACK:         return "RELAY_ACK";
        case RelayFeedbackSource::RELAY_UNCONFIGURED: return "RELAY_UNCONFIGURED";
        case RelayFeedbackSource::GPIO_READBACK_FAIL: return "GPIO_READBACK_FAIL";
        case RelayFeedbackSource::CMD_TIMEOUT:       return "CMD_TIMEOUT";
        case RelayFeedbackSource::HEARTBEAT_UNKNOWN: return "HEARTBEAT_UNKNOWN";
        case RelayFeedbackSource::NONE:
        default:                                     return "NONE";
    }
}

std::string PoleRegistry::describeRelayStatusReason(const PoleRecord& rec) {
    if (rec.confirmedRelayState == 1) {
        if (rec.relayFeedbackSource == RelayFeedbackSource::RELAY_ACK) {
            return "Confirmed ON via destination RELAY_ACK (SEQ " +
                   std::to_string(rec.lastAckedRelaySeq) + ", GPIO26 verified)";
        }
        return "Confirmed ON via live Heartbeat telemetry";
    }
    if (rec.confirmedRelayState == 0) {
        if (rec.relayFeedbackSource == RelayFeedbackSource::RELAY_ACK) {
            return "Confirmed OFF via destination RELAY_ACK (SEQ " +
                   std::to_string(rec.lastAckedRelaySeq) + ", GPIO26 verified)";
        }
        return "Confirmed OFF via live Heartbeat telemetry";
    }

    if (rec.relayFeedbackSource == RelayFeedbackSource::RELAY_UNCONFIGURED) {
        return "Destination Pole reported relay polarity UNCONFIRMED (GPIO26 kept disabled)";
    }
    if (rec.relayFeedbackSource == RelayFeedbackSource::GPIO_READBACK_FAIL) {
        return "Destination Pole reported GPIO26 readback/pin failure (physical state unverified)";
    }
    if (rec.relayFeedbackSource == RelayFeedbackSource::CMD_TIMEOUT) {
        return "Last relay command timed out without destination RELAY_ACK (physical state unverified)";
    }
    if (rec.relayFeedbackSource == RelayFeedbackSource::HEARTBEAT_UNKNOWN) {
        return "Pole Heartbeat reported relay state UNKNOWN (GPIO26 not initialized or boot restore failed)";
    }
    if (rec.state == PoleRegState::PENDING) {
        return "Pending registration; awaiting admin approval and activation";
    }
    if (rec.state == PoleRegState::DELETED) {
        return "Pole is Deleted; relay feedback inactive";
    }
    if (rec.onlineState == PoleOnlineState::CONFIRMED_OFFLINE) {
        return "Pole is OFFLINE; physical relay state cannot be confirmed";
    }
    if (!isOperationalForRelay(rec)) {
        return "Route saved in Gateway only; awaiting destination ROUTE_ASSIGN_ACK and first Heartbeat/RELAY_ACK";
    }
    if (!rec.relayUnconfirmedReason.empty() && rec.relayUnconfirmedReason != "NONE") {
        return rec.relayUnconfirmedReason;
    }
    return "Awaiting first Heartbeat telemetry or RELAY_ACK from Pole";
}

bool PoleRegistry::updateRelayFeedback(uint64_t poleId, uint32_t seq, uint8_t confirmedRelayState) {
    PoleRecord* rec = findMutable(poleId);
    if (!rec) return false;
    if (seq < rec->lastCmdSeq) {
        return false;
    }
    if (seq > rec->lastCmdSeq) {
        rec->lastCmdSeq = seq;
    }
    rec->confirmedRelayState = confirmedRelayState;
    if (confirmedRelayState <= 1) {
        rec->lastAckedRelaySeq      = seq;
        rec->relayFeedbackSource    = RelayFeedbackSource::RELAY_ACK;
        rec->relayUnconfirmedReason = "NONE";
    } else {
        rec->relayFeedbackSource    = RelayFeedbackSource::GPIO_READBACK_FAIL;
        rec->relayUnconfirmedReason = "Destination Pole reported UNKNOWN relay state on RELAY_ACK";
    }
    return true;
}

bool PoleRegistry::recordRelayExecutionFailure(uint64_t poleId, uint32_t seq, uint8_t execStatus) {
    PoleRecord* rec = findMutable(poleId);
    if (!rec) return false;
    if (seq > 0 && seq < rec->lastAckedRelaySeq) {
        return false;
    }
    if (seq > rec->lastCmdSeq) {
        rec->lastCmdSeq = seq;
    }
    rec->confirmedRelayState = 2; // UNCONFIRMED / UNKNOWN
    if (execStatus == static_cast<uint8_t>(security::AckExecStatus::RELAY_UNCONFIGURED)) {
        rec->relayFeedbackSource    = RelayFeedbackSource::RELAY_UNCONFIGURED;
        rec->relayUnconfirmedReason = "Destination Pole reported relay polarity UNCONFIRMED (GPIO26 kept disabled)";
    } else {
        rec->relayFeedbackSource    = RelayFeedbackSource::GPIO_READBACK_FAIL;
        rec->relayUnconfirmedReason = "Destination Pole reported GPIO26 readback/pin failure (physical state unverified)";
    }
    return true;
}

bool PoleRegistry::recordRelayCommandTimeout(uint64_t poleId, uint32_t seq) {
    PoleRecord* rec = findMutable(poleId);
    if (!rec) return false;
    if (seq > 0 && seq < rec->lastAckedRelaySeq) {
        return false;
    }
    if (seq > rec->lastCmdSeq) {
        rec->lastCmdSeq = seq;
    }
    rec->confirmedRelayState    = 2; // UNCONFIRMED / UNKNOWN
    rec->relayFeedbackSource    = RelayFeedbackSource::CMD_TIMEOUT;
    rec->relayUnconfirmedReason = "Last relay command timed out without destination RELAY_ACK (physical state unverified)";
    return true;
}

bool PoleRegistry::recordDispatchedCmdSeq(uint64_t poleId, uint32_t seq) {
    PoleRecord* rec = findMutable(poleId);
    if (!rec || seq <= rec->lastCmdSeq) {
        return false;
    }
    rec->lastCmdSeq = seq;
    return true;
}

bool PoleRegistry::updateHeartbeatTelemetry(const mesh::HeartbeatPayload& hb,
                                            uint32_t nowMs,
                                            uint32_t nowEpochSec) {
    PoleRecord* rec = findMutable(hb.poleId);
    if (!rec || rec->state != PoleRegState::ACTIVE) {
        return false;
    }

    if (hb.parentId != 0 && hb.parentId != rec->poleId) {
        const bool parentValid =
            (hb.parentId == mesh::kGatewayNodeId) ||
            (find(hb.parentId) != nullptr && find(hb.parentId)->state == PoleRegState::ACTIVE);
        if (parentValid && !wouldCreateCycle(rec->poleId, hb.parentId)) {
            rec->parentId = hb.parentId;
        }
    }
    rec->hopCount   = hb.hopCount;
    rec->rssi       = hb.parentRssi;
    rec->snrX4      = hb.parentSnrX4;
    rec->linkScore  = hb.linkScore;
    rec->lastSeenMs = nowMs;

    // Ignore older in-flight heartbeats created prior to the newest confirmed RELAY_ACK SEQ
    // so an out-of-order queued heartbeat cannot regress a newly confirmed ON/OFF output.
    if (hb.lastExecutedSeq >= rec->lastAckedRelaySeq && hb.relayState <= 2) {
        rec->confirmedRelayState = hb.relayState;
        if (hb.relayState <= 1) {
            rec->relayFeedbackSource    = RelayFeedbackSource::HEARTBEAT;
            rec->relayUnconfirmedReason = "NONE";
        } else {
            rec->relayFeedbackSource    = RelayFeedbackSource::HEARTBEAT_UNKNOWN;
            rec->relayUnconfirmedReason =
                "Pole Heartbeat reported relay state UNKNOWN (GPIO26 not initialized or boot restore failed)";
        }
    }
    if (hb.lastExecutedSeq > rec->lastCmdSeq) {
        rec->lastCmdSeq = hb.lastExecutedSeq;
    }
    rec->poleTimeValid        = (hb.timeValid != 0);
    rec->currentVoltageStatus = hb.voltageStatus;

    auto updateLastKnownEpoch = [nowEpochSec](uint32_t ageSec) -> uint32_t {
        if (ageSec == 0xFFFFFFFFUL) {
            return nowEpochSec;
        }
        return (nowEpochSec > ageSec) ? (nowEpochSec - ageSec) : nowEpochSec;
    };

    if (hb.voltageStatus == static_cast<uint8_t>(mesh::VoltageSensorStatus::VALID)) {
        rec->currentVoltageValid      = true;
        rec->currentVoltageDeciV      = hb.voltageDeciV;
        rec->currentVoltageEpochSec   = nowEpochSec;
        rec->lastKnownVoltageValid    = true;
        rec->lastKnownVoltageDeciV    = hb.voltageDeciV;
        rec->lastKnownVoltageEpochSec = updateLastKnownEpoch(hb.lastValidVoltAgeSec);
    } else {
        rec->currentVoltageValid = false;
        rec->currentVoltageDeciV = 0;
    }

    auto applySubPhase = [&](PhaseVoltageTelemetry& phase,
                             uint8_t status,
                             uint16_t deciV,
                             uint32_t ageSec) {
        phase.currentStatus = status;
        if (status == static_cast<uint8_t>(mesh::VoltageSensorStatus::VALID)) {
            phase.currentValid      = true;
            phase.currentDeciV      = deciV;
            phase.currentEpochSec   = nowEpochSec;
            phase.lastKnownValid    = true;
            phase.lastKnownDeciV    = deciV;
            phase.lastKnownEpochSec = updateLastKnownEpoch(ageSec);
        } else {
            phase.currentValid = false;
            phase.currentDeciV = 0;
        }
    };

    if (hb.hasThreePhaseExt) {
        rec->threePhaseTelemetrySeen = true;
        applySubPhase(rec->phaseY, hb.yVoltageStatus, hb.yVoltageDeciV, hb.yLastValidVoltAgeSec);
        applySubPhase(rec->phaseB, hb.bVoltageStatus, hb.bVoltageDeciV, hb.bLastValidVoltAgeSec);
    } else {
        // Legacy 34-byte heartbeat: NEVER copy R into Y/B; mark live Y/B unavailable/uncalibrated
        rec->phaseY.currentValid  = false;
        rec->phaseY.currentDeciV  = 0;
        rec->phaseY.currentStatus = static_cast<uint8_t>(mesh::VoltageSensorStatus::UNCALIBRATED);
        rec->phaseB.currentValid  = false;
        rec->phaseB.currentDeciV  = 0;
        rec->phaseB.currentStatus = static_cast<uint8_t>(mesh::VoltageSensorStatus::UNCALIBRATED);
    }
    return true;
}

bool PoleRegistry::setPoleSchedule(uint64_t poleId, const PoleSchedule& sched, uint32_t nextSchedSeq) {
    PoleRecord* rec = findMutable(poleId);
    if (!rec || rec->state != PoleRegState::ACTIVE) {
        return false;
    }
    rec->schedule = sched;
    rec->schedule.scheduleSeq = nextSchedSeq;
    return true;
}

void PoleRegistry::applyReportMetrics(PoleRecord& rec,
                                      const mesh::DiscoveryReportPayload& report,
                                      uint32_t nowMs) {
    rec.recommendedParentId = report.selectedParentId != 0
        ? report.selectedParentId
        : mesh::kGatewayNodeId;
    rec.backupParentId = report.backupParentId;
    rec.hopCount       = report.hopCount;
    rec.rssi           = report.parentRssi;
    rec.snrX4          = report.parentSnrX4;
    rec.linkScore      = report.parentLinkScore;
    rec.pathScore      = report.pathScore;
    rec.lastSeenMs     = nowMs;

    rec.candidates.clear();
    for (uint8_t i = 0; i < report.candidateCount && i < mesh::kMaxCandidatesInRpt; ++i) {
        CandidateParentInfo c;
        c.nodeId    = report.candidates[i].nodeId;
        c.hopCount  = report.candidates[i].hopCount;
        c.linkScore = report.candidates[i].linkScore;
        c.rssi      = report.candidates[i].rssi;
        c.snrX4     = report.candidates[i].snrX4;
        rec.candidates.push_back(c);
    }
}

DiscoveryOutcome PoleRegistry::onDiscoveryReport(const mesh::DiscoveryReportPayload& report,
                                                 uint32_t nowMs) {
    if (report.poleId <= mesh::kGatewayNodeId) {
        return DiscoveryOutcome::IGNORED_INVALID;
    }

    PoleRecord* existing = findMutable(report.poleId);
    if (existing == nullptr) {
        PoleRecord rec;
        rec.poleId = report.poleId;
        rec.state = PoleRegState::PENDING;
        rec.parentId = report.selectedParentId != 0
            ? report.selectedParentId
            : mesh::kGatewayNodeId;
        rec.confirmedRelayState    = 2;
        rec.lastAckedRelaySeq      = 0;
        rec.relayFeedbackSource    = RelayFeedbackSource::NONE;
        rec.relayUnconfirmedReason = "Pending registration; awaiting admin approval and activation";
        applyReportMetrics(rec, report, nowMs);
        records_.push_back(rec);
        return DiscoveryOutcome::NEW_PENDING;
    }

    applyReportMetrics(*existing, report, nowMs);

    switch (existing->state) {
        case PoleRegState::PENDING: {
            const uint64_t reportedParent = report.selectedParentId;
            if (reportedParent != 0 && reportedParent != existing->poleId) {
                const bool parentValid =
                    (reportedParent == mesh::kGatewayNodeId) ||
                    (find(reportedParent) != nullptr &&
                     find(reportedParent)->state == PoleRegState::ACTIVE);
                if (parentValid && !wouldCreateCycle(existing->poleId, reportedParent)) {
                    existing->parentId = reportedParent;
                }
            }
            return DiscoveryOutcome::UPDATED_PENDING;
        }

        case PoleRegState::ACTIVE: {
            // Update active routing parent if the Pole recovered via a valid loop-free active parent
            const uint64_t reportedParent = report.selectedParentId;
            if (reportedParent != 0 && reportedParent != existing->poleId) {
                const bool parentValid =
                    (reportedParent == mesh::kGatewayNodeId) ||
                    (find(reportedParent) != nullptr &&
                     find(reportedParent)->state == PoleRegState::ACTIVE);
                if (parentValid && !wouldCreateCycle(existing->poleId, reportedParent)) {
                    existing->parentId = reportedParent;
                }
            }
            return DiscoveryOutcome::UPDATED_ACTIVE;
        }

        case PoleRegState::DELETED:
            // Preserve DELETED state — NEVER automatically re-activate!
            existing->redetectedAfterDelete = true;
            return DiscoveryOutcome::REDETECTED_DELETED;
    }
    return DiscoveryOutcome::IGNORED_INVALID;
}

bool PoleRegistry::validateNameAndLocation(const std::string& name,
                                           const std::string& location,
                                           std::string& outError) const {
    if (!telegram::TelegramPaginator::isValidUtf8(name) ||
        name.empty() ||
        telegram::TelegramPaginator::utf8CharCount(name) > kMaxPoleNameLen ||
        name.size() > kMaxPoleNameBytes) {
        outError = "Pole Name must be 1-32 valid UTF-8 characters.";
        return false;
    }
    if (!telegram::TelegramPaginator::isValidUtf8(location) ||
        location.empty() ||
        telegram::TelegramPaginator::utf8CharCount(location) > kMaxPoleLocationLen ||
        location.size() > kMaxPoleLocationBytes) {
        outError = "Pole Location must be 1-48 valid UTF-8 characters.";
        return false;
    }
    for (unsigned char ch : name) {
        if (ch < 0x20 || ch == 0x7F) {
            outError = "Pole Name contains invalid control characters.";
            return false;
        }
    }
    for (unsigned char ch : location) {
        if (ch < 0x20 || ch == 0x7F) {
            outError = "Pole Location contains invalid control characters.";
            return false;
        }
    }
    return true;
}

bool PoleRegistry::wouldCreateCycle(uint64_t poleId, uint64_t candidateParentId) const {
    if (candidateParentId == poleId) {
        return true;
    }
    uint64_t curr = candidateParentId;
    size_t steps = 0;
    while (curr != mesh::kGatewayNodeId && curr != 0) {
        if (curr == poleId) {
            return true;
        }
        const PoleRecord* parentRec = find(curr);
        if (parentRec == nullptr) {
            break;
        }
        curr = parentRec->parentId;
        if (++steps > records_.size() + 2) {
            return true;
        }
    }
    return false;
}

bool PoleRegistry::validateParentChoice(uint64_t poleId,
                                        uint64_t parentId,
                                        std::string& outError) const {
    if (parentId == mesh::kGatewayNodeId) {
        return true;
    }
    if (parentId == poleId) {
        outError = "A Pole cannot be its own Parent.";
        return false;
    }
    const PoleRecord* parentRec = find(parentId);
    if (parentRec == nullptr || parentRec->state != PoleRegState::ACTIVE) {
        outError = "Selected Parent must be Gateway or an Active Registered Pole.";
        return false;
    }
    if (wouldCreateCycle(poleId, parentId)) {
        outError = "Selected Parent would create a routing loop.";
        return false;
    }
    return true;
}

void PoleRegistry::resetRouteAssignPending(PoleRecord& rec) {
    rec.routeAssignStatus               = RouteAssignStatus::QUEUED;
    rec.pendingRouteAssignUnresolved    = true;
    rec.routeAssignLastFailure          = "NONE";
    rec.confirmedRegState               = 0xFF;
    rec.confirmedParentId               = 0;
    rec.confirmedRouteHops.clear();
    rec.routeAssignRetryCooldownUntilMs = 0;
    rec.routeAssignRecoveryCycles       = 0;
}

bool PoleRegistry::registerPendingPole(uint64_t poleId,
                                       const std::string& name,
                                       const std::string& location,
                                       uint64_t selectedParentId,
                                       uint32_t epochSec,
                                       std::string& outError) {
    PoleRecord* rec = findMutable(poleId);
    if (rec == nullptr) {
        outError = "Pole ID not found in registry.";
        return false;
    }
    if (rec->state == PoleRegState::ACTIVE) {
        outError = "Duplicate protection: Pole is already Active.";
        return false;
    }
    if (rec->state == PoleRegState::DELETED) {
        outError = "Pole is Marked Deleted. Use Restore or Re-register from Deleted Poles.";
        return false;
    }
    if (!validateNameAndLocation(name, location, outError)) {
        return false;
    }
    if (!validateParentChoice(poleId, selectedParentId, outError)) {
        return false;
    }

    rec->name                          = name;
    rec->location                      = location;
    rec->parentId                      = selectedParentId;
    rec->state                         = PoleRegState::ACTIVE;
    rec->registeredEpochSec            = epochSec;
    rec->deletedEpochSec               = 0;
    rec->redetectedAfterDelete         = false;
    rec->pendingNotified               = false;
    rec->redetectNotified              = false;
    rec->pendingNoticeQueued           = false;
    rec->redetectNoticeQueued          = false;
    rec->confirmedRelayState           = 2;
    rec->lastAckedRelaySeq             = 0;
    rec->relayFeedbackSource           = RelayFeedbackSource::NONE;
    rec->relayUnconfirmedReason        = "Registration saved in Gateway; awaiting ROUTE_ASSIGN_ACK and first Heartbeat telemetry";
    rec->routeAssignOrigin             = PoleRouteOrigin::NEW_REGISTER;
    resetRouteAssignPending(*rec);
    return true;
}

bool PoleRegistry::deletePole(uint64_t poleId, uint32_t epochSec, std::string& outError) {
    PoleRecord* rec = findMutable(poleId);
    if (rec == nullptr) {
        outError = "Pole ID not found.";
        return false;
    }
    if (rec->state == PoleRegState::DELETED) {
        outError = "Pole is already Deleted.";
        return false;
    }

    // Protect downstream Active route tree: never allow deleting a parent with active
    // descendants (would orphan routes or risk unintended cascade deletes).
    const auto activeDescendants = getDescendantsOf(poleId, true);
    if (!activeDescendants.empty()) {
        outError = "Cannot delete Pole while " + std::to_string(activeDescendants.size()) +
                   " active downstream child/descendant Pole(s) depend on it. Re-parent or delete child Poles first.";
        return false;
    }

    rec->state                           = PoleRegState::DELETED;
    rec->deletedEpochSec                 = epochSec;
    rec->redetectedAfterDelete           = false;
    rec->pendingNotified                 = false;
    rec->redetectNotified                = false;
    rec->pendingNoticeQueued             = false;
    rec->redetectNoticeQueued            = false;
    rec->redetectNoticeDeliveryAttempted = false;
    rec->redetectNoticeDelivered         = false;
    rec->redetectNoticeLastFailure       = "NONE";
    rec->redetectNoticeRetryCount        = 0;
    rec->confirmedRelayState             = 2;
    rec->relayFeedbackSource             = RelayFeedbackSource::NONE;
    rec->relayUnconfirmedReason          = "Pole is Deleted; relay feedback inactive";
    rec->routeAssignOrigin               = PoleRouteOrigin::DELETE;
    resetRouteAssignPending(*rec);
    return true;
}

bool PoleRegistry::restoreDeletedPole(uint64_t poleId, uint32_t epochSec, std::string& outError) {
    PoleRecord* rec = findMutable(poleId);
    if (rec == nullptr) {
        outError = "Pole ID not found.";
        return false;
    }
    if (rec->state == PoleRegState::ACTIVE) {
        outError = "Duplicate protection: Pole is already Active.";
        return false;
    }
    if (rec->state != PoleRegState::DELETED) {
        outError = "Only Deleted Poles can be restored.";
        return false;
    }

    uint64_t targetParent = rec->parentId;
    std::string dummyErr;
    if (!validateParentChoice(poleId, targetParent, dummyErr)) {
        // Fallback to best currently detected valid parent or Gateway
        if (validateParentChoice(poleId, rec->recommendedParentId, dummyErr)) {
            targetParent = rec->recommendedParentId;
        } else {
            targetParent = mesh::kGatewayNodeId;
        }
    }

    if (rec->name.empty() || rec->location.empty()) {
        outError = "Previous registration details incomplete; use Re-register.";
        return false;
    }

    rec->parentId                      = targetParent;
    rec->state                         = PoleRegState::ACTIVE;
    rec->registeredEpochSec            = epochSec;
    rec->deletedEpochSec               = 0;
    rec->redetectedAfterDelete         = false;
    rec->pendingNotified               = false;
    rec->redetectNotified              = false;
    rec->pendingNoticeQueued           = false;
    rec->redetectNoticeQueued          = false;
    rec->confirmedRelayState           = 2;
    rec->lastAckedRelaySeq             = 0;
    rec->relayFeedbackSource           = RelayFeedbackSource::NONE;
    rec->relayUnconfirmedReason        = "Restore saved in Gateway; awaiting ROUTE_ASSIGN_ACK and first Heartbeat telemetry";
    rec->routeAssignOrigin             = PoleRouteOrigin::RESTORE;
    resetRouteAssignPending(*rec);
    return true;
}

bool PoleRegistry::reregisterDeletedPole(uint64_t poleId,
                                         const std::string& name,
                                         const std::string& location,
                                         uint64_t selectedParentId,
                                         uint32_t epochSec,
                                         std::string& outError) {
    PoleRecord* rec = findMutable(poleId);
    if (rec == nullptr) {
        outError = "Pole ID not found.";
        return false;
    }
    if (rec->state == PoleRegState::ACTIVE) {
        outError = "Duplicate protection: Pole is already Active.";
        return false;
    }
    if (rec->state != PoleRegState::DELETED) {
        outError = "Only Deleted Poles can be re-registered via this path.";
        return false;
    }
    if (!validateNameAndLocation(name, location, outError)) {
        return false;
    }
    if (!validateParentChoice(poleId, selectedParentId, outError)) {
        return false;
    }

    rec->name                          = name;
    rec->location                      = location;
    rec->parentId                      = selectedParentId;
    rec->state                         = PoleRegState::ACTIVE;
    rec->registeredEpochSec            = epochSec;
    rec->deletedEpochSec               = 0;
    rec->redetectedAfterDelete         = false;
    rec->pendingNotified               = false;
    rec->redetectNotified              = false;
    rec->pendingNoticeQueued           = false;
    rec->redetectNoticeQueued          = false;
    rec->confirmedRelayState           = 2;
    rec->lastAckedRelaySeq             = 0;
    rec->relayFeedbackSource           = RelayFeedbackSource::NONE;
    rec->relayUnconfirmedReason        = "Re-registration saved in Gateway; awaiting ROUTE_ASSIGN_ACK and first Heartbeat telemetry";
    rec->routeAssignOrigin             = PoleRouteOrigin::REREGISTER;
    resetRouteAssignPending(*rec);
    return true;
}

bool PoleRegistry::markPendingNoticeQueued(uint64_t poleId,
                                           bool queued,
                                           const std::string& failureReason) {
    PoleRecord* rec = findMutable(poleId);
    if (!rec) return false;
    rec->pendingNoticeQueued = queued;
    if (!queued && !failureReason.empty()) {
        rec->pendingNoticeLastFailure = failureReason;
    }
    return true;
}

bool PoleRegistry::recordPendingNoticeResult(uint64_t poleId,
                                             bool delivered,
                                             const std::string& failureReason) {
    PoleRecord* rec = findMutable(poleId);
    if (!rec) return false;
    rec->pendingNoticeDeliveryAttempted = true;
    rec->pendingNoticeQueued            = false;
    if (delivered) {
        rec->pendingNoticeDelivered   = true;
        rec->pendingNotified          = true;
        rec->pendingNoticeLastFailure = "NONE";
    } else {
        ++rec->pendingNoticeRetryCount;
        rec->pendingNoticeLastFailure = failureReason.empty() ? "TELEGRAM_SEND_FAILED" : failureReason;
    }
    return true;
}

bool PoleRegistry::markRedetectNoticeQueued(uint64_t poleId,
                                            bool queued,
                                            const std::string& failureReason) {
    PoleRecord* rec = findMutable(poleId);
    if (!rec) return false;
    rec->redetectNoticeQueued = queued;
    if (!queued && !failureReason.empty()) {
        rec->redetectNoticeLastFailure = failureReason;
    }
    return true;
}

bool PoleRegistry::recordRedetectNoticeResult(uint64_t poleId,
                                              bool delivered,
                                              const std::string& failureReason) {
    PoleRecord* rec = findMutable(poleId);
    if (!rec) return false;
    rec->redetectNoticeDeliveryAttempted = true;
    rec->redetectNoticeQueued            = false;
    if (delivered) {
        rec->redetectNoticeDelivered   = true;
        rec->redetectNotified          = true;
        rec->redetectNoticeLastFailure = "NONE";
    } else {
        ++rec->redetectNoticeRetryCount;
        rec->redetectNoticeLastFailure = failureReason.empty() ? "TELEGRAM_SEND_FAILED" : failureReason;
    }
    return true;
}

bool PoleRegistry::markPendingNotified(uint64_t poleId) {
    return recordPendingNoticeResult(poleId, true, "");
}

bool PoleRegistry::markRedetectNotified(uint64_t poleId) {
    return recordRedetectNoticeResult(poleId, true, "");
}

const char* PoleRegistry::routeAssignStatusToString(RouteAssignStatus st) {
    switch (st) {
        case RouteAssignStatus::NONE:                  return "NONE";
        case RouteAssignStatus::QUEUED:                return "QUEUED";
        case RouteAssignStatus::LOCAL_TX_OK:           return "LOCAL_TX_OK";
        case RouteAssignStatus::LOCAL_TX_FAIL:         return "LOCAL_TX_FAIL";
        case RouteAssignStatus::DESTINATION_CONFIRMED: return "DESTINATION_CONFIRMED";
        case RouteAssignStatus::TIMED_OUT:             return "TIMED_OUT";
        case RouteAssignStatus::QUEUE_FULL_REJECTED:   return "QUEUE_FULL_REJECTED";
        case RouteAssignStatus::BUILD_FAILED:          return "BUILD_FAILED";
        default:                                       return "UNKNOWN";
    }
}

bool PoleRegistry::isOperationalForRelay(const PoleRecord& rec, std::string* outReason) {
    if (rec.state != PoleRegState::ACTIVE) {
        if (outReason) {
            *outReason = "Pole is not Active in Gateway Registry.";
        }
        return false;
    }
    if (rec.pendingRouteAssignUnresolved) {
        if (outReason) {
            if (rec.routeAssignOrigin == PoleRouteOrigin::REREGISTER) {
                *outReason = "Re-registration saved in Gateway only \xe2\x80\x94 awaiting destination Pole ROUTE_ASSIGN_ACK.";
            } else if (rec.routeAssignOrigin == PoleRouteOrigin::NEW_REGISTER) {
                *outReason = "Registration saved in Gateway only \xe2\x80\x94 awaiting destination Pole ROUTE_ASSIGN_ACK.";
            } else if (rec.routeAssignOrigin == PoleRouteOrigin::RESTORE) {
                *outReason = "Restore saved in Gateway only \xe2\x80\x94 awaiting destination Pole ROUTE_ASSIGN_ACK.";
            } else {
                *outReason = "Route assignment unresolved \xe2\x80\x94 awaiting destination Pole ROUTE_ASSIGN_ACK.";
            }
        }
        return false;
    }
    if (rec.routeAssignOrigin != PoleRouteOrigin::TOPOLOGY &&
        rec.routeAssignStatus != RouteAssignStatus::DESTINATION_CONFIRMED &&
        rec.routeAssignStatus != RouteAssignStatus::NONE) {
        if (outReason) {
            *outReason = "Destination Pole has not confirmed activation/route assignment.";
        }
        return false;
    }
    if (outReason) {
        outReason->clear();
    }
    return true;
}

bool PoleRegistry::canOperateRelay(uint64_t poleId, std::string* outReason) const {
    const PoleRecord* rec = find(poleId);
    if (!rec) {
        if (outReason) {
            *outReason = "Pole ID not found in registry.";
        }
        return false;
    }
    return isOperationalForRelay(*rec, outReason);
}

bool PoleRegistry::updateRouteAssignLifecycle(uint64_t poleId,
                                              RouteAssignStatus st,
                                              uint32_t routeEpoch,
                                              uint32_t nowMs,
                                              uint8_t attempts,
                                              const std::string& failureReason,
                                              bool unresolved) {
    PoleRecord* rec = findMutable(poleId);
    if (!rec) return false;
    rec->routeAssignStatus            = st;
    if (routeEpoch != 0) {
        rec->routeEpoch = routeEpoch;
    }
    if (st == RouteAssignStatus::LOCAL_TX_OK || st == RouteAssignStatus::LOCAL_TX_FAIL) {
        rec->lastRouteAssignTxMs = nowMs;
    } else if (st == RouteAssignStatus::DESTINATION_CONFIRMED) {
        rec->lastRouteAssignAckMs = nowMs;
    }
    rec->routeAssignTxAttempts        = attempts;
    rec->routeAssignLastFailure       = failureReason.empty() ? "NONE" : failureReason;
    rec->pendingRouteAssignUnresolved = unresolved;
    return true;
}

bool PoleRegistry::confirmRouteAssign(uint64_t poleId,
                                        uint32_t routeEpoch,
                                        uint32_t nowMs,
                                        uint8_t attempts,
                                        uint8_t appliedRegState,
                                        uint64_t confirmedParentId,
                                        const std::vector<uint64_t>& confirmedRouteHops) {
    PoleRecord* rec = findMutable(poleId);
    if (!rec) return false;
    if (rec->state != PoleRegState::DELETED &&
        rec->routeAssignOrigin != PoleRouteOrigin::REREGISTER &&
        confirmedParentId != 0 &&
        confirmedParentId != poleId) {
        std::string dummyErr;
        if (validateParentChoice(poleId, confirmedParentId, dummyErr)) {
            rec->parentId = confirmedParentId;
        }
    }
    std::vector<uint64_t> effectiveHops = confirmedRouteHops;
    if (rec->state != PoleRegState::DELETED) {
        std::vector<uint64_t> computed;
        if (computeRouteTo(poleId, computed) && !computed.empty()) {
            effectiveHops = std::move(computed);
        }
    }
    rec->routeAssignStatus            = RouteAssignStatus::DESTINATION_CONFIRMED;
    if (routeEpoch != 0) {
        rec->routeEpoch = routeEpoch;
    }
    rec->lastRouteAssignAckMs            = nowMs;
    rec->routeAssignTxAttempts           = attempts;
    rec->routeAssignLastFailure          = "NONE";
    rec->pendingRouteAssignUnresolved    = false;
    rec->routeAssignOrigin               = PoleRouteOrigin::TOPOLOGY;
    rec->confirmedRegState               = appliedRegState;
    rec->confirmedParentId               = confirmedParentId;
    rec->confirmedRouteHops              = effectiveHops;
    rec->routeAssignRetryCooldownUntilMs = 0;
    rec->routeAssignRecoveryCycles       = 0;
    if (rec->state != PoleRegState::DELETED &&
        rec->confirmedRelayState == 2 &&
        rec->relayFeedbackSource == RelayFeedbackSource::NONE) {
        rec->relayUnconfirmedReason = "Route confirmed via ROUTE_ASSIGN_ACK; awaiting first Heartbeat telemetry or RELAY_ACK";
    }
    return true;
}

bool PoleRegistry::setRouteAssignCooldown(uint64_t poleId,
                                          uint32_t cooldownUntilMs,
                                          bool incrementRecoveryCycle) {
    PoleRecord* rec = findMutable(poleId);
    if (!rec) return false;
    rec->routeAssignRetryCooldownUntilMs = cooldownUntilMs;
    if (incrementRecoveryCycle && rec->routeAssignRecoveryCycles < 250) {
        ++rec->routeAssignRecoveryCycles;
    }
    return true;
}

bool PoleRegistry::computeRouteTo(uint64_t targetPoleId, std::vector<uint64_t>& outRouteHops) const {
    outRouteHops.clear();
    const PoleRecord* target = find(targetPoleId);
    if (!target) {
        return false;
    }

    std::vector<uint64_t> reversed;
    uint64_t curr = targetPoleId;
    size_t depth = 0;

    while (curr != mesh::kGatewayNodeId && curr != 0) {
        if (depth >= mesh::kMaxMeshHops) {
            return false;
        }
        const PoleRecord* rec = find(curr);
        if (!rec) {
            return false;
        }
        // Prevent routing through a Deleted intermediate parent
        if (curr != targetPoleId && rec->state != PoleRegState::ACTIVE) {
            return false;
        }
        reversed.push_back(curr);
        curr = rec->parentId;
        ++depth;
    }

    if (curr != mesh::kGatewayNodeId || reversed.empty()) {
        return false;
    }

    outRouteHops.assign(reversed.rbegin(), reversed.rend());
    return true;
}

void PoleRegistry::loadRecords(std::vector<PoleRecord>&& records) {
    records_.clear();
    // Enforce uniqueness by poleId during load
    for (auto& rec : records) {
        if (rec.poleId <= mesh::kGatewayNodeId) {
            continue;
        }
        if (find(rec.poleId) == nullptr) {
            records_.push_back(std::move(rec));
        }
    }
}

} // namespace mscb
