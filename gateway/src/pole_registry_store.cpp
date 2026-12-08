#include "pole_registry_store.h"

#include <ArduinoJson.h>
#include <LittleFS.h>

namespace mscb {

namespace {
constexpr char kRegistryFilePath[]   = "/mscb_poles.json";
constexpr char kRegistryTempPath[]   = "/mscb_poles.tmp";
constexpr char kRegistryBackupPath[] = "/mscb_poles.bak";

class LittleFsAtomicBackend : public IAtomicFsBackend {
public:
    bool exists(const char* path) const override {
        return path && LittleFS.exists(path);
    }

    bool readAll(const char* path, std::string& outData) const override {
        outData.clear();
        if (!path || !LittleFS.exists(path)) {
            return false;
        }
        File f = LittleFS.open(path, "r");
        if (!f) {
            return false;
        }
        const size_t sz = f.size();
        outData.resize(sz);
        if (sz > 0) {
            const size_t n = f.readBytes(&outData[0], sz);
            if (n != sz) {
                f.close();
                outData.clear();
                return false;
            }
        }
        f.close();
        return true;
    }

    bool writeAll(const char* path, const std::string& data) override {
        if (!path) return false;
        File f = LittleFS.open(path, "w");
        if (!f) {
            return false;
        }
        const size_t n = f.write(reinterpret_cast<const uint8_t*>(data.data()), data.size());
        f.flush();
        f.close();
        return n == data.size();
    }

    bool renameFile(const char* fromPath, const char* toPath) override {
        return fromPath && toPath && LittleFS.rename(fromPath, toPath);
    }

