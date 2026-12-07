#include <Arduino.h>
#include <LoRa.h>
#include <Preferences.h>
#include <SPI.h>
#include <Update.h>
#include <esp_ota_ops.h>

#include "src/lora_radio_config.h"
#include "src/mesh_protocol.h"
#include "src/pole_mesh_node.h"
#include "src/pole_pins.h"

#if defined(__has_include)
#if __has_include("pole_secrets.h")
#include "pole_secrets.h"
#endif
#endif

#ifndef MSCB_MESH_AES_KEY_HEX
#define MSCB_MESH_AES_KEY_HEX ""
#endif

namespace {

constexpr char kPoleNvsNamespace[] = "mscb_pole";
constexpr char kKeyRegState[]      = "reg_state";
constexpr char kKeyLastSeq[]       = "last_seq";
constexpr char kKeyDesiredRelay[]  = "des_relay";
constexpr char kKeySchedEn[]       = "sch_en";
constexpr char kKeySchedOnH[]      = "sch_on_h";
constexpr char kKeySchedOnM[]      = "sch_on_m";
constexpr char kKeySchedOffH[]     = "sch_off_h";
constexpr char kKeySchedOffM[]     = "sch_off_m";
constexpr char kKeySchedSeq[]      = "sch_seq";
constexpr char kKeyMeshKey[]       = "mesh_key";
constexpr char kKeyBootEpoch[]     = "boot_epoch";
constexpr char kKeyOtaPendingSess[] = "ota_psess";
constexpr char kKeyOtaTargetPart[]  = "ota_tpart";
constexpr char kKeyOtaRollbackSess[] = "ota_rbsess";
constexpr char kKeyRelayPolarity[]  = "rel_pol";

struct PoleBootContext {
    bool     nvsOpened            = false;
    bool     configValid          = false;
    bool     meshKeyPresentInNvs  = false;
    bool     relayPinValid        = false;
    bool     zmptPinValid         = false;
    uint32_t pendingOtaSess       = 0;
    uint32_t pendingOtaTargetPart = 0;
    uint32_t rolledBackOtaSess    = 0;
};

mscb::pole::PoleMeshNode* gNode = nullptr;
mscb::mesh::RegStateWire gLastSavedState = mscb::mesh::RegStateWire::UNREGISTERED_OR_PENDING;
uint32_t gLastSavedSeq = 0;
int8_t gLastSavedDesiredRelay = -1;
mscb::PoleSchedule gLastSavedSched{};
uint32_t gBootEpoch = 1;
bool gRadioReady = false;
uint32_t gLastStatusMs = 0;
uint32_t gLastVoltageSampleMs = 0;
uint32_t gLastGwBeaconLogMs = 0;
uint32_t gLastDiscDeferLogMs = 0;
uint32_t gLastSecRejectLogMs = 0;
uint32_t gLastAckDiagLogMs = 0;
bool gLoadedMeshKeyPresent = false;
std::string gLoadedMeshKeyFingerprint = "NONE";
bool gRelayReadyAtBoot = false;

void onPoleDiagEvent(mscb::pole::PoleDiagEvent ev,
                     uint64_t primaryParentId,
                     uint64_t backupParentId,
                     uint8_t hopCount,
                     int16_t rssi,
                     uint8_t regState,
                     void*) {
    const uint32_t now = millis();
    switch (ev) {
        case mscb::pole::PoleDiagEvent::GATEWAY_BEACON_RX:
            if (gLastGwBeaconLogMs == 0 || (now - gLastGwBeaconLogMs >= 30000UL)) {
                gLastGwBeaconLogMs = now;
                Serial.printf("[PoleMesh] GATEWAY_BEACON received (rssi=%d dBm)\n", static_cast<int>(rssi));
            }
            break;
        case mscb::pole::PoleDiagEvent::PARENT_SELECTED:
            Serial.printf("[PoleMesh] Parent selected: primary=%s backup=%s hops=%u rssi=%d\n",
                          mscb::mesh::formatNodeId(primaryParentId).c_str(),
                          backupParentId ? mscb::mesh::formatNodeId(backupParentId).c_str() : "NONE",
                          static_cast<unsigned>(hopCount),
                          static_cast<int>(rssi));
            break;
        case mscb::pole::PoleDiagEvent::PARENT_CHANGED:
            Serial.printf("[PoleMesh] Parent changed: primary=%s backup=%s hops=%u rssi=%d\n",
                          mscb::mesh::formatNodeId(primaryParentId).c_str(),
                          backupParentId ? mscb::mesh::formatNodeId(backupParentId).c_str() : "NONE",
                          static_cast<unsigned>(hopCount),
                          static_cast<int>(rssi));
            break;
        case mscb::pole::PoleDiagEvent::PARENT_LOST:
            Serial.printf("[PoleMesh] Parent lost (previous=%s); waiting for new beacons.\n",
                          mscb::mesh::formatNodeId(primaryParentId).c_str());
            break;
        case mscb::pole::PoleDiagEvent::DISCOVERY_QUEUED:
            Serial.printf("[PoleMesh] Discovery report queued (next_hop=%s hops=%u)\n",
                          mscb::mesh::formatNodeId(primaryParentId).c_str(),
                          static_cast<unsigned>(hopCount));
            break;
        case mscb::pole::PoleDiagEvent::DISCOVERY_RETRY_QUEUED:
            Serial.printf("[PoleMesh] Discovery report retry queued (next_hop=%s hops=%u)\n",
                          mscb::mesh::formatNodeId(primaryParentId).c_str(),
                          static_cast<unsigned>(hopCount));
            break;
        case mscb::pole::PoleDiagEvent::DISCOVERY_TX_DEFERRED:
            if (gLastDiscDeferLogMs == 0 || (now - gLastDiscDeferLogMs >= 5000UL)) {
                gLastDiscDeferLogMs = now;
                Serial.println("[PoleMesh] Discovery report deferred (TX queue full); will retry.");
            }
            break;
        case mscb::pole::PoleDiagEvent::ROUTE_ASSIGN_RX:
            Serial.printf("[PoleMesh] Route assignment received: regState=%u assignedParent=%s\n",
                          static_cast<unsigned>(regState),
                          mscb::mesh::formatNodeId(primaryParentId).c_str());
            break;
        case mscb::pole::PoleDiagEvent::RELAY_CMD_REJECTED_NO_KEY:
            if (gLastSecRejectLogMs == 0 || (now - gLastSecRejectLogMs >= 5000UL)) {
                gLastSecRejectLogMs = now;
                Serial.printf("[PoleSec] Rejected RELAY_CMD: %s (NONCE_STATUS=%s)\n",
                              gLoadedMeshKeyPresent ? "KEY_PRESENT/NONCE_NOT_READY" : "KEY_MISSING",
                              mscb::security::NonceManager::statusToString(
                                  static_cast<mscb::security::NonceManagerStatus>(rssi)));
            }
            break;
        case mscb::pole::PoleDiagEvent::RELAY_CMD_REJECTED_AUTH_FAIL:
            if (gLastSecRejectLogMs == 0 || (now - gLastSecRejectLogMs >= 5000UL)) {
                gLastSecRejectLogMs = now;
                Serial.printf("[PoleSec] Rejected RELAY_CMD: AES-GCM authentication failed (KEY_FINGERPRINT=%s).\n",
                              gLoadedMeshKeyFingerprint.c_str());
            }
            break;
        case mscb::pole::PoleDiagEvent::RELAY_CMD_REJECTED_ROUTE:
            if (gLastSecRejectLogMs == 0 || (now - gLastSecRejectLogMs >= 5000UL)) {
                gLastSecRejectLogMs = now;
                Serial.println("[PoleSec] Rejected RELAY_CMD: invalid route envelope.");
            }
            break;
        case mscb::pole::PoleDiagEvent::RELAY_CMD_REJECTED_TARGET:
            if (gLastSecRejectLogMs == 0 || (now - gLastSecRejectLogMs >= 5000UL)) {
                gLastSecRejectLogMs = now;
                Serial.printf("[PoleSec] Rejected RELAY_CMD: target/origin validation failed (node=%s).\n",
                              mscb::mesh::formatNodeId(primaryParentId).c_str());
            }
            break;
        case mscb::pole::PoleDiagEvent::RELAY_CMD_REJECTED_STALE_SEQ:
            if (gLastSecRejectLogMs == 0 || (now - gLastSecRejectLogMs >= 5000UL)) {
                gLastSecRejectLogMs = now;
                Serial.println("[PoleRelay] Rejected RELAY_CMD: stale or conflicting SEQ.");
            }
            break;
        case mscb::pole::PoleDiagEvent::RELAY_CMD_DUPLICATE_RESEND:
            if (gLastAckDiagLogMs == 0 || (now - gLastAckDiagLogMs >= 2000UL)) {
                gLastAckDiagLogMs = now;
                Serial.println("[PoleRelay] Identical duplicate RELAY_CMD received; resending stored ACK without re-toggling.");
            }
            break;
        case mscb::pole::PoleDiagEvent::RELAY_CMD_UNCONFIGURED:
            Serial.printf("[PoleRelay] RELAY_CMD authenticated but polarity UNCONFIRMED — GPIO %d not driven; sent RELAY_UNCONFIGURED ACK.\n",
                          gNode ? gNode->relay().pin() : POLE_RELAY_PIN);
            break;
        case mscb::pole::PoleDiagEvent::RELAY_CMD_EXEC_OK:
            Serial.printf("[PoleRelay] Executed RELAY_CMD: state=%s gpio_readback=%d\n",
                          regState == static_cast<uint8_t>(mscb::security::RelayOutputState::ON) ? "ON" : "OFF",
                          static_cast<int>(rssi));
            break;
        case mscb::pole::PoleDiagEvent::RELAY_CMD_EXEC_FAILED:
            Serial.printf("[PoleRelay] ERROR: Relay execution failed (execStatus=%u, gpio_readback=%d); state remains UNKNOWN.\n",
                          static_cast<unsigned>(regState),
                          static_cast<int>(rssi));
            break;
        case mscb::pole::PoleDiagEvent::RELAY_ACK_NO_PARENT:
            if (gLastAckDiagLogMs == 0 || (now - gLastAckDiagLogMs >= 5000UL)) {
                gLastAckDiagLogMs = now;
                Serial.println("[PoleAck] Cannot send RELAY_ACK: parent unavailable.");
            }
            break;
        case mscb::pole::PoleDiagEvent::RELAY_ACK_SEAL_FAILED:
            if (gLastAckDiagLogMs == 0 || (now - gLastAckDiagLogMs >= 5000UL)) {
                gLastAckDiagLogMs = now;
                Serial.printf("[PoleAck] ERROR: RELAY_ACK AES-GCM seal failed (NONCE_STATUS=%s).\n",
                              mscb::security::NonceManager::statusToString(
                                  static_cast<mscb::security::NonceManagerStatus>(rssi)));
            }
            break;
        case mscb::pole::PoleDiagEvent::RELAY_ACK_QUEUE_FULL_RETAINED:
            if (gLastAckDiagLogMs == 0 || (now - gLastAckDiagLogMs >= 2000UL)) {
                gLastAckDiagLogMs = now;
                Serial.printf("[PoleAck] TX queue full; retained encrypted RELAY_ACK packet for retry (pending=%d).\n",
                              static_cast<int>(rssi));
            }
            break;
        case mscb::pole::PoleDiagEvent::RELAY_ACK_TX_FAIL_RETAINED:
            if (gLastAckDiagLogMs == 0 || (now - gLastAckDiagLogMs >= 2000UL)) {
                gLastAckDiagLogMs = now;
                Serial.printf("[PoleAck] Local RF TX failed; retained encrypted RELAY_ACK for retry (pending=%d).\n",
                              static_cast<int>(rssi));
            }
            break;
        case mscb::pole::PoleDiagEvent::RELAY_ACK_FWD_QUEUE_FULL_RETAINED:
            if (gLastAckDiagLogMs == 0 || (now - gLastAckDiagLogMs >= 2000UL)) {
                gLastAckDiagLogMs = now;
                Serial.printf("[PoleAck] Intermediate TX queue/parent unavailable; retained upstream RELAY_ACK (pending=%d).\n",
                              static_cast<int>(rssi));
            }
            break;
        case mscb::pole::PoleDiagEvent::RELAY_ACK_RETRY_QUEUED:
            Serial.printf("[PoleAck] Retained encrypted RELAY_ACK enqueued on retry (retries=%d).\n",
                          static_cast<int>(rssi));
            break;
        case mscb::pole::PoleDiagEvent::RELAY_ACK_DROPPED_MAX_RETRIES:
            Serial.printf("[PoleAck] ERROR: Pending RELAY_ACK dropped after max retries (%d).\n",
                          static_cast<int>(rssi));
            break;
    }
}
mscb::ota::RadioTxPacer gTxPacer(mscb::ota::RadioTxPacer::kDefaultPoleGuardMs,
                                 mscb::lora::kActiveRadioConfig);
String gSerialBuf;
mscb::security::Esp32NonceStore gPoleNonceStore("mscb_pl_nonce");
std::string gLastProvisionedMeshKeyHex;
mscb::ota::Esp32OtaBootPlatform gBootPlatform;
mscb::ota::OtaBootValidator gBootValidator(&gBootPlatform);
PoleBootContext gBootCtx{};
bool gBootFailureLogged = false;

class Esp32OtaSessionStore final : public mscb::pole::IPoleOtaSessionStore {
public:
    bool savePendingSession(uint32_t sessionId) override {
        if (sessionId == 0) {
            return false;
        }
        Preferences prefs;
        if (!prefs.begin(kPoleNvsNamespace, false)) {
            return false;
        }
        const size_t written = prefs.putUInt(kKeyOtaPendingSess, sessionId);
        const uint32_t readback = prefs.getUInt(kKeyOtaPendingSess, 0);
        prefs.end();
        return (written == sizeof(uint32_t)) && (readback == sessionId);
    }

