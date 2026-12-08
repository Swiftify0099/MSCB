#pragma once

/**
 * @file pole_registry_store.h
 * @brief Thread-safe, LittleFS-persistent wrapper around PoleRegistry for
 *        ESP32-S3 Gateway (shared safely between Core 0 Telegram & Core 1 Mesh).
 */

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <vector>

#include "gateway_reliability.h"
#include "offline_monitor.h"
#include "pole_registry.h"

namespace mscb {

class PoleRegistryStore {
public:
    PoleRegistryStore();

    bool begin();

    DiscoveryOutcome onDiscoveryReport(const mesh::DiscoveryReportPayload& report, uint32_t nowMs);

    bool registerPendingPole(uint64_t poleId,
                             const std::string& name,
                             const std::string& location,
                             uint64_t selectedParentId,
                             uint32_t epochSec,
                             std::string& outError);

    bool deletePole(uint64_t poleId, uint32_t epochSec, std::string& outError);
    bool restoreDeletedPole(uint64_t poleId, uint32_t epochSec, std::string& outError);
    bool reregisterDeletedPole(uint64_t poleId,
                               const std::string& name,
                               const std::string& location,
                               uint64_t selectedParentId,
                               uint32_t epochSec,
                               std::string& outError);

    bool markPendingNoticeQueued(uint64_t poleId, bool queued, const std::string& failureReason = "");
    bool recordPendingNoticeResult(uint64_t poleId, bool delivered, const std::string& failureReason = "");
    bool markRedetectNoticeQueued(uint64_t poleId, bool queued, const std::string& failureReason = "");
    bool recordRedetectNoticeResult(uint64_t poleId, bool delivered, const std::string& failureReason = "");
    bool markPendingNotified(uint64_t poleId);
    bool markRedetectNotified(uint64_t poleId);
    bool updateRouteAssignLifecycle(uint64_t poleId,
                                    RouteAssignStatus st,
                                    uint32_t routeEpoch,
                                    uint32_t nowMs,
                                    uint8_t attempts,
                                    const std::string& failureReason,
                                    bool unresolved,
                                    bool persistToFlash = false);
    bool confirmRouteAssign(uint64_t poleId,
                            uint32_t routeEpoch,
                            uint32_t nowMs,
                            uint8_t attempts,
                            uint8_t appliedRegState,
                            uint64_t confirmedParentId,
                            const std::vector<uint64_t>& confirmedRouteHops,
                            bool persistToFlash = true);
    bool setRouteAssignCooldown(uint64_t poleId,
                                uint32_t cooldownUntilMs,
                                bool incrementRecoveryCycle = false);

    std::vector<PoleRecord> snapshotAll() const;
    std::vector<PoleRecord> snapshotByState(PoleRegState state) const;
    std::vector<PoleRecord> snapshotChildrenOf(uint64_t parentId, bool activeOnly = true) const;
    std::vector<PoleRecord> snapshotDescendantsOf(uint64_t rootParentId, bool activeOnly = true) const;
    bool updateRelayFeedback(uint64_t poleId, uint32_t seq, uint8_t confirmedRelayState);
    bool recordRelayExecutionFailure(uint64_t poleId, uint32_t seq, uint8_t execStatus);
    bool recordRelayCommandTimeout(uint64_t poleId, uint32_t seq);
    bool recordDispatchedCmdSeq(uint64_t poleId, uint32_t seq);

    // Phase 4 heartbeat, verified communication, offline detection, last-known voltage & schedule persistence
    bool onHeartbeat(const mesh::HeartbeatPayload& hb,
                     uint32_t nowMs,
                     uint32_t nowEpochSec,
                     OfflineMonitor& monitor,
                     bool& outEmitRecovery,
                     HealthAlertEvent& outRecoveryAlert);
    bool onVerifiedCommunication(uint64_t poleId,
                                 uint32_t nowMs,
                                 uint32_t nowEpochSec,
                                 OfflineMonitor& monitor,
                                 bool& outEmitRecovery,
                                 HealthAlertEvent& outRecoveryAlert);
    std::vector<HealthAlertEvent> evaluateOffline(OfflineMonitor& monitor,
                                                  uint32_t nowMs,
                                                  uint32_t nowEpochSec);
    void grantChildrenRecoveryGrace(OfflineMonitor& monitor, uint64_t parentId, uint32_t nowMs);
    bool setPoleSchedule(uint64_t poleId, const PoleSchedule& sched, uint32_t& outAssignedSchedSeq);

    bool findCopy(uint64_t poleId, PoleRecord& outRecord) const;
    bool computeRouteTo(uint64_t targetPoleId, std::vector<uint64_t>& outRouteHops) const;

    size_t countByState(PoleRegState state) const;
    uint32_t persistFailureCount() const;
    bool lastPersistSucceeded() const;
    AtomicLoadStatus lastLoadStatus() const;

private:
    mutable SemaphoreHandle_t mutex_ = nullptr;
    PoleRegistry registry_;
    bool fsMounted_ = false;
    bool lastPersistOk_ = true;
    uint32_t persistFailCount_ = 0;
    AtomicLoadStatus lastLoadStatus_ = AtomicLoadStatus::FRESH_EMPTY;

    bool loadFromFlash();
    bool saveToFlashLocked();
};

} // namespace mscb