    bool removeFile(const char* path) override {
        return path && LittleFS.remove(path);
    }
};

bool validateRegistryJsonPayload(const std::string& jsonStr) {
    if (jsonStr.empty()) {
        return false;
    }
    DynamicJsonDocument doc(jsonStr.size() * 2 + 2048);
    const DeserializationError err = deserializeJson(doc, jsonStr);
    if (err || doc.overflowed()) {
        return false;
    }
    return !doc["poles"].isNull() && doc["poles"].is<JsonArray>();
}
} // namespace

PoleRegistryStore::PoleRegistryStore() {
    mutex_ = xSemaphoreCreateMutex();
}

bool PoleRegistryStore::begin() {
    // NEVER pass formatOnFail=true — auto-formatting on transient mount errors wipes saved Poles!
    if (!LittleFS.begin(false)) {
        Serial.println("[Registry] ERROR: Failed to mount LittleFS (auto-format disabled to protect saved Poles); persistence unavailable.");
        fsMounted_ = false;
        lastPersistOk_ = false;
        lastLoadStatus_ = AtomicLoadStatus::FAILED_CORRUPT;
        ++persistFailCount_;
        return false;
    }
    fsMounted_ = true;
    const bool loaded = loadFromFlash();
    lastPersistOk_ = loaded;
    Serial.printf("[Registry] Loaded %u pole records from LittleFS (active=%u, pending=%u, deleted=%u, load_ok=%s, src=%u).\n",
                  static_cast<unsigned>(registry_.count()),
                  static_cast<unsigned>(countByState(PoleRegState::ACTIVE)),
                  static_cast<unsigned>(countByState(PoleRegState::PENDING)),
                  static_cast<unsigned>(countByState(PoleRegState::DELETED)),
                  loaded ? "YES" : "NO",
                  static_cast<unsigned>(lastLoadStatus_));
    return loaded;
}

bool PoleRegistryStore::loadFromFlash() {
    if (!fsMounted_) {
        lastLoadStatus_ = AtomicLoadStatus::FAILED_CORRUPT;
        return false;
    }
    LittleFsAtomicBackend backend;
    std::string rawJson;
    lastLoadStatus_ = loadWithBackupFallback(backend,
                                             kRegistryFilePath,
                                             kRegistryBackupPath,
                                             validateRegistryJsonPayload,
                                             rawJson);
    if (lastLoadStatus_ == AtomicLoadStatus::FRESH_EMPTY) {
        return true;
    }
    if (lastLoadStatus_ == AtomicLoadStatus::FAILED_CORRUPT) {
        Serial.println("[Registry] ERROR: Both primary (/mscb_poles.json) and backup (/mscb_poles.bak) registry files are corrupt/unreadable; preserving flash files without overwriting.");
        return false;
    }
    if (lastLoadStatus_ == AtomicLoadStatus::BACKUP_RECOVERED) {
        Serial.println("[Registry] WARNING: Primary /mscb_poles.json corrupt or missing; recovered registry from /mscb_poles.bak.");
    }

    DynamicJsonDocument doc(rawJson.size() * 2 + 2048);
    const DeserializationError err = deserializeJson(doc, rawJson);
    if (err) {
        Serial.printf("[Registry] ERROR: Corrupt registry JSON (%s); preserving flash file.\n", err.c_str());
        lastLoadStatus_ = AtomicLoadStatus::FAILED_CORRUPT;
        return false;
    }

    JsonArray arr = doc["poles"].as<JsonArray>();
    if (arr.isNull()) {
        return true;
    }

    std::vector<PoleRecord> loaded;
    for (JsonObject obj : arr) {
        if (obj.isNull()) {
            continue;
        }
        PoleRecord rec;
        const char* idHex = obj["id"] | "";
        if (!mesh::parseNodeId(idHex, rec.poleId) || rec.poleId <= mesh::kGatewayNodeId) {
            continue;
        }
        const uint8_t stVal = obj["st"] | 0xFF;
        if (stVal > static_cast<uint8_t>(PoleRegState::DELETED)) {
            continue;
        }
        rec.name     = obj["name"] | "";
        rec.location = obj["loc"]  | "";
        rec.state    = static_cast<PoleRegState>(stVal);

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
        rec.lastAckedRelaySeq     = obj["lrs"] | 0;
        rec.confirmedRelayState   = obj["relay"] | 2;
        const uint8_t rfsRaw      = obj["rfs"] | 0;
        rec.relayFeedbackSource   = (rfsRaw <= static_cast<uint8_t>(RelayFeedbackSource::HEARTBEAT_UNKNOWN))
            ? static_cast<RelayFeedbackSource>(rfsRaw)
            : RelayFeedbackSource::NONE;
        if (obj.containsKey("rur")) {
            rec.relayUnconfirmedReason = obj["rur"] | "";
        } else if (rec.confirmedRelayState == 2) {
            rec.relayUnconfirmedReason = "Restored without prior relay confirmation; awaiting Heartbeat or RELAY_ACK";
        } else {
            rec.relayUnconfirmedReason = "NONE";
        }
        rec.lastKnownVoltageValid = obj["lkv_ok"] | false;
        rec.lastKnownVoltageDeciV = obj["lkv_dv"] | 0;
        rec.lastKnownVoltageEpochSec = obj["lkv_ts"] | 0;

        // Schema v3 optional 3-phase Y/B telemetry — v2 records default safely to UNCALIBRATED
        // and NEVER copy R Phase readings into Y or B.
        rec.threePhaseTelemetrySeen  = obj["tp_seen"] | false;
        rec.phaseY.lastKnownValid    = obj["y_lkv_ok"] | false;
        rec.phaseY.lastKnownDeciV    = rec.phaseY.lastKnownValid ? static_cast<uint16_t>(obj["y_lkv_dv"] | 0) : 0;
        rec.phaseY.lastKnownEpochSec = obj["y_lkv_ts"] | 0;
        rec.phaseY.currentStatus     = static_cast<uint8_t>(mesh::VoltageSensorStatus::UNCALIBRATED);

        rec.phaseB.lastKnownValid    = obj["b_lkv_ok"] | false;
        rec.phaseB.lastKnownDeciV    = rec.phaseB.lastKnownValid ? static_cast<uint16_t>(obj["b_lkv_dv"] | 0) : 0;
        rec.phaseB.lastKnownEpochSec = obj["b_lkv_ts"] | 0;
        rec.phaseB.currentStatus     = static_cast<uint8_t>(mesh::VoltageSensorStatus::UNCALIBRATED);

        rec.lastSuccessfulCommEpochSec = obj["last_ok"] | 0;
        rec.schedule.enabled      = obj["sch_en"] | false;
        rec.schedule.onHour       = obj["sch_oh"] | 18;
        rec.schedule.onMinute     = obj["sch_om"] | 0;
        rec.schedule.offHour      = obj["sch_fh"] | 6;
        rec.schedule.offMinute    = obj["sch_fm"] | 0;
        rec.schedule.scheduleSeq  = obj["sch_sq"] | 0;
        rec.redetectedAfterDelete = obj["redet"] | false;

        rec.pendingNoticeQueued            = false; // In-RAM FreeRTOS queue state resets on boot
        rec.pendingNoticeDeliveryAttempted = obj["pn_att"] | false;
        rec.pendingNoticeDelivered         = obj["pn_del"] | false;
        rec.pendingNotified                = rec.pendingNoticeDelivered;
        rec.pendingNoticeLastFailure       = obj["pn_err"] | "NONE";
        rec.pendingNoticeRetryCount        = obj["pn_ret"] | 0;

        rec.redetectNoticeQueued            = false;
        rec.redetectNoticeDeliveryAttempted = obj["rn_att"] | false;
        rec.redetectNoticeDelivered         = obj["rn_del"] | false;
        rec.redetectNotified                = rec.redetectNoticeDelivered;
        rec.redetectNoticeLastFailure       = obj["rn_err"] | "NONE";
        rec.redetectNoticeRetryCount        = obj["rn_ret"] | 0;

        rec.routeAssignStatus            = static_cast<RouteAssignStatus>(obj["ra_st"] | 0);
        rec.routeEpoch                   = obj["ra_ep"] | 0;
        rec.routeAssignLastFailure       = obj["ra_err"] | "NONE";
        rec.pendingRouteAssignUnresolved = obj["ra_unres"] | false;
        rec.routeAssignOrigin            = static_cast<PoleRouteOrigin>(obj["ra_orig"] | 0);
        rec.confirmedRegState            = static_cast<uint8_t>(obj["ra_cst"] | 0xFF);
        if (obj.containsKey("ra_cpar")) {
            const char* cpStr = obj["ra_cpar"] | "";
            uint64_t cpId = 0;
            if (mesh::parseNodeId(cpStr, cpId)) {
                rec.confirmedParentId = cpId;
            }
        }
        if (rec.routeAssignStatus == RouteAssignStatus::DESTINATION_CONFIRMED) {
            if (rec.confirmedRegState == 0xFF) {
                rec.confirmedRegState = static_cast<uint8_t>(rec.state);
            }
            if (rec.confirmedParentId == 0 && rec.state == PoleRegState::ACTIVE) {
                rec.confirmedParentId = rec.parentId;
            }
        }
        loaded.push_back(std::move(rec));
    }

    xSemaphoreTake(mutex_, portMAX_DELAY);
    registry_.loadRecords(std::move(loaded));
    for (const auto& r : registry_.all()) {
        if (r.routeAssignStatus == RouteAssignStatus::DESTINATION_CONFIRMED &&
            r.state == PoleRegState::ACTIVE) {
            std::vector<uint64_t> routeHops;
            if (registry_.computeRouteTo(r.poleId, routeHops)) {
                PoleRecord* mut = registry_.findMutable(r.poleId);
                if (mut != nullptr) {
                    mut->confirmedRouteHops = std::move(routeHops);
                }
            }
        }
    }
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
    DynamicJsonDocument doc(all.size() * 1024 + 2048);
    doc["version"] = 3;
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
        obj["lrs"]    = r.lastAckedRelaySeq;
        obj["relay"]  = r.confirmedRelayState;
        obj["rfs"]    = static_cast<uint8_t>(r.relayFeedbackSource);
        obj["rur"]    = r.relayUnconfirmedReason.c_str();
        obj["lkv_ok"] = r.lastKnownVoltageValid;
        obj["lkv_dv"] = r.lastKnownVoltageDeciV;
        obj["lkv_ts"] = r.lastKnownVoltageEpochSec;
        obj["tp_seen"]  = r.threePhaseTelemetrySeen;
        obj["y_lkv_ok"] = r.phaseY.lastKnownValid;
        obj["y_lkv_dv"] = r.phaseY.lastKnownDeciV;
        obj["y_lkv_ts"] = r.phaseY.lastKnownEpochSec;
        obj["b_lkv_ok"] = r.phaseB.lastKnownValid;
        obj["b_lkv_dv"] = r.phaseB.lastKnownDeciV;
        obj["b_lkv_ts"] = r.phaseB.lastKnownEpochSec;
        obj["last_ok"] = r.lastSuccessfulCommEpochSec;
        obj["sch_en"] = r.schedule.enabled;
        obj["sch_oh"] = r.schedule.onHour;
        obj["sch_om"] = r.schedule.onMinute;
        obj["sch_fh"] = r.schedule.offHour;
        obj["sch_fm"] = r.schedule.offMinute;
        obj["sch_sq"] = r.schedule.scheduleSeq;
        obj["redet"]  = r.redetectedAfterDelete;
        obj["pn_att"] = r.pendingNoticeDeliveryAttempted;
        obj["pn_del"] = r.pendingNoticeDelivered;
        obj["pn_err"] = r.pendingNoticeLastFailure.c_str();
        obj["pn_ret"] = r.pendingNoticeRetryCount;
        obj["rn_att"] = r.redetectNoticeDeliveryAttempted;
        obj["rn_del"] = r.redetectNoticeDelivered;
        obj["rn_err"] = r.redetectNoticeLastFailure.c_str();
        obj["rn_ret"] = r.redetectNoticeRetryCount;
        obj["ra_st"]  = static_cast<uint8_t>(r.routeAssignStatus);
        obj["ra_ep"]  = r.routeEpoch;
        obj["ra_err"] = r.routeAssignLastFailure.c_str();
        obj["ra_unres"] = r.pendingRouteAssignUnresolved;
        obj["ra_orig"] = static_cast<uint8_t>(r.routeAssignOrigin);
        obj["ra_cst"] = r.confirmedRegState;
        if (r.confirmedParentId != 0) {
            obj["ra_cpar"] = mesh::formatNodeId(r.confirmedParentId).c_str();
        }
    }