    uint32_t loadPendingSession() override {
        Preferences prefs;
        if (!prefs.begin(kPoleNvsNamespace, true)) {
            return 0;
        }
        const uint32_t sess = prefs.getUInt(kKeyOtaPendingSess, 0);
        prefs.end();
        return sess;
    }

    bool clearPendingSession() override {
        Preferences prefs;
        if (!prefs.begin(kPoleNvsNamespace, false)) {
            return false;
        }
        const size_t written = prefs.putUInt(kKeyOtaPendingSess, 0);
        const uint32_t readback = prefs.getUInt(kKeyOtaPendingSess, 0xFFFFFFFFUL);
        prefs.end();
        return (written == sizeof(uint32_t)) && (readback == 0);
    }

    bool savePendingTargetPartition(uint32_t targetPartitionAddr) override {
        Preferences prefs;
        if (!prefs.begin(kPoleNvsNamespace, false)) {
            return false;
        }
        const size_t written = prefs.putUInt(kKeyOtaTargetPart, targetPartitionAddr);
        const uint32_t readback = prefs.getUInt(kKeyOtaTargetPart, 0xFFFFFFFFUL);
        prefs.end();
        return (written == sizeof(uint32_t)) && (readback == targetPartitionAddr);
    }

    uint32_t loadPendingTargetPartition() override {
        Preferences prefs;
        if (!prefs.begin(kPoleNvsNamespace, true)) {
            return 0;
        }
        const uint32_t addr = prefs.getUInt(kKeyOtaTargetPart, 0);
        prefs.end();
        return addr;
    }

