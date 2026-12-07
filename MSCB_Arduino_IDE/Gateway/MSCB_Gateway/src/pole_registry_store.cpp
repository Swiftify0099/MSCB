#include "pole_registry_store.h"

#include <ArduinoJson.h>
#include <LittleFS.h>

namespace mscb {

namespace {
constexpr char kRegistryFilePath[] = "/mscb_poles.json";
constexpr char kRegistryTempPath[] = "/mscb_poles.tmp";
} // namespace

PoleRegistryStore::PoleRegistryStore() {
    mutex_ = xSemaphoreCreateMutex();
}

bool PoleRegistryStore::begin() {
    if (!LittleFS.begin(true)) {
        Serial.println("[Registry] ERROR: Failed to mount LittleFS; registry persistence unavailable.");
        fsMounted_ = false;
        lastPersistOk_ = false;
        ++persistFailCount_;
        return false;
    }
    fsMounted_ = true;
    const bool loaded = loadFromFlash();
    lastPersistOk_ = loaded;
    Serial.printf("[Registry] Loaded %u pole records from LittleFS (active=%u, pending=%u, deleted=%u, load_ok=%s).\n",
                  static_cast<unsigned>(registry_.count()),
                  static_cast<unsigned>(countByState(PoleRegState::ACTIVE)),
                  static_cast<unsigned>(countByState(PoleRegState::PENDING)),
                  static_cast<unsigned>(countByState(PoleRegState::DELETED)),
                  loaded ? "YES" : "NO");
    return loaded;
}

bool PoleRegistryStore::loadFromFlash() {
    if (!fsMounted_ || !LittleFS.exists(kRegistryFilePath)) {
        return true;
    }
    File f = LittleFS.open(kRegistryFilePath, "r");
    if (!f) {
        return false;
    }

    const size_t fileSize = f.size();
    if (fileSize == 0) {
        f.close();
        return true;
    }

    // Dynamic capacity scaled to persisted JSON size
    DynamicJsonDocument doc(fileSize * 2 + 2048);
    const DeserializationError err = deserializeJson(doc, f);
    f.close();
    if (err) {
        Serial.printf("[Registry] ERROR: Corrupt registry JSON (%s); starting empty.\n", err.c_str());
        return false;
    }

    JsonArray arr = doc["poles"].as<JsonArray>();
    if (arr.isNull()) {
        return true;
    }

    std::vector<PoleRecord> loaded;
    for (JsonObject obj : arr) {
        PoleRecord rec;
        const char* idHex = obj["id"] | "";
        if (!mesh::parseNodeId(idHex, rec.poleId)) {
            continue;
        }
        rec.name     = obj["name"] | "";
        rec.location = obj["loc"]  | "";
        rec.state    = static_cast<PoleRegState>(obj["st"] | 0);

        const char* parentHex = obj["parent"] | "GATEWAY";
        if (!mesh::parseNodeId(parentHex, rec.parentId)) {
            rec.parentId = mesh::kGatewayNodeId;
        }
        const char* recParentHex = obj["rec_parent"] | "GATEWAY";
        if (!mesh::parseNodeId(recParentHex, rec.recommendedParentId)) {
            rec.recommendedParentId = rec.parentId;
        }
        const char* bkpHex = obj["bkp_parent"] | "";
        if (!mesh::parseNodeId(bkpHex, rec.backupParentId)) {
            rec.backupParentId = 0;
        }

        rec.hopCount              = obj["hops"] | 0xFF;
        rec.rssi                  = obj["rssi"] | -127;
        rec.snrX4                 = obj["snr4"] | 0;
        rec.linkScore             = obj["lscore"] | 0;
        rec.pathScore             = obj["pscore"] | 0;
        rec.registeredEpochSec    = obj["reg_ts"] | 0;
        rec.deletedEpochSec       = obj["del_ts"] | 0;
        rec.lastCmdSeq            = obj["seq"] | 0;
        rec.confirmedRelayState   = obj["relay"] | 2;
        rec.lastKnownVoltageValid = obj["lkv_ok"] | false;
        rec.lastKnownVoltageDeciV = obj["lkv_dv"] | 0;
        rec.lastKnownVoltageEpochSec = obj["lkv_ts"] | 0;
        rec.lastSuccessfulCommEpochSec = obj["last_ok"] | 0;
        rec.schedule.enabled      = obj["sch_en"] | false;
        rec.schedule.onHour       = obj["sch_oh"] | 18;
        rec.schedule.onMinute     = obj["sch_om"] | 0;
        rec.schedule.offHour      = obj["sch_fh"] | 6;
        rec.schedule.offMinute    = obj["sch_fm"] | 0;
        rec.schedule.scheduleSeq  = obj["sch_sq"] | 0;
        rec.redetectedAfterDelete = obj["redet"] | false;
        loaded.push_back(std::move(rec));
    }

    xSemaphoreTake(mutex_, portMAX_DELAY);
    registry_.loadRecords(std::move(loaded));
    xSemaphoreGive(mutex_);
    return true;
}

bool PoleRegistryStore::saveToFlashLocked() {
    if (!fsMounted_) {
        ++persistFailCount_;
        lastPersistOk_ = false;
        return false;
    }
    const auto& all = registry_.all();
    DynamicJsonDocument doc(all.size() * 384 + 1024);
    doc["version"] = 2;
    JsonArray arr = doc.createNestedArray("poles");
    for (const auto& r : all) {
        JsonObject obj = arr.createNestedObject();
        obj["id"]         = mesh::formatNodeId(r.poleId).c_str();
        obj["name"]       = r.name.c_str();
        obj["loc"]        = r.location.c_str();
        obj["st"]         = static_cast<uint8_t>(r.state);
        obj["parent"]     = mesh::formatNodeId(r.parentId).c_str();
        obj["rec_parent"] = mesh::formatNodeId(r.recommendedParentId).c_str();
        if (r.backupParentId != 0) {
            obj["bkp_parent"] = mesh::formatNodeId(r.backupParentId).c_str();
        }
        obj["hops"]   = r.hopCount;
        obj["rssi"]   = r.rssi;
        obj["snr4"]   = r.snrX4;
        obj["lscore"] = r.linkScore;
        obj["pscore"] = r.pathScore;
        obj["reg_ts"] = r.registeredEpochSec;
        obj["del_ts"] = r.deletedEpochSec;
        obj["seq"]    = r.lastCmdSeq;
        obj["relay"]  = r.confirmedRelayState;
        obj["lkv_ok"] = r.lastKnownVoltageValid;
        obj["lkv_dv"] = r.lastKnownVoltageDeciV;
        obj["lkv_ts"] = r.lastKnownVoltageEpochSec;
        obj["last_ok"] = r.lastSuccessfulCommEpochSec;
        obj["sch_en"] = r.schedule.enabled;
        obj["sch_oh"] = r.schedule.onHour;
        obj["sch_om"] = r.schedule.onMinute;
        obj["sch_fh"] = r.schedule.offHour;
        obj["sch_fm"] = r.schedule.offMinute;
        obj["sch_sq"] = r.schedule.scheduleSeq;
        obj["redet"]  = r.redetectedAfterDelete;
    }

    if (doc.overflowed()) {
        ++persistFailCount_;
        lastPersistOk_ = false;
        Serial.println("[Registry] ERROR: JSON document overflowed during LittleFS save.");
        return false;
    }

    File tmp = LittleFS.open(kRegistryTempPath, "w");
    if (!tmp) {
        ++persistFailCount_;
        lastPersistOk_ = false;
        return false;
    }
    const size_t written = serializeJson(doc, tmp);
    tmp.flush();
    tmp.close();
    if (written == 0) {
        LittleFS.remove(kRegistryTempPath);
        ++persistFailCount_;
        lastPersistOk_ = false;
        return false;
    }
    if (LittleFS.exists(kRegistryFilePath) && !LittleFS.remove(kRegistryFilePath)) {
        ++persistFailCount_;
        lastPersistOk_ = false;
        return false;
    }
    if (!LittleFS.rename(kRegistryTempPath, kRegistryFilePath)) {
        ++persistFailCount_;
        lastPersistOk_ = false;
        return false;
    }
    lastPersistOk_ = true;
    return true;
}

DiscoveryOutcome PoleRegistryStore::onDiscoveryReport(const mesh::DiscoveryReportPayload& report,
                                                      uint32_t nowMs) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const PoleRecord* prev = registry_.find(report.poleId);
    const uint64_t prevParent = prev ? prev->parentId : 0;
    const bool prevRedetect   = prev ? prev->redetectedAfterDelete : false;