    if (doc.overflowed()) {
        ++persistFailCount_;
        lastPersistOk_ = false;
        Serial.println("[Registry] ERROR: JSON document overflowed during LittleFS save.");
        return false;
    }

    std::string serialized;
    serialized.reserve(measureJson(doc) + 4);
    if (serializeJson(doc, serialized) == 0 || serialized.empty()) {
        ++persistFailCount_;
        lastPersistOk_ = false;
        Serial.println("[Registry] ERROR: JSON serialization produced 0 bytes.");
        return false;
    }

    LittleFsAtomicBackend backend;
    const AtomicSaveStatus saveSt = saveAtomicWithBackup(backend,
                                                         kRegistryFilePath,
                                                         kRegistryTempPath,
                                                         kRegistryBackupPath,
                                                         serialized,
                                                         validateRegistryJsonPayload);
    if (saveSt != AtomicSaveStatus::OK) {
        ++persistFailCount_;
        lastPersistOk_ = false;
        Serial.printf("[Registry] ERROR: Crash-safe LittleFS commit failed (status=%u).\n",
                      static_cast<unsigned>(saveSt));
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

bool PoleRegistryStore::markPendingNoticeQueued(uint64_t poleId,
                                                bool queued,
                                                const std::string& failureReason) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const bool ok = registry_.markPendingNoticeQueued(poleId, queued, failureReason);
    xSemaphoreGive(mutex_);
    return ok;
}

bool PoleRegistryStore::recordPendingNoticeResult(uint64_t poleId,
                                                  bool delivered,
                                                  const std::string& failureReason) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const PoleRecord* before = registry_.find(poleId);
    const bool wasDelivered = (before != nullptr) && before->pendingNoticeDelivered;
    const bool ok = registry_.recordPendingNoticeResult(poleId, delivered, failureReason);
    if (ok && delivered && !wasDelivered) {
        saveToFlashLocked();
    }
    xSemaphoreGive(mutex_);
    return ok;
}