    bool clearPendingTargetPartition() override {
        return savePendingTargetPartition(0);
    }

    bool saveRolledBackSession(uint32_t sessionId) override {
        Preferences prefs;
        if (!prefs.begin(kPoleNvsNamespace, false)) {
            return false;
        }
        const size_t written = prefs.putUInt(kKeyOtaRollbackSess, sessionId);
        const uint32_t readback = prefs.getUInt(kKeyOtaRollbackSess, 0xFFFFFFFFUL);
        prefs.end();
        return (written == sizeof(uint32_t)) && (readback == sessionId);
    }

    uint32_t loadRolledBackSession() override {
        Preferences prefs;
        if (!prefs.begin(kPoleNvsNamespace, true)) {
            return 0;
        }
        const uint32_t sess = prefs.getUInt(kKeyOtaRollbackSess, 0);
        prefs.end();
        return sess;
    }

    bool clearRolledBackSession() override {
        return saveRolledBackSession(0);
    }
};

Esp32OtaSessionStore gOtaSessionStore;

void onPrePoleRollback(uint32_t sessionId, void* ctx) {
    auto* store = static_cast<Esp32OtaSessionStore*>(ctx);
    if (!store || sessionId == 0) {
        return;
    }
    store->saveRolledBackSession(sessionId);
    store->clearPendingSession();
    store->clearPendingTargetPartition();
}

void loadSavedConfig(mscb::pole::PoleMeshNode& node, PoleBootContext& outCtx) {
    outCtx = PoleBootContext{};
    Preferences prefs;
    if (!prefs.begin(kPoleNvsNamespace, false)) {
        Serial.println("[Pole] ERROR: Failed to open NVS Preferences namespace.");
        return;
    }
    outCtx.nvsOpened = true;

    const uint8_t st   = prefs.getUChar(kKeyRegState, 0);
    const uint32_t seq = prefs.getUInt(kKeyLastSeq, 0);
    const int8_t desR  = prefs.getChar(kKeyDesiredRelay, -1);
    const uint8_t savedPolRaw = prefs.getUChar(kKeyRelayPolarity, POLE_RELAY_POLARITY);
    const auto effectivePol =
        (savedPolRaw == MSCB_RELAY_POLARITY_ACTIVE_HIGH)
            ? mscb::pole::RelayPolarity::ACTIVE_HIGH
            : ((savedPolRaw == MSCB_RELAY_POLARITY_ACTIVE_LOW)
                   ? mscb::pole::RelayPolarity::ACTIVE_LOW
                   : mscb::pole::RelayPolarity::UNCONFIRMED);

    node.relay().setConfig(POLE_RELAY_PIN, effectivePol);
    gRelayReadyAtBoot = node.relay().begin();

    mscb::PoleSchedule sched;
    sched.enabled     = prefs.getBool(kKeySchedEn, false);
    sched.onHour      = prefs.getUChar(kKeySchedOnH, 18);
    sched.onMinute    = prefs.getUChar(kKeySchedOnM, 0);
    sched.offHour     = prefs.getUChar(kKeySchedOffH, 6);
    sched.offMinute   = prefs.getUChar(kKeySchedOffM, 0);
    sched.scheduleSeq = prefs.getUInt(kKeySchedSeq, 0);

    gBootEpoch = prefs.getUInt(kKeyBootEpoch, 0) + 1;
    const size_t epochWritten = prefs.putUInt(kKeyBootEpoch, gBootEpoch);

    String meshKey = prefs.getString(kKeyMeshKey, "");
    bool bootstrapKey = false;
    bool meshKeyCorrupt = false;
    if (meshKey.isEmpty() && strlen(MSCB_MESH_AES_KEY_HEX) == 32) {
        if (node.provisionNewMeshKeyHex(MSCB_MESH_AES_KEY_HEX, gBootEpoch)) {
            meshKey = MSCB_MESH_AES_KEY_HEX;
            const size_t kw = prefs.putString(kKeyMeshKey, meshKey);
            const String rb = prefs.getString(kKeyMeshKey, "");
            if (kw == 0 || rb != meshKey) {
                meshKey = "";
                node.setSecurityKeyHex("", gBootEpoch);
                Serial.println("[PoleSec] ERROR: Failed to persist bootstrapped mesh key.");
            } else {
                bootstrapKey = true;
            }
        } else {
            Serial.printf("[PoleSec] ERROR: Initial nonce provisioning failed (%s); mesh key disabled.\n",
                          mscb::security::NonceManager::statusToString(node.securityStatus()));
        }
    } else if (!meshKey.isEmpty() && meshKey.length() != 32) {
        meshKeyCorrupt = true;
    }

    const uint32_t pendingOtaSess   = prefs.getUInt(kKeyOtaPendingSess, 0);
    const uint32_t pendingOtaTarget = prefs.getUInt(kKeyOtaTargetPart, 0);
    const uint32_t rolledBackSess   = prefs.getUInt(kKeyOtaRollbackSess, 0);
    prefs.end();

    std::string schedErr;
    const bool regValid = (st <= static_cast<uint8_t>(mscb::mesh::RegStateWire::DELETED));
    const bool desValid = (desR >= -1 && desR <= 1);
    const bool schedValid = !sched.enabled || mscb::validatePoleSchedule(sched, schedErr);
    outCtx.configValid = (epochWritten == sizeof(uint32_t)) && regValid && desValid && schedValid && !meshKeyCorrupt;
    outCtx.meshKeyPresentInNvs = (meshKey.length() == 32) || (strlen(MSCB_MESH_AES_KEY_HEX) == 32);
    outCtx.pendingOtaSess = pendingOtaSess;
    outCtx.pendingOtaTargetPart = pendingOtaTarget;
    outCtx.rolledBackOtaSess = rolledBackSess;

    gLastSavedState        = static_cast<mscb::mesh::RegStateWire>(st);
    gLastSavedSeq          = seq;
    gLastSavedDesiredRelay = desR;
    gLastSavedSched        = sched;

    node.setBootEpoch(gBootEpoch);
    if (bootstrapKey) {
        gLastProvisionedMeshKeyHex = meshKey.c_str();
        gLoadedMeshKeyPresent      = true;
        gLoadedMeshKeyFingerprint  = mscb::security::computeKeyFingerprintFromHex(gLastProvisionedMeshKeyHex);
        Serial.printf("[PoleSec] KEY_PRESENT KEY_FINGERPRINT=%s NONCE_MANAGER_READY NONCE_FAILURE_REASON=NONE (bootstrapped)\n",
                      gLoadedMeshKeyFingerprint.c_str());
    } else if (meshKey.length() == 32) {
        gLastProvisionedMeshKeyHex = meshKey.c_str();
        gLoadedMeshKeyFingerprint  = mscb::security::computeKeyFingerprintFromHex(gLastProvisionedMeshKeyHex);
        gLoadedMeshKeyPresent      = (gLoadedMeshKeyFingerprint != "NONE");
        if (node.setSecurityKeyHex(meshKey.c_str(), gBootEpoch)) {
            Serial.printf("[PoleSec] KEY_PRESENT KEY_FINGERPRINT=%s NONCE_MANAGER_READY NONCE_FAILURE_REASON=NONE\n",
                          gLoadedMeshKeyFingerprint.c_str());
        } else {
            Serial.printf("[PoleSec] %s KEY_FINGERPRINT=%s NONCE_MANAGER_FAILED NONCE_FAILURE_REASON=%s\n",
                          gLoadedMeshKeyPresent ? "KEY_PRESENT" : "KEY_MISSING",
                          gLoadedMeshKeyFingerprint.c_str(),
                          mscb::security::NonceManager::statusToString(node.securityStatus()));
        }
    } else if (meshKeyCorrupt) {
        gLoadedMeshKeyPresent     = false;
        gLoadedMeshKeyFingerprint = "NONE";
        Serial.println("[PoleSec] KEY_MISSING KEY_FINGERPRINT=NONE NONCE_MANAGER_FAILED NONCE_FAILURE_REASON=CORRUPT_KEY_IN_NVS");
        Serial.println("[PoleSec] Provision matching key via Serial: SET_MESH_KEY <32hex>");
    } else {
        gLoadedMeshKeyPresent     = false;
        gLoadedMeshKeyFingerprint = "NONE";
        Serial.println("[PoleSec] KEY_MISSING KEY_FINGERPRINT=NONE NONCE_MANAGER_FAILED NONCE_FAILURE_REASON=KEY_MISSING");
        Serial.println("[PoleSec] Provision matching key via Serial: SET_MESH_KEY <32hex>");
    }

    // Power-failure recovery: restore persisted registration, SEQ guard,
    // desired relay operating state, and independent schedule.
    node.restorePersistedState(gLastSavedState, seq, desR, sched);
}

void persistRuntimeState(const mscb::pole::PoleMeshNode& node) {
    const auto currentState = node.regState();
    const uint32_t currentSeq = node.lastExecutedSeq();
    const int8_t currentDesired = node.desiredRelayOn();
    const auto& currentSched = node.scheduler().schedule();

    const bool schedChanged =
        (currentSched.enabled != gLastSavedSched.enabled) ||
        (currentSched.onHour != gLastSavedSched.onHour) ||
        (currentSched.onMinute != gLastSavedSched.onMinute) ||
        (currentSched.offHour != gLastSavedSched.offHour) ||
        (currentSched.offMinute != gLastSavedSched.offMinute) ||
        (currentSched.scheduleSeq != gLastSavedSched.scheduleSeq);

    if (currentState == gLastSavedState &&
        currentSeq == gLastSavedSeq &&
        currentDesired == gLastSavedDesiredRelay &&
        !schedChanged) {
        return;
    }

    Preferences prefs;
    if (prefs.begin(kPoleNvsNamespace, false)) {
        if (currentState != gLastSavedState) {
            prefs.putUChar(kKeyRegState, static_cast<uint8_t>(currentState));
            gLastSavedState = currentState;
        }
        if (currentSeq != gLastSavedSeq) {
            prefs.putUInt(kKeyLastSeq, currentSeq);
            gLastSavedSeq = currentSeq;
        }
        if (currentDesired != gLastSavedDesiredRelay) {
            prefs.putChar(kKeyDesiredRelay, currentDesired);
            gLastSavedDesiredRelay = currentDesired;
        }
        if (schedChanged) {
            prefs.putBool(kKeySchedEn, currentSched.enabled);
            prefs.putUChar(kKeySchedOnH, currentSched.onHour);
            prefs.putUChar(kKeySchedOnM, currentSched.onMinute);
            prefs.putUChar(kKeySchedOffH, currentSched.offHour);
            prefs.putUChar(kKeySchedOffM, currentSched.offMinute);
            prefs.putUInt(kKeySchedSeq, currentSched.scheduleSeq);
            gLastSavedSched = currentSched;
        }
        prefs.end();
    }
}

void pollSerialProvisioning() {
    while (Serial.available() > 0) {
        const char ch = static_cast<char>(Serial.read());
        if (ch == '\r') continue;
        if (ch == '\n') {
            gSerialBuf.trim();
            if (gSerialBuf.startsWith("SET_MESH_KEY ")) {
                String hexKey = gSerialBuf.substring(13);
                hexKey.trim();
                const std::string fp = mscb::security::computeKeyFingerprintFromHex(hexKey.c_str());
                if (fp == "NONE") {
                    Serial.println("[PoleSec] Mesh key rejected: must be 32 hexadecimal characters.");
                } else if (gNode && gNode->provisionNewMeshKeyHex(hexKey.c_str(), gBootEpoch, gLastProvisionedMeshKeyHex)) {
                    Preferences prefs;
                    bool savedOk = false;
                    if (prefs.begin(kPoleNvsNamespace, false)) {
                        const size_t kw = prefs.putString(kKeyMeshKey, hexKey);
                        const String rb = prefs.getString(kKeyMeshKey, "");
                        prefs.end();
                        savedOk = (kw > 0 && rb == hexKey);
                    }
                    if (savedOk) {
                        gLastProvisionedMeshKeyHex = hexKey.c_str();
                        gLoadedMeshKeyPresent      = true;
                        gLoadedMeshKeyFingerprint  = fp;
                        Serial.printf("[PoleSec] KEY_PRESENT KEY_FINGERPRINT=%s NONCE_MANAGER_READY NONCE_FAILURE_REASON=NONE (saved to NVS, key redacted)\n",
                                      gLoadedMeshKeyFingerprint.c_str());
                    } else {
                        Serial.println("[PoleSec] ERROR: Failed to persist mesh key in NVS; reboot or retry SET_MESH_KEY.");
                    }
                } else {
                    Serial.printf("[PoleSec] Mesh key rejected: NONCE_MANAGER_FAILED NONCE_FAILURE_REASON=%s\n",
                                  gNode ? mscb::security::NonceManager::statusToString(gNode->securityStatus())
                                        : "UNINITIALIZED");
                }
            } else if (gSerialBuf.startsWith("SET_RELAY_POLARITY ")) {
                String polStr = gSerialBuf.substring(19);
                polStr.trim();
                polStr.toUpperCase();
                uint8_t polCode = MSCB_RELAY_POLARITY_UNCONFIRMED;
                auto polEnum = mscb::pole::RelayPolarity::UNCONFIRMED;
                if (polStr == "ACTIVE_LOW") {
                    polCode = MSCB_RELAY_POLARITY_ACTIVE_LOW;
                    polEnum = mscb::pole::RelayPolarity::ACTIVE_LOW;
                } else if (polStr == "ACTIVE_HIGH") {
                    polCode = MSCB_RELAY_POLARITY_ACTIVE_HIGH;
                    polEnum = mscb::pole::RelayPolarity::ACTIVE_HIGH;
                } else {
                    Serial.println("[PoleRelay] Usage: SET_RELAY_POLARITY ACTIVE_LOW | ACTIVE_HIGH");
                    gSerialBuf.clear();
                    continue;
                }

                Preferences prefs;
                bool savedOk = false;
                if (prefs.begin(kPoleNvsNamespace, false)) {
                    const size_t pw = prefs.putUChar(kKeyRelayPolarity, polCode);
                    const uint8_t rb = prefs.getUChar(kKeyRelayPolarity, MSCB_RELAY_POLARITY_UNCONFIRMED);
                    prefs.end();
                    savedOk = (pw == sizeof(uint8_t) && rb == polCode);
                }
                if (savedOk && gNode) {
                    gNode->relay().setConfig(POLE_RELAY_PIN, polEnum);
                    gRelayReadyAtBoot = gNode->relay().begin();
                    gBootCtx.relayPinValid = gNode->relay().isPinValid();
                    const uint8_t level = gNode->relay().readbackLevel();
                    Serial.printf("[PoleRelay] Saved polarity=%s for GPIO %d (init=%s, readback=%s).\n",
                                  mscb::pole::RelayDriver::polarityToString(polEnum),
                                  gNode->relay().pin(),
                                  gRelayReadyAtBoot ? "READY" : "FAILED",
                                  level == 0xFF ? "N/A" : (level ? "HIGH" : "LOW"));
                } else {
                    Serial.println("[PoleRelay] ERROR: Failed to persist relay polarity to NVS.");
                }
            } else if (gSerialBuf == "SHOW_CONFIG" && gNode) {
                const auto& vm = gNode->voltageSensor().latest();
                const uint8_t rb = gNode->relay().readbackLevel();
                const char* rbStr = (rb == 0xFF) ? "N/A" : (rb ? "HIGH" : "LOW");
                const char* initStr = gNode->relay().isInitialized()
                    ? "READY"
                    : (gNode->relay().isPolarityConfirmed() ? "INIT_FAILED" : "UNCONFIRMED_DISABLED");
                const auto nonceSt = gNode->securityStatus();
                const bool nonceReady = (nonceSt == mscb::security::NonceManagerStatus::READY);
                const bool keyPresent = gNode->isSecurityReady() || gLoadedMeshKeyPresent;
                const std::string keyFp = gNode->isSecurityReady()
                    ? gNode->securityCodec().keyFingerprint()
                    : gLoadedMeshKeyFingerprint;

                Serial.printf(
                    "[PoleConfig] id=%s dio0_gpio=%d relay_gpio=%d relay_polarity=%s relay_init=%s "
                    "relay_readback=%s parent=%s backup=%s hops=%u\n"
                    "[PoleSec] %s KEY_FINGERPRINT=%s %s NONCE_FAILURE_REASON=%s\n"
                    "[PoleStats] last_exec_seq=%lu last_cmd_id=%lu tx_q=%u/%u pending_ack_q=%u/%u "
                    "cmd_rx=%lu auth_fail=%lu exec_ok=%lu exec_fail=%lu ack_seal_fail=%lu "
                    "ack_q_full=%lu ack_q_ok=%lu ack_tx_done=%lu ack_tx_fail=%lu ack_retry=%lu ack_fwd_q_full=%lu no_parent=%lu "
                    "sec_reject=%lu last_sec_reason=%s stale_seq=%lu zmpt_pin=%d zmpt_cal=%s volt_st=%u time_valid=%s\n",
                    mscb::mesh::formatNodeId(gNode->selfId()).c_str(),
                    static_cast<int>(mscb::pole::kConfigurablePoleLoraPins.dio0),
                    gNode->relay().pin(),
                    mscb::pole::RelayDriver::polarityToString(gNode->relay().polarity()),
                    initStr,
                    rbStr,
                    gNode->hasParent() ? mscb::mesh::formatNodeId(gNode->primaryParentId()).c_str() : "NONE",
                    gNode->backupParentId() ? mscb::mesh::formatNodeId(gNode->backupParentId()).c_str() : "NONE",
                    static_cast<unsigned>(gNode->hopCount()),
                    keyPresent ? "KEY_PRESENT" : "KEY_MISSING",
                    keyFp.c_str(),
                    nonceReady ? "NONCE_MANAGER_READY" : "NONCE_MANAGER_FAILED",
                    nonceReady ? "NONE" : mscb::security::NonceManager::statusToString(nonceSt),
                    static_cast<unsigned long>(gNode->lastExecutedSeq()),
                    static_cast<unsigned long>(gNode->lastRelayCommandId()),
                    static_cast<unsigned>(gNode->txQueueSize()),
                    static_cast<unsigned>(mscb::pole::PoleMeshNode::kMaxTxQueueSize),
                    static_cast<unsigned>(gNode->pendingRelayAckCount()),
                    static_cast<unsigned>(mscb::pole::PoleMeshNode::kMaxPendingRelayAckQueue),
                    static_cast<unsigned long>(gNode->relayCmdRxCount()),
                    static_cast<unsigned long>(gNode->relayCmdAuthFailCount()),
                    static_cast<unsigned long>(gNode->relayExecSuccessCount()),
                    static_cast<unsigned long>(gNode->relayExecFailCount()),
                    static_cast<unsigned long>(gNode->relayAckSealFailCount()),
                    static_cast<unsigned long>(gNode->relayAckQueueFullCount()),
                    static_cast<unsigned long>(gNode->relayAckQueueSuccessCount()),
                    static_cast<unsigned long>(gNode->relayAckTxCompleteCount()),
                    static_cast<unsigned long>(gNode->relayAckTxFailCount()),
                    static_cast<unsigned long>(gNode->relayAckRetryCount()),
                    static_cast<unsigned long>(gNode->relayAckForwardQueueFullCount()),
                    static_cast<unsigned long>(gNode->relayParentUnavailableCount()),
                    static_cast<unsigned long>(gNode->securityRejectCount()),
                    gNode->lastSecurityRejectReason(),
                    static_cast<unsigned long>(gNode->staleSeqRejectCount()),
                    gNode->voltageSensor().adcPin(),
                    gNode->voltageSensor().isCalibrationVerified() ? "YES" : "NO",
                    static_cast<unsigned>(vm.status),
                    gNode->isTimeValid() ? "YES" : "NO");
            }
            gSerialBuf.clear();
        } else if (gSerialBuf.length() < 96) {
            gSerialBuf += ch;
        }
    }
}

bool initPoleLora() {
    const auto& pins = mscb::pole::kConfigurablePoleLoraPins;
    Serial.printf("[PoleLoRa] Resolved RA-02 pin map: NSS=%d RST=%d DIO0=%d SCK=%d MISO=%d MOSI=%d (VCC=3.3V)\n",
                  pins.nss, pins.rst, pins.dio0, pins.sck, pins.miso, pins.mosi);

    if (!mscb::pole::validatePoleLoraPins(pins)) {
        Serial.println("[PoleLoRa] ERROR: Invalid Pole RA-02 GPIO configuration; SPI/LoRa init skipped.");
        return false;
    }

    if (!SPI.begin(pins.sck, pins.miso, pins.mosi, pins.nss)) {
        Serial.println("[PoleLoRa] ERROR: SPI.begin() failed for Pole RA-02.");
        return false;
    }
    LoRa.setPins(pins.nss, pins.rst, pins.dio0);

    const auto& rf = mscb::lora::kActiveRadioConfig;
    if (!LoRa.begin(rf.frequencyHz)) {
        Serial.println("[PoleLoRa] ERROR: LoRa.begin(433E6) failed. Check RA-02 wiring & 3.3V power.");
        return false;
    }

    LoRa.setSpreadingFactor(rf.spreadingFactor);
    LoRa.setSignalBandwidth(rf.signalBandwidth);
    LoRa.setCodingRate4(rf.codingRateDenom);
    LoRa.setPreambleLength(rf.preambleSymbols);
    LoRa.setTxPower(rf.txPowerDbm);
    LoRa.setSyncWord(rf.syncWord);
    if (rf.crcEnabled) {
        LoRa.enableCrc();
    } else {
        LoRa.disableCrc();
    }
    LoRa.receive();

    Serial.printf("[PoleLoRa] Ready: freq=%ld Hz SF%u BW=%ld Hz CR=4/%u Preamble=%u CRC=%s TX=%u dBm Sync=0x%02X\n",
                  rf.frequencyHz,
                  rf.spreadingFactor,
                  rf.signalBandwidth,
                  rf.codingRateDenom,
                  static_cast<unsigned>(rf.preambleSymbols),
                  rf.crcEnabled ? "ON" : "OFF",
                  rf.txPowerDbm,
                  rf.syncWord);
    return true;
}

} // namespace