    const DiscoveryOutcome outcome = registry_.onDiscoveryReport(report, nowMs);
    const PoleRecord* after = registry_.find(report.poleId);

    const bool shouldPersist =
        (outcome == DiscoveryOutcome::NEW_PENDING) ||
        (outcome == DiscoveryOutcome::REDETECTED_DELETED && !prevRedetect) ||
        (outcome == DiscoveryOutcome::UPDATED_ACTIVE && after && after->parentId != prevParent);

    if (shouldPersist) {
        if (!saveToFlashLocked()) {
            Serial.printf("[Registry] ERROR: Failed to persist discovery record for %s to LittleFS!\n",
                          mesh::formatNodeId(report.poleId).c_str());
        }
    }
    xSemaphoreGive(mutex_);
    return outcome;
}

bool PoleRegistryStore::registerPendingPole(uint64_t poleId,
                                            const std::string& name,
                                            const std::string& location,
                                            uint64_t selectedParentId,
                                            uint32_t epochSec,
                                            std::string& outError) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    std::vector<PoleRecord> backup = registry_.all();
    bool ok = registry_.registerPendingPole(poleId, name, location, selectedParentId, epochSec, outError);
    if (ok && !saveToFlashLocked()) {
        registry_.loadRecords(std::move(backup));
        outError = "Failed to persist Pole registration to LittleFS; registration NOT saved.";
        ok = false;
        Serial.printf("[Registry] ERROR: Rollback in-memory registration for %s due to LittleFS write failure.\n",
                      mesh::formatNodeId(poleId).c_str());
    }
    xSemaphoreGive(mutex_);
    return ok;
}