bool PoleRegistryStore::markRedetectNoticeQueued(uint64_t poleId,
                                                 bool queued,
                                                 const std::string& failureReason) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const bool ok = registry_.markRedetectNoticeQueued(poleId, queued, failureReason);
    xSemaphoreGive(mutex_);
    return ok;
}

bool PoleRegistryStore::recordRedetectNoticeResult(uint64_t poleId,
                                                   bool delivered,
                                                   const std::string& failureReason) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const PoleRecord* before = registry_.find(poleId);
    const bool wasDelivered = (before != nullptr) && before->redetectNoticeDelivered;
    const bool ok = registry_.recordRedetectNoticeResult(poleId, delivered, failureReason);
    if (ok && delivered && !wasDelivered) {
        saveToFlashLocked();
    }
    xSemaphoreGive(mutex_);
    return ok;
}

bool PoleRegistryStore::markPendingNotified(uint64_t poleId) {
    return recordPendingNoticeResult(poleId, true, "");
}

bool PoleRegistryStore::markRedetectNotified(uint64_t poleId) {
    return recordRedetectNoticeResult(poleId, true, "");
}

bool PoleRegistryStore::updateRouteAssignLifecycle(uint64_t poleId,
                                                   RouteAssignStatus st,
                                                   uint32_t routeEpoch,
                                                   uint32_t nowMs,
                                                   uint8_t attempts,
                                                   const std::string& failureReason,
                                                   bool unresolved,
                                                   bool persistToFlash) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const bool ok = registry_.updateRouteAssignLifecycle(
        poleId, st, routeEpoch, nowMs, attempts, failureReason, unresolved);
    if (ok && persistToFlash) {
        saveToFlashLocked();
    }
    xSemaphoreGive(mutex_);
    return ok;
}