void evaluatePoleBootValidation() {
    if (gBootValidator.isLocalValidationComplete()) {
        return;
    }
    if (gBootValidator.state() == mscb::ota::OtaBootState::ROLLBACK_FAILED ||
        gBootValidator.state() == mscb::ota::OtaBootState::LOCAL_HEALTH_FAILED ||
        gBootValidator.state() == mscb::ota::OtaBootState::ROLLBACK_REQUESTED) {
        return;
    }

    mscb::ota::OtaLocalHealthChecks checks;
    checks.runningPartitionValid = gBootValidator.runningPartition().valid;
    checks.appDescReadable       = gBootValidator.runningPartition().appDescReadable;
    checks.sessionMatchesTarget  =
        (gBootCtx.pendingOtaSess == 0) ||
        (gBootCtx.pendingOtaTargetPart == 0) ||
        (gBootValidator.runningPartition().address == gBootCtx.pendingOtaTargetPart);

    checks.nvsAccessible = gBootCtx.nvsOpened;
    checks.identityValid = (gNode != nullptr) &&
                           (gNode->selfId() >= 2) &&
                           (gNode->selfId() <= mscb::security::kMaxNonceSenderId);
    checks.configValid   = gBootCtx.configValid;

    checks.securityRequired  = gBootValidator.isTrialBoot() || gBootCtx.meshKeyPresentInNvs;
    checks.meshKeyLoaded     = (gNode != nullptr) && gNode->isSecurityReady();
    checks.nonceManagerReady = (gNode != nullptr) &&
                               (gNode->securityStatus() == mscb::security::NonceManagerStatus::READY);

    checks.radioRequired    = true;
    checks.radioInitialized = gRadioReady;
    checks.storageHealthy   = true;
    checks.meshInitialized  = (gNode != nullptr) && gBootCtx.relayPinValid && gBootCtx.zmptPinValid;
    checks.servicesInitialized = true;

    if (!checks.allRequiredPassed()) {
        checks.fatalInitError = true;
        checks.fatalReason    = checks.describeFailure();
    }

    const auto nextState = gBootValidator.evaluate(checks, millis());
    if (nextState == mscb::ota::OtaBootState::APP_MARKED_VALID ||
        nextState == mscb::ota::OtaBootState::GW_CONFIRM_PENDING) {
        Serial.printf("[PoleOTA] Trial firmware passed local health checks -> marked VALID (%s).\n",
                      mscb::ota::OtaBootValidator::stateToString(nextState));
    } else if (nextState == mscb::ota::OtaBootState::ROLLBACK_FAILED ||
               nextState == mscb::ota::OtaBootState::LOCAL_HEALTH_FAILED) {
        Serial.printf("[PoleOTA] CRITICAL: Trial boot health check failed (%s), state=%s err=%ld.\n",
                      gBootValidator.failureReason().c_str(),
                      mscb::ota::OtaBootValidator::stateToString(nextState),
                      static_cast<long>(gBootValidator.lastApiError()));
    }
}