bool PoleRegistryStore::deletePole(uint64_t poleId, uint32_t epochSec, std::string& outError) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    std::vector<PoleRecord> backup = registry_.all();
    bool ok = registry_.deletePole(poleId, epochSec, outError);
    if (ok && !saveToFlashLocked()) {
        registry_.loadRecords(std::move(backup));
        outError = "Failed to persist Pole deletion to LittleFS; deletion NOT saved.";
        ok = false;
        Serial.printf("[Registry] ERROR: Rollback in-memory deletion for %s due to LittleFS write failure.\n",
                      mesh::formatNodeId(poleId).c_str());
    }
    xSemaphoreGive(mutex_);
    return ok;
}

bool PoleRegistryStore::restoreDeletedPole(uint64_t poleId, uint32_t epochSec, std::string& outError) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    std::vector<PoleRecord> backup = registry_.all();
    bool ok = registry_.restoreDeletedPole(poleId, epochSec, outError);
    if (ok && !saveToFlashLocked()) {
        registry_.loadRecords(std::move(backup));
        outError = "Failed to persist Pole restore to LittleFS; restore NOT saved.";
        ok = false;
    }
    xSemaphoreGive(mutex_);
    return ok;
}

bool PoleRegistryStore::reregisterDeletedPole(uint64_t poleId,
                                              const std::string& name,
                                              const std::string& location,
                                              uint64_t selectedParentId,
                                              uint32_t epochSec,
                                              std::string& outError) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    std::vector<PoleRecord> backup = registry_.all();
    bool ok = registry_.reregisterDeletedPole(poleId, name, location, selectedParentId, epochSec, outError);
    if (ok && !saveToFlashLocked()) {
        registry_.loadRecords(std::move(backup));
        outError = "Failed to persist Pole re-registration to LittleFS; change NOT saved.";
        ok = false;
    }
    xSemaphoreGive(mutex_);
    return ok;
}

bool PoleRegistryStore::markPendingNotified(uint64_t poleId) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const bool ok = registry_.markPendingNotified(poleId);
    xSemaphoreGive(mutex_);
    return ok;
}

bool PoleRegistryStore::markRedetectNotified(uint64_t poleId) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const bool ok = registry_.markRedetectNotified(poleId);
    xSemaphoreGive(mutex_);
    return ok;
}

std::vector<PoleRecord> PoleRegistryStore::snapshotAll() const {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    auto copy = registry_.all();
    xSemaphoreGive(mutex_);
    return copy;
}

std::vector<PoleRecord> PoleRegistryStore::snapshotByState(PoleRegState state) const {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    auto copy = registry_.listByState(state);
    xSemaphoreGive(mutex_);
    return copy;
}

std::vector<PoleRecord> PoleRegistryStore::snapshotChildrenOf(uint64_t parentId, bool activeOnly) const {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    auto copy = registry_.getChildrenOf(parentId, activeOnly);
    xSemaphoreGive(mutex_);
    return copy;
}

std::vector<PoleRecord> PoleRegistryStore::snapshotDescendantsOf(uint64_t rootParentId, bool activeOnly) const {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    auto copy = registry_.getDescendantsOf(rootParentId, activeOnly);
    xSemaphoreGive(mutex_);
    return copy;
}

bool PoleRegistryStore::updateRelayFeedback(uint64_t poleId, uint32_t seq, uint8_t confirmedRelayState) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const bool ok = registry_.updateRelayFeedback(poleId, seq, confirmedRelayState);
    if (ok && !saveToFlashLocked()) {
        Serial.printf("[Registry] ERROR: Failed to persist relay feedback for %s to LittleFS.\n",
                      mesh::formatNodeId(poleId).c_str());
    }
    xSemaphoreGive(mutex_);
    return ok;
}