bool PoleRegistryStore::confirmRouteAssign(uint64_t poleId,
                                             uint32_t routeEpoch,
                                             uint32_t nowMs,
                                             uint8_t attempts,
                                             uint8_t appliedRegState,
                                             uint64_t confirmedParentId,
                                             const std::vector<uint64_t>& confirmedRouteHops,
                                             bool persistToFlash) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const bool ok = registry_.confirmRouteAssign(
        poleId, routeEpoch, nowMs, attempts, appliedRegState, confirmedParentId, confirmedRouteHops);
    if (ok && persistToFlash) {
        saveToFlashLocked();
    }
    xSemaphoreGive(mutex_);
    return ok;
}

bool PoleRegistryStore::setRouteAssignCooldown(uint64_t poleId,
                                                 uint32_t cooldownUntilMs,
                                                 bool incrementRecoveryCycle) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const bool ok = registry_.setRouteAssignCooldown(poleId, cooldownUntilMs, incrementRecoveryCycle);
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

bool PoleRegistryStore::recordRelayExecutionFailure(uint64_t poleId, uint32_t seq, uint8_t execStatus) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const bool ok = registry_.recordRelayExecutionFailure(poleId, seq, execStatus);
    if (ok && !saveToFlashLocked()) {
        Serial.printf("[Registry] ERROR: Failed to persist relay exec failure for %s to LittleFS.\n",
                      mesh::formatNodeId(poleId).c_str());
    }
    xSemaphoreGive(mutex_);
    return ok;
}

bool PoleRegistryStore::recordRelayCommandTimeout(uint64_t poleId, uint32_t seq) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const bool ok = registry_.recordRelayCommandTimeout(poleId, seq);
    if (ok && !saveToFlashLocked()) {
        Serial.printf("[Registry] ERROR: Failed to persist relay timeout state for %s to LittleFS.\n",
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
    const uint8_t prevRelayState = before ? before->confirmedRelayState : 2;
    const PoleOnlineState prevOnlineState = before ? before->onlineState : PoleOnlineState::UNKNOWN;
    const bool prevRLkv = before ? before->lastKnownVoltageValid : false;
    const bool prevYLkv = before ? before->phaseY.lastKnownValid : false;
    const bool prevBLkv = before ? before->phaseB.lastKnownValid : false;

    const bool updated = registry_.updateHeartbeatTelemetry(hb, nowMs, nowEpochSec);
    outEmitRecovery = false;
    if (updated) {
        outEmitRecovery = monitor.onPoleCommunication(registry_, hb.poleId, nowMs, nowEpochSec, outRecoveryAlert);
        const PoleRecord* after = registry_.find(hb.poleId);
        const bool newlyLearnedLkv = after &&
            ((!prevRLkv && after->lastKnownVoltageValid) ||
             (!prevYLkv && after->phaseY.lastKnownValid) ||
             (!prevBLkv && after->phaseB.lastKnownValid));
        const bool relayChanged  = after && (after->confirmedRelayState != prevRelayState);
        const bool onlineChanged = after && (after->onlineState != prevOnlineState);
        if ((outEmitRecovery || newlyLearnedLkv ||
             (after && after->parentId != prevParent) ||
             relayChanged || onlineChanged) &&
            !saveToFlashLocked()) {
            Serial.printf("[Registry] ERROR: Failed to persist heartbeat transition for %s to LittleFS.\n",
                          mesh::formatNodeId(hb.poleId).c_str());
        }
    }
    xSemaphoreGive(mutex_);
    return updated;
}

bool PoleRegistryStore::onVerifiedCommunication(uint64_t poleId,
                                                uint32_t nowMs,
                                                uint32_t nowEpochSec,
                                                OfflineMonitor& monitor,
                                                bool& outEmitRecovery,
                                                HealthAlertEvent& outRecoveryAlert) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    outEmitRecovery = false;
    PoleRecord* rec = registry_.findMutable(poleId);
    const bool active = (rec != nullptr && rec->state == PoleRegState::ACTIVE);
    if (active) {
        rec->lastSeenMs = nowMs;
        outEmitRecovery = monitor.onPoleCommunication(
            registry_, poleId, nowMs, nowEpochSec, outRecoveryAlert);
        if (outEmitRecovery && !saveToFlashLocked()) {
            Serial.printf("[Registry] ERROR: Failed to persist verified-comm recovery for %s to LittleFS.\n",
                          mesh::formatNodeId(poleId).c_str());
        }
    }
    xSemaphoreGive(mutex_);
    return active;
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

AtomicLoadStatus PoleRegistryStore::lastLoadStatus() const {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const AtomicLoadStatus st = lastLoadStatus_;
    xSemaphoreGive(mutex_);
    return st;
}

} // namespace mscb