void setup() {
    Serial.begin(115200);
    delay(200);

    const uint64_t poleId = mscb::mesh::normalizePoleIdFromMac(ESP.getEfuseMac());
    gNode = new mscb::pole::PoleMeshNode(poleId);
    gNode->setNonceStore(&gPoleNonceStore);
    gNode->setOtaSessionStore(&gOtaSessionStore);

    const bool zmptOk = gNode->voltageSensor().begin();
    loadSavedConfig(*gNode, gBootCtx);
    const bool relayOk = gRelayReadyAtBoot;
    gBootCtx.relayPinValid = gNode->relay().isPinValid();
    gBootCtx.zmptPinValid  = zmptOk;

    const esp_partition_t* nextOtaPart = esp_ota_get_next_update_partition(nullptr);
    if (nextOtaPart) {
        gNode->setPendingOtaTargetPartition(nextOtaPart->address);
    }

    gBootValidator.setPreRollbackCallback(&onPrePoleRollback, &gOtaSessionStore);
    const auto bootState = gBootValidator.begin(
        millis(),
        gBootCtx.pendingOtaSess,
        gBootCtx.pendingOtaTargetPart,
        gBootCtx.rolledBackOtaSess);

    if (bootState == mscb::ota::OtaBootState::ROLLED_BACK_RECOVERY) {
        const uint32_t rbSess = gBootValidator.rolledBackSessionId();
        gOtaSessionStore.saveRolledBackSession(rbSess);
        gOtaSessionStore.clearPendingSession();
        gOtaSessionStore.clearPendingTargetPartition();
        gNode->setRolledBackOtaSession(rbSess);
        Serial.printf("[PoleOTA] WARNING: Rollback detected for OTA session=%lu; reporting ROLLBACK_DETECTED.\n",
                      static_cast<unsigned long>(rbSess));
    } else if (gBootCtx.pendingOtaSess != 0) {
        gNode->setPendingOtaVerifySession(gBootCtx.pendingOtaSess);
        Serial.printf("[PoleOTA] Restored pending post-OTA verification session=%lu (retained in NVS until Gateway ACK).\n",
                      static_cast<unsigned long>(gBootCtx.pendingOtaSess));
    }
    gNode->setOtaBootValidator(&gBootValidator);
    gNode->setDiagCallback(&onPoleDiagEvent, nullptr);

    gRadioReady = initPoleLora();

    Serial.println("====================================================");
    Serial.printf("MSCB Smart Street Light Pole (%s)\n", MSCB_FW_VERSION);
    Serial.printf("Pole Hardware ID: %s | BootState=%s (%s)\n",
                  mscb::mesh::formatNodeId(poleId).c_str(),
                  mscb::ota::OtaBootValidator::stateToString(bootState),
                  mscb::ota::OtaBootValidator::imageStateToString(gBootValidator.initialImageState()));
    Serial.printf("LoRa Radio Status: %s | Parent=%s | Backup=%s | Hops=%u\n",
                  gRadioReady ? "READY" : "FAILED",
                  gNode->hasParent() ? mscb::mesh::formatNodeId(gNode->primaryParentId()).c_str() : "NONE",
                  gNode->backupParentId() ? mscb::mesh::formatNodeId(gNode->backupParentId()).c_str() : "NONE",
                  static_cast<unsigned>(gNode->hopCount()));
    Serial.printf("Relay GPIO: %d (Polarity=%s, Init=%s) | ZMPT101B ADC GPIO: %d (PinOK=%s, Cal=%s)\n",
                  gNode->relay().pin(),
                  mscb::pole::RelayDriver::polarityToString(gNode->relay().polarity()),
                  relayOk ? "READY" : "UNCONFIRMED/BLOCKED",
                  gNode->voltageSensor().adcPin(),
                  zmptOk ? "YES" : "INVALID",
                  gNode->voltageSensor().isCalibrationVerified() ? "YES" : "UNCALIBRATED");
    if (!gNode->relay().isPolarityConfirmed()) {
        Serial.println("[PoleRelay] Relay polarity UNCONFIRMED — GPIO 26 kept disabled. After inspecting hardware, set via Serial: SET_RELAY_POLARITY ACTIVE_LOW | ACTIVE_HIGH");
    }
    Serial.printf("Restored: DesiredRelay=%d | SchedEnabled=%s | LastSEQ=%lu\n",
                  gNode->desiredRelayOn(),
                  gNode->scheduler().schedule().enabled ? "YES" : "NO",
                  static_cast<unsigned long>(gNode->lastExecutedSeq()));
    Serial.println("====================================================");
}