bool PoleRegistryStore::recordDispatchedCmdSeq(uint64_t poleId, uint32_t seq) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const bool updated = registry_.recordDispatchedCmdSeq(poleId, seq);
    if (updated && !saveToFlashLocked()) {
        Serial.printf("[Registry] ERROR: Failed to persist dispatched SEQ %lu for %s to LittleFS.\n",
                      static_cast<unsigned long>(seq),
                      mesh::formatNodeId(poleId).c_str());
    }
    xSemaphoreGive(mutex_);
    return updated;
}

bool PoleRegistryStore::onHeartbeat(const mesh::HeartbeatPayload& hb,
                                    uint32_t nowMs,
                                    uint32_t nowEpochSec,
                                    OfflineMonitor& monitor,
                                    bool& outEmitRecovery,
                                    HealthAlertEvent& outRecoveryAlert) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const PoleRecord* before = registry_.find(hb.poleId);
    const uint64_t prevParent = before ? before->parentId : 0;

    const bool updated = registry_.updateHeartbeatTelemetry(hb, nowMs, nowEpochSec);
    outEmitRecovery = false;
    if (updated) {
        outEmitRecovery = monitor.onPoleCommunication(registry_, hb.poleId, nowMs, nowEpochSec, outRecoveryAlert);
        const PoleRecord* after = registry_.find(hb.poleId);
        if ((outEmitRecovery || (after && after->parentId != prevParent)) && !saveToFlashLocked()) {
            Serial.printf("[Registry] ERROR: Failed to persist heartbeat transition for %s to LittleFS.\n",
                          mesh::formatNodeId(hb.poleId).c_str());
        }
    }
    xSemaphoreGive(mutex_);
    return updated;
}

std::vector<HealthAlertEvent> PoleRegistryStore::evaluateOffline(OfflineMonitor& monitor,
                                                                 uint32_t nowMs,
                                                                 uint32_t nowEpochSec) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    auto alerts = monitor.evaluate(registry_, nowMs, nowEpochSec);
    if (!alerts.empty() && !saveToFlashLocked()) {
        Serial.println("[Registry] ERROR: Failed to persist offline transition to LittleFS.");
    }
    xSemaphoreGive(mutex_);
    return alerts;
}

void PoleRegistryStore::grantChildrenRecoveryGrace(OfflineMonitor& monitor,
                                                   uint64_t parentId,
                                                   uint32_t nowMs) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    monitor.grantChildrenRecoveryGrace(registry_, parentId, nowMs);
    xSemaphoreGive(mutex_);
}

bool PoleRegistryStore::setPoleSchedule(uint64_t poleId,
                                        const PoleSchedule& sched,
                                        uint32_t& outAssignedSchedSeq) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const PoleRecord* rec = registry_.find(poleId);
    if (!rec || rec->state != PoleRegState::ACTIVE) {
        xSemaphoreGive(mutex_);
        return false;
    }
    std::vector<PoleRecord> backup = registry_.all();
    outAssignedSchedSeq = rec->schedule.scheduleSeq + 1;
    bool ok = registry_.setPoleSchedule(poleId, sched, outAssignedSchedSeq);
    if (ok && !saveToFlashLocked()) {
        registry_.loadRecords(std::move(backup));
        ok = false;
        Serial.printf("[Registry] ERROR: Failed to persist schedule for %s to LittleFS; reverted.\n",
                      mesh::formatNodeId(poleId).c_str());
    }
    xSemaphoreGive(mutex_);
    return ok;
}

bool PoleRegistryStore::findCopy(uint64_t poleId, PoleRecord& outRecord) const {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const PoleRecord* rec = registry_.find(poleId);
    if (rec) {
        outRecord = *rec;
    }
    xSemaphoreGive(mutex_);
    return rec != nullptr;
}

bool PoleRegistryStore::computeRouteTo(uint64_t targetPoleId, std::vector<uint64_t>& outRouteHops) const {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const bool ok = registry_.computeRouteTo(targetPoleId, outRouteHops);
    xSemaphoreGive(mutex_);
    return ok;
}

size_t PoleRegistryStore::countByState(PoleRegState state) const {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const size_t n = registry_.listByState(state).size();
    xSemaphoreGive(mutex_);
    return n;
}

uint32_t PoleRegistryStore::persistFailureCount() const {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const uint32_t n = persistFailCount_;
    xSemaphoreGive(mutex_);
    return n;
}

bool PoleRegistryStore::lastPersistSucceeded() const {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const bool ok = lastPersistOk_;
    xSemaphoreGive(mutex_);
    return ok;
}

} // namespace mscb