void loop() {
    pollSerialProvisioning();

    evaluatePoleBootValidation();

    if (!gBootValidator.isLocalValidationComplete()) {
        if (!gBootFailureLogged &&
            (gBootValidator.state() == mscb::ota::OtaBootState::ROLLBACK_FAILED ||
             gBootValidator.state() == mscb::ota::OtaBootState::LOCAL_HEALTH_FAILED)) {
            gBootFailureLogged = true;
            Serial.printf("[PoleOTA] Boot halted in %s: %s\n",
                          mscb::ota::OtaBootValidator::stateToString(gBootValidator.state()),
                          gBootValidator.failureReason().c_str());
        }
        delay(50);
        return;
    }

    if (!gNode || !gRadioReady) {
        delay(50);
        return;
    }

    const uint32_t now = millis();

    // Sample ZMPT101B AC voltage periodically (every 5s)
    if (gLastVoltageSampleMs == 0 || (now - gLastVoltageSampleMs >= 5000)) {
        gLastVoltageSampleMs = now;
        gNode->voltageSensor().sampleHardware(now);
    }

    int packetSize = LoRa.parsePacket();
    while (packetSize > 0) {
        uint8_t buf[255];
        size_t len = 0;
        while (LoRa.available() && len < sizeof(buf)) {
            buf[len++] = static_cast<uint8_t>(LoRa.read());
        }
        while (LoRa.available()) {
            (void)LoRa.read();
        }
        const int16_t rssi = static_cast<int16_t>(LoRa.packetRssi());
        const float snr    = LoRa.packetSnr();

        mscb::mesh::MeshPacket pkt;
        if (mscb::mesh::decodePacket(buf, len, pkt)) {
            gNode->onReceivePacket(pkt, rssi, snr, now);
        }
        packetSize = LoRa.parsePacket();
    }

    gNode->tick(now);
    persistRuntimeState(*gNode);

    if (gTxPacer.canTransmitRadio(millis())) {
        mscb::mesh::MeshPacket txPkt;
        if (gNode->popTxPacket(txPkt)) {
            uint8_t wire[mscb::mesh::kMaxPacketBytes];
            size_t wireLen = 0;
            if (mscb::mesh::encodePacket(txPkt, wire, sizeof(wire), wireLen)) {
                if (LoRa.beginPacket()) {
                    LoRa.write(wire, wireLen);
                    const bool ok = (LoRa.endPacket() == 1);
                    LoRa.receive();
                    gTxPacer.onRadioTxComplete(wireLen, millis());
                    if (txPkt.msgType == mscb::mesh::MeshMsgType::DISCOVERY_REPORT) {
                        Serial.printf("[PoleLoRa] Discovery report local TX %s (next_hop=%s; Gateway RX unconfirmed until ROUTE_ASSIGN).\n",
                                      ok ? "OK" : "FAILED",
                                      mscb::mesh::formatNodeId(txPkt.nextHopId).c_str());
                    }
                    gNode->reportTxPacketCompleted(txPkt, ok, now);
                } else {
                    LoRa.receive();
                }
            }
        }
    }

    if (gNode->consumeOtaPersistFailure()) {
        const esp_partition_t* running = esp_ota_get_running_partition();
        if (running) {
            esp_ota_set_boot_partition(running);
        }
        Serial.println("[PoleOTA] ERROR: Failed to persist ota_psess in NVS; aborted OTA reboot.");
    }

    if (gNode->shouldRebootForOta()) {
        const uint32_t sess = gNode->pendingOtaSessionId();
        const esp_partition_t* bootPart = esp_ota_get_boot_partition();
        const uint32_t targetAddr = bootPart ? bootPart->address : gNode->pendingOtaTargetPartition();
        const bool sessPersisted = (sess != 0) &&
            ((gOtaSessionStore.loadPendingSession() == sess) || gOtaSessionStore.savePendingSession(sess));
        const bool partPersisted = (targetAddr == 0) ||
            ((gOtaSessionStore.loadPendingTargetPartition() == targetAddr) ||
             gOtaSessionStore.savePendingTargetPartition(targetAddr));
        if (!sessPersisted || !partPersisted) {
            const esp_partition_t* running = esp_ota_get_running_partition();
            if (running) {
                esp_ota_set_boot_partition(running);
            }
            gOtaSessionStore.clearPendingSession();
            gOtaSessionStore.clearPendingTargetPartition();
            gNode->cancelPendingOtaReboot();
            gNode->clearPendingOtaVerify();
            Serial.println("[PoleOTA] ERROR: NVS verification of ota_psess/ota_tpart failed; reboot aborted.");
        } else {
            Serial.println("[PoleOTA] Verified SHA-256, image header & NVS ota_psess. Rebooting to activate new firmware...");
            delay(300);
            ESP.restart();
        }
    }

    if (now - gLastStatusMs >= 15000) {
        gLastStatusMs = now;
        const auto& vm = gNode->voltageSensor().latest();
        Serial.printf("[Pole] id=%s parent=%s backup=%s hops=%u gw_rx=%lu disc_q=%lu route_rx=%lu "
                      "relay=%u volt_st=%u volt=%.1fV hb=%lu time=%s\n",
                      mscb::mesh::formatNodeId(gNode->selfId()).c_str(),
                      gNode->hasParent() ? mscb::mesh::formatNodeId(gNode->primaryParentId()).c_str() : "NONE",
                      gNode->backupParentId() ? mscb::mesh::formatNodeId(gNode->backupParentId()).c_str() : "NONE",
                      static_cast<unsigned>(gNode->hopCount()),
                      static_cast<unsigned long>(gNode->gatewayBeaconRxCount()),
                      static_cast<unsigned long>(gNode->discoveryQueuedCount()),
                      static_cast<unsigned long>(gNode->routeAssignRxCount()),
                      static_cast<unsigned>(gNode->relay().currentState()),
                      static_cast<unsigned>(vm.status),
                      vm.valid ? (static_cast<double>(vm.voltageDeciV) / 10.0) : 0.0,
                      static_cast<unsigned long>(gNode->heartbeatSentCount()),
                      gNode->isTimeValid() ? "SYNCED" : "UNSYNCED");
    }
}
