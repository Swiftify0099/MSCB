#include <Arduino.h>
#include <LoRa.h>
#include <Preferences.h>
#include <SPI.h>
#include <Update.h>
#include <cstring>
#include <esp_ota_ops.h>
#include <esp_system.h>

#include "src/arduino_lora_rx_bus.h"
#include "src/gateway_reliability.h"
#include "src/lora_radio_config.h"
#include "src/mesh_protocol.h"
#include "src/pole_mesh_node.h"
#include "src/pole_pins.h"
#include "src/sx1278_rx_diag.h"

#ifndef MSCB_FW_VERSION
#define MSCB_FW_VERSION "5.0.0-phase5"
#endif

#if !defined(MSCB_NATIVE_TEST) && defined(__has_include)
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
constexpr char kKeyHighSeq[]       = "hi_seq";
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
    bool        nvsOpened            = false;
    bool        regStateKeyPresent   = false;
    bool        regStateCorrupt      = false;
    const char* regStateSourceStr    = "NVS_UNAVAILABLE";
    bool        configValid          = false;
    bool        meshKeyPresentInNvs  = false;
    bool        relayPinValid        = false;
    bool        relayNvsConflict     = false;
    bool        zmptPinValid         = false;
    const char* relayPolarityDiag    = "";
    uint32_t    pendingOtaSess       = 0;
    uint32_t    pendingOtaTargetPart = 0;
    uint32_t    rolledBackOtaSess    = 0;
};

mscb::pole::PoleMeshNode* gNode = nullptr;
mscb::mesh::RegStateWire gLastSavedState = mscb::mesh::RegStateWire::UNREGISTERED_OR_PENDING;
uint32_t gLastSavedSeq = 0;
uint32_t gLastSavedHighSeq = 0;
int8_t gLastSavedDesiredRelay = -1;
mscb::PoleSchedule gLastSavedSched{};
uint32_t gBootEpoch = 1;
bool gRadioReady = false;
uint32_t gLastLoraRetryMs = 0;
uint32_t gLastStatusMs = 0;
uint32_t gLastGwBeaconLogMs = 0;
uint32_t gLastDiscDeferLogMs = 0;
uint32_t gLastSecRejectLogMs = 0;
uint32_t gLastAckDiagLogMs = 0;
uint32_t gLastRelayCmdDiagLogMs = 0;
uint32_t gLastRxDecodeFailLogMs = 0;
uint32_t gLastRxIrqOrFifoLogMs = 0;
uint32_t gLastGwBeaconRejectLogMs = 0;
uint32_t gLastLoggedBeaconRejectTotal = 0;
uint32_t gTxBeginPacketFailCount = 0;
uint32_t gTxWriteFailCount = 0;
uint32_t gTxEndPacketFailCount = 0;
uint32_t gLastTxStageFailLogMs = 0;
mscb::lora::Sx1278RxDiagState gPoleSx1278Diag{};
uint32_t gLastDiagCmdId = 0;
uint32_t gLastDiagSeq = 0;
char     gLastDiagAuth[24] = "";
char     gLastDiagExec[24] = "";
bool gLoadedMeshKeyPresent = false;
std::string gLoadedMeshKeyFingerprint = "NONE";
bool gLoadedMeshKeyCorrupt = false;
bool gRelayReadyAtBoot = false;
std::string gSelfPoleIdHex = "UNINIT";
mscb::ResetReasonCode gPoleResetReason = mscb::ResetReasonCode::UNKNOWN;
PoleBootContext gBootCtx{};

mscb::ResetReasonCode mapPoleEspResetReason(esp_reset_reason_t reason) {
    switch (reason) {
        case ESP_RST_POWERON:    return mscb::ResetReasonCode::POWERON;
        case ESP_RST_EXT:        return mscb::ResetReasonCode::EXT;
        case ESP_RST_SW:         return mscb::ResetReasonCode::SW;
        case ESP_RST_PANIC:      return mscb::ResetReasonCode::PANIC;
        case ESP_RST_INT_WDT:    return mscb::ResetReasonCode::INT_WDT;
        case ESP_RST_TASK_WDT:   return mscb::ResetReasonCode::TASK_WDT;
        case ESP_RST_WDT:        return mscb::ResetReasonCode::WDT;
        case ESP_RST_DEEPSLEEP:  return mscb::ResetReasonCode::DEEPSLEEP;
        case ESP_RST_BROWNOUT:   return mscb::ResetReasonCode::BROWNOUT;
        case ESP_RST_SDIO:       return mscb::ResetReasonCode::SDIO;
#ifdef ESP_RST_USB
        case ESP_RST_USB:        return mscb::ResetReasonCode::USB;
#endif
#ifdef ESP_RST_JTAG
        case ESP_RST_JTAG:       return mscb::ResetReasonCode::JTAG;
#endif
#ifdef ESP_RST_PWR_GLITCH
        case ESP_RST_PWR_GLITCH: return mscb::ResetReasonCode::PWR_GLITCH;
#endif
#ifdef ESP_RST_CPU_LOCKUP
        case ESP_RST_CPU_LOCKUP: return mscb::ResetReasonCode::CPU_LOCKUP;
#endif
        default:                 return mscb::ResetReasonCode::UNKNOWN;
    }
}

mscb::pole::PoleLoraDiagContext buildPoleLoraDiagContext(uint32_t nowMs) {
    const auto& pins = mscb::pole::kConfigurablePoleLoraPins;
    const auto& rf   = mscb::lora::kActiveRadioConfig;
    mscb::pole::PoleLoraDiagContext ctx;
    ctx.loraInitialized   = gRadioReady;
    ctx.pinNss            = pins.nss;
    ctx.pinRst            = pins.rst;
    ctx.pinDio0           = pins.dio0;
    ctx.pinSck            = pins.sck;
    ctx.pinMiso           = pins.miso;
    ctx.pinMosi           = pins.mosi;
    ctx.frequencyHz       = rf.frequencyHz;
    ctx.spreadingFactor   = rf.spreadingFactor;
    ctx.signalBandwidthHz = rf.signalBandwidth;
    ctx.codingRateDenom   = rf.codingRateDenom;
    ctx.preambleSymbols   = rf.preambleSymbols;
    ctx.crcEnabled        = rf.crcEnabled;
    ctx.txPowerDbm        = rf.txPowerDbm;
    ctx.syncWord          = rf.syncWord;
    ctx.implicitHeader    = rf.implicitHeader;
    ctx.nowMs             = nowMs;
    ctx.protocolVersion        = mscb::mesh::kProtocolVersion;
    ctx.fwVersion              = MSCB_FW_VERSION;
    ctx.regStateSource         = gBootCtx.regStateSourceStr;
    ctx.nvsOpened              = gBootCtx.nvsOpened;
    ctx.txBeginPacketFailCount = gTxBeginPacketFailCount;
    ctx.txWriteFailCount       = gTxWriteFailCount;
    ctx.txEndPacketFailCount   = gTxEndPacketFailCount;
    ctx.sx1278                 = gPoleSx1278Diag;
    return ctx;
}

const char* selfIdStr() {
    return gSelfPoleIdHex.c_str();
}

void onPoleRelayDiag(const mscb::pole::RelayCmdDiagTrace& tr, void*) {
    const uint32_t now = millis();
    const bool sameRepeatFailure =
        (tr.commandId == gLastDiagCmdId) &&
        (tr.seq == gLastDiagSeq) &&
        (std::strcmp(tr.authResult, gLastDiagAuth) == 0) &&
        (std::strcmp(tr.execStatus, gLastDiagExec) == 0) &&
        (std::strcmp(tr.authResult, "OK") != 0 || std::strcmp(tr.decision, "SKIPPED") == 0);
    if (sameRepeatFailure && gLastRelayCmdDiagLogMs != 0 && (now - gLastRelayCmdDiagLogMs < 2000UL)) {
        return;
    }
    gLastRelayCmdDiagLogMs = now;
    gLastDiagCmdId = tr.commandId;
    gLastDiagSeq   = tr.seq;
    std::snprintf(gLastDiagAuth, sizeof(gLastDiagAuth), "%s", tr.authResult);
    std::snprintf(gLastDiagExec, sizeof(gLastDiagExec), "%s", tr.execStatus);

    Serial.printf(
        "[PoleCmdDiag] id=%s cmd_rx=%lu pkt_id=%lu origin=%s dest=%s route=%s %s nonce=%s "
        "auth=%s target=%s cmd=#%lu seq=%lu decision=%s exec=%s ack_seal=%s ack_q=%s ack_tx=%s ack_retry=%s\n",
        selfIdStr(),
        static_cast<unsigned long>(tr.cmdRxSeqNumber),
        static_cast<unsigned long>(tr.packetId),
        tr.originResult,
        tr.destResult,
        tr.routeResult,
        tr.keyPresent ? "KEY_PRESENT" : "KEY_MISSING",
        mscb::security::NonceManager::statusToString(tr.nonceStatus),
        tr.authResult,
        tr.authenticatedTargetId ? mscb::mesh::formatNodeId(tr.authenticatedTargetId).c_str() : "NONE",
        static_cast<unsigned long>(tr.commandId),
        static_cast<unsigned long>(tr.seq),
        tr.decision,
        tr.execStatus,
        tr.ackSealResult,
        tr.ackQueueResult,
        tr.ackTxResult,
        tr.ackRetryStatus);
}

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
                Serial.printf("[PoleMesh] id=%s GATEWAY_BEACON received (rssi=%d dBm)\n",
                              selfIdStr(),
                              static_cast<int>(rssi));
            }
            break;
        case mscb::pole::PoleDiagEvent::PARENT_SELECTED:
            Serial.printf("[PoleMesh] id=%s Parent selected: primary=%s backup=%s hops=%u rssi=%d\n",
                          selfIdStr(),
                          mscb::mesh::formatNodeId(primaryParentId).c_str(),
                          backupParentId ? mscb::mesh::formatNodeId(backupParentId).c_str() : "NONE",
                          static_cast<unsigned>(hopCount),
                          static_cast<int>(rssi));
            break;
        case mscb::pole::PoleDiagEvent::PARENT_CHANGED:
            Serial.printf("[PoleMesh] id=%s Parent changed: primary=%s backup=%s hops=%u rssi=%d\n",
                          selfIdStr(),
                          mscb::mesh::formatNodeId(primaryParentId).c_str(),
                          backupParentId ? mscb::mesh::formatNodeId(backupParentId).c_str() : "NONE",
                          static_cast<unsigned>(hopCount),
                          static_cast<int>(rssi));
            break;
        case mscb::pole::PoleDiagEvent::PARENT_LOST:
            Serial.printf("[PoleMesh] id=%s Parent lost (previous=%s); waiting for new beacons.\n",
                          selfIdStr(),
                          mscb::mesh::formatNodeId(primaryParentId).c_str());
            break;
        case mscb::pole::PoleDiagEvent::DISCOVERY_QUEUED:
            Serial.printf("[PoleMesh] id=%s Discovery report queued (next_hop=%s hops=%u)\n",
                          selfIdStr(),
                          mscb::mesh::formatNodeId(primaryParentId).c_str(),
                          static_cast<unsigned>(hopCount));
            break;
        case mscb::pole::PoleDiagEvent::DISCOVERY_RETRY_QUEUED:
            Serial.printf("[PoleMesh] id=%s Discovery report retry queued (next_hop=%s hops=%u)\n",
                          selfIdStr(),
                          mscb::mesh::formatNodeId(primaryParentId).c_str(),
                          static_cast<unsigned>(hopCount));
            break;
        case mscb::pole::PoleDiagEvent::DISCOVERY_TX_DEFERRED:
            if (gLastDiscDeferLogMs == 0 || (now - gLastDiscDeferLogMs >= 5000UL)) {
                gLastDiscDeferLogMs = now;
                Serial.printf("[PoleMesh] id=%s Discovery report deferred (TX queue full); will retry.\n",
                              selfIdStr());
            }
            break;
        case mscb::pole::PoleDiagEvent::ROUTE_ASSIGN_RX:
            Serial.printf("[PoleMesh] id=%s Route assignment received: regState=%u assignedParent=%s\n",
                          selfIdStr(),
                          static_cast<unsigned>(regState),
                          mscb::mesh::formatNodeId(primaryParentId).c_str());
            break;
        case mscb::pole::PoleDiagEvent::RELAY_CMD_REJECTED_NO_KEY:
            if (gLastSecRejectLogMs == 0 || (now - gLastSecRejectLogMs >= 5000UL)) {
                gLastSecRejectLogMs = now;
                const bool keyPresent = gNode ? gNode->hasSuppliedMeshKey() : gLoadedMeshKeyPresent;
                Serial.printf("[PoleSec] id=%s Rejected RELAY_CMD: %s (NONCE_STATUS=%s)\n",
                              selfIdStr(),
                              keyPresent ? "KEY_PRESENT/NONCE_NOT_READY" : "KEY_MISSING",
                              mscb::security::NonceManager::statusToString(
                                  static_cast<mscb::security::NonceManagerStatus>(rssi)));
            }
            break;
        case mscb::pole::PoleDiagEvent::RELAY_CMD_REJECTED_AUTH_FAIL:
            if (gLastSecRejectLogMs == 0 || (now - gLastSecRejectLogMs >= 5000UL)) {
                gLastSecRejectLogMs = now;
                const std::string fp = gNode ? gNode->meshKeyFingerprint() : gLoadedMeshKeyFingerprint;
                Serial.printf("[PoleSec] id=%s Rejected RELAY_CMD: AES-GCM authentication failed (KEY_FINGERPRINT=%s).\n",
                              selfIdStr(),
                              fp.c_str());
            }
            break;
        case mscb::pole::PoleDiagEvent::RELAY_CMD_REJECTED_ROUTE:
            if (gLastSecRejectLogMs == 0 || (now - gLastSecRejectLogMs >= 5000UL)) {
                gLastSecRejectLogMs = now;
                Serial.printf("[PoleSec] id=%s Rejected RELAY_CMD: invalid route envelope.\n", selfIdStr());
            }
            break;
        case mscb::pole::PoleDiagEvent::RELAY_CMD_REJECTED_TARGET:
            if (gLastSecRejectLogMs == 0 || (now - gLastSecRejectLogMs >= 5000UL)) {
                gLastSecRejectLogMs = now;
                Serial.printf("[PoleSec] id=%s Rejected RELAY_CMD: target/origin validation failed (node=%s).\n",
                              selfIdStr(),
                              mscb::mesh::formatNodeId(primaryParentId).c_str());
            }
            break;
        case mscb::pole::PoleDiagEvent::RELAY_CMD_REJECTED_STALE_SEQ:
            if (gLastSecRejectLogMs == 0 || (now - gLastSecRejectLogMs >= 5000UL)) {
                gLastSecRejectLogMs = now;
                Serial.printf("[PoleRelay] id=%s Rejected RELAY_CMD: stale or conflicting SEQ.\n", selfIdStr());
            }
            break;
        case mscb::pole::PoleDiagEvent::RELAY_CMD_DUPLICATE_RESEND:
            if (gLastAckDiagLogMs == 0 || (now - gLastAckDiagLogMs >= 2000UL)) {
                gLastAckDiagLogMs = now;
                Serial.printf("[PoleRelay] id=%s Identical duplicate RELAY_CMD received; resending stored ACK without re-toggling.\n",
                              selfIdStr());
            }
            break;
        case mscb::pole::PoleDiagEvent::RELAY_CMD_UNCONFIGURED:
            Serial.printf("[PoleRelay] id=%s RELAY_CMD authenticated but polarity UNCONFIRMED — GPIO %d not driven; sent RELAY_UNCONFIGURED ACK.\n",
                          selfIdStr(),
                          gNode ? gNode->relay().pin() : POLE_RELAY_PIN);
            break;
        case mscb::pole::PoleDiagEvent::RELAY_CMD_EXEC_OK:
            Serial.printf("[PoleRelay] id=%s Executed RELAY_CMD: state=%s gpio_readback=%d\n",
                          selfIdStr(),
                          regState == static_cast<uint8_t>(mscb::security::RelayOutputState::ON) ? "ON" : "OFF",
                          static_cast<int>(rssi));
            break;
        case mscb::pole::PoleDiagEvent::RELAY_CMD_EXEC_FAILED:
            Serial.printf("[PoleRelay] id=%s ERROR: Relay execution failed (execStatus=%u, gpio_readback=%d); state remains UNKNOWN.\n",
                          selfIdStr(),
                          static_cast<unsigned>(regState),
                          static_cast<int>(rssi));
            break;
        case mscb::pole::PoleDiagEvent::RELAY_ACK_NO_PARENT:
            if (gLastAckDiagLogMs == 0 || (now - gLastAckDiagLogMs >= 5000UL)) {
                gLastAckDiagLogMs = now;
                Serial.printf("[PoleAck] id=%s Cannot send RELAY_ACK: parent unavailable.\n", selfIdStr());
            }
            break;
        case mscb::pole::PoleDiagEvent::RELAY_ACK_SEAL_FAILED:
            if (gLastAckDiagLogMs == 0 || (now - gLastAckDiagLogMs >= 5000UL)) {
                gLastAckDiagLogMs = now;
                Serial.printf("[PoleAck] id=%s ERROR: RELAY_ACK AES-GCM seal failed (NONCE_STATUS=%s).\n",
                              selfIdStr(),
                              mscb::security::NonceManager::statusToString(
                                  static_cast<mscb::security::NonceManagerStatus>(rssi)));
            }
            break;
        case mscb::pole::PoleDiagEvent::RELAY_ACK_QUEUE_FULL_RETAINED:
            if (gLastAckDiagLogMs == 0 || (now - gLastAckDiagLogMs >= 2000UL)) {
                gLastAckDiagLogMs = now;
                Serial.printf("[PoleAck] id=%s TX queue full; retained encrypted RELAY_ACK packet for retry (pending=%d).\n",
                              selfIdStr(),
                              static_cast<int>(rssi));
            }
            break;
        case mscb::pole::PoleDiagEvent::RELAY_ACK_TX_DONE:
            Serial.printf("[PoleAck] id=%s Local RF TX completed (next_hop=%s, ack_tx_done=%d; Gateway RX unconfirmed until verified).\n",
                          selfIdStr(),
                          mscb::mesh::formatNodeId(primaryParentId).c_str(),
                          static_cast<int>(rssi));
            break;
        case mscb::pole::PoleDiagEvent::RELAY_ACK_TX_FAIL_RETAINED:
            if (gLastAckDiagLogMs == 0 || (now - gLastAckDiagLogMs >= 2000UL)) {
                gLastAckDiagLogMs = now;
                Serial.printf("[PoleAck] id=%s Local RF TX failed; retained encrypted RELAY_ACK for retry (pending=%d).\n",
                              selfIdStr(),
                              static_cast<int>(rssi));
            }
            break;
        case mscb::pole::PoleDiagEvent::RELAY_ACK_FWD_QUEUE_FULL_RETAINED:
            if (gLastAckDiagLogMs == 0 || (now - gLastAckDiagLogMs >= 2000UL)) {
                gLastAckDiagLogMs = now;
                Serial.printf("[PoleAck] id=%s Intermediate TX queue/parent unavailable; retained upstream RELAY_ACK (pending=%d).\n",
                              selfIdStr(),
                              static_cast<int>(rssi));
            }
            break;
        case mscb::pole::PoleDiagEvent::RELAY_ACK_RETRY_QUEUED:
            Serial.printf("[PoleAck] id=%s Retained encrypted RELAY_ACK enqueued on retry (retries=%d).\n",
                          selfIdStr(),
                          static_cast<int>(rssi));
            break;
        case mscb::pole::PoleDiagEvent::RELAY_ACK_DROPPED_MAX_RETRIES:
            Serial.printf("[PoleAck] id=%s ERROR: Pending RELAY_ACK dropped after max retries (%d).\n",
                          selfIdStr(),
                          static_cast<int>(rssi));
            break;
        case mscb::pole::PoleDiagEvent::ROUTE_ASSIGN_ACK_QUEUE_FULL_RETAINED:
            if (gLastAckDiagLogMs == 0 || (now - gLastAckDiagLogMs >= 2000UL)) {
                gLastAckDiagLogMs = now;
                Serial.printf("[PoleRoute] id=%s ROUTE_ASSIGN_ACK retained: TX queue full/busy (pending=%d).\n",
                              selfIdStr(),
                              static_cast<int>(rssi));
            }
            break;
        case mscb::pole::PoleDiagEvent::ROUTE_ASSIGN_ACK_TX_DONE:
            Serial.printf("[PoleRoute] id=%s ROUTE_ASSIGN_ACK RF TX completed (next_hop=%s, tx_ok=%d).\n",
                          selfIdStr(),
                          mscb::mesh::formatNodeId(primaryParentId).c_str(),
                          static_cast<int>(rssi));
            break;
        case mscb::pole::PoleDiagEvent::ROUTE_ASSIGN_ACK_TX_FAIL_RETAINED:
            if (gLastAckDiagLogMs == 0 || (now - gLastAckDiagLogMs >= 2000UL)) {
                gLastAckDiagLogMs = now;
                Serial.printf("[PoleRoute] id=%s ROUTE_ASSIGN_ACK RF TX failed; retained for retry (pending=%d).\n",
                              selfIdStr(),
                              static_cast<int>(rssi));
            }
            break;
        case mscb::pole::PoleDiagEvent::ROUTE_ASSIGN_ACK_RETRY_QUEUED:
            Serial.printf("[PoleRoute] id=%s Retained ROUTE_ASSIGN_ACK retry queued (retries=%d).\n",
                          selfIdStr(),
                          static_cast<int>(rssi));
            break;
        case mscb::pole::PoleDiagEvent::ROUTE_ASSIGN_ACK_DROPPED:
            Serial.printf("[PoleRoute] id=%s ERROR: Pending ROUTE_ASSIGN_ACK dropped after max retries (%d).\n",
                          selfIdStr(),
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
        Serial.printf("Pole %s | [Pole] ERROR: Failed to open NVS Preferences namespace.\n", selfIdStr());
        return;
    }
    outCtx.nvsOpened = true;

    const bool hasRegKey = prefs.isKey(kKeyRegState);
    uint8_t st           = 0;
    if (!hasRegKey) {
        outCtx.regStateKeyPresent = false;
        outCtx.regStateCorrupt    = false;
        outCtx.regStateSourceStr  = "MISSING_DEFAULT_PENDING";
    } else {
        const uint8_t rawSt = prefs.getUChar(kKeyRegState, 0xFF);
        if (rawSt <= static_cast<uint8_t>(mscb::mesh::RegStateWire::DELETED)) {
            st                        = rawSt;
            outCtx.regStateKeyPresent = true;
            outCtx.regStateCorrupt    = false;
            outCtx.regStateSourceStr  = "VALID_STORED";
        } else {
            st                        = 0;
            outCtx.regStateKeyPresent = true;
            outCtx.regStateCorrupt    = true;
            outCtx.regStateSourceStr  = "INVALID_RESET_PENDING";
        }
    }
    const uint32_t seq   = prefs.getUInt(kKeyLastSeq, 0);
    const uint32_t hiSeq = prefs.getUInt(kKeyHighSeq, seq);
    const int8_t desR       = prefs.getChar(kKeyDesiredRelay, -1);
    const uint8_t savedPolRaw = prefs.getUChar(kKeyRelayPolarity, 0xFF);
    const auto polRes = mscb::pole::resolveOwnerLockedRelayPolarity((savedPolRaw != 0xFF), savedPolRaw);
    outCtx.relayNvsConflict  = polRes.conflictDetected;
    outCtx.relayPolarityDiag = polRes.diagnosticMessage;
    if (polRes.conflictDetected) {
        Serial.printf("Pole %s | [PoleRelay] CONFLICT DETECTED: %s (savedNvsRaw=%u).\n",
                      selfIdStr(),
                      polRes.diagnosticMessage,
                      static_cast<unsigned>(savedPolRaw));
    }
    if (polRes.nvsWriteRequired) {
        const uint8_t targetPol = static_cast<uint8_t>(polRes.effectivePolarity);
        const size_t pw = prefs.putUChar(kKeyRelayPolarity, targetPol);
        const uint8_t rb = prefs.getUChar(kKeyRelayPolarity, 0xFF);
        if (pw != sizeof(uint8_t) || rb != targetPol) {
            Serial.printf("Pole %s | [PoleRelay] ERROR: Failed to repair/verify NVS rel_pol=ACTIVE_HIGH.\n",
                          selfIdStr());
        } else {
            Serial.printf("Pole %s | [PoleRelay] Persisted and verified NVS rel_pol=%s.\n",
                          selfIdStr(),
                          mscb::pole::RelayDriver::polarityToString(polRes.effectivePolarity));
        }
    }

    node.relay().setConfig(POLE_RELAY_PIN, polRes.effectivePolarity);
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
    if (!meshKey.isEmpty() &&
        mscb::security::computeKeyFingerprintFromHex(meshKey.c_str()) == "NONE") {
        meshKeyCorrupt = true;
        meshKey = "";
    } else if (meshKey.isEmpty() && strlen(MSCB_MESH_AES_KEY_HEX) > 0) {
        if (mscb::security::computeKeyFingerprintFromHex(MSCB_MESH_AES_KEY_HEX) == "NONE") {
            Serial.printf("Pole %s | [PoleSec] ERROR: Build-time MSCB_MESH_AES_KEY_HEX is invalid; ignored.\n",
                          selfIdStr());
        } else if (node.provisionNewMeshKeyHex(MSCB_MESH_AES_KEY_HEX, gBootEpoch)) {
            meshKey = MSCB_MESH_AES_KEY_HEX;
            const size_t kw = prefs.putString(kKeyMeshKey, meshKey);
            const String rb = prefs.getString(kKeyMeshKey, "");
            if (kw == 0 || rb != meshKey) {
                meshKey = "";
                node.clearSecurityState();
                Serial.printf("Pole %s | [PoleSec] ERROR: Failed to persist bootstrapped mesh key.\n",
                              selfIdStr());
            } else {
                bootstrapKey = true;
            }
        } else {
            Serial.printf("Pole %s | [PoleSec] ERROR: Initial nonce provisioning failed (%s); mesh key disabled.\n",
                          selfIdStr(),
                          mscb::security::NonceManager::statusToString(node.securityStatus()));
        }
    }

    const uint32_t pendingOtaSess   = prefs.getUInt(kKeyOtaPendingSess, 0);
    const uint32_t pendingOtaTarget = prefs.getUInt(kKeyOtaTargetPart, 0);
    const uint32_t rolledBackSess   = prefs.getUInt(kKeyOtaRollbackSess, 0);
    prefs.end();

    std::string schedErr;
    const bool regValid = !outCtx.regStateCorrupt &&
                          (st <= static_cast<uint8_t>(mscb::mesh::RegStateWire::DELETED));
    const bool desValid = (desR >= -1 && desR <= 1);
    const bool schedValid = !sched.enabled || mscb::validatePoleSchedule(sched, schedErr);
    outCtx.configValid = (epochWritten == sizeof(uint32_t)) && regValid && desValid && schedValid && !meshKeyCorrupt;
    outCtx.meshKeyPresentInNvs = (meshKey.length() == 32) &&
                                 (mscb::security::computeKeyFingerprintFromHex(meshKey.c_str()) != "NONE");
    outCtx.pendingOtaSess = pendingOtaSess;
    outCtx.pendingOtaTargetPart = pendingOtaTarget;
    outCtx.rolledBackOtaSess = rolledBackSess;

    gLastSavedState        = static_cast<mscb::mesh::RegStateWire>(st);
    gLastSavedSeq          = seq;
    gLastSavedHighSeq      = (hiSeq >= seq) ? hiSeq : seq;
    gLastSavedDesiredRelay = desR;
    gLastSavedSched        = sched;
    gLoadedMeshKeyCorrupt  = meshKeyCorrupt;

    node.setBootEpoch(gBootEpoch);
    if (bootstrapKey) {
        gLastProvisionedMeshKeyHex = meshKey.c_str();
        gLoadedMeshKeyPresent      = true;
        gLoadedMeshKeyFingerprint  = mscb::security::computeKeyFingerprintFromHex(gLastProvisionedMeshKeyHex);
        Serial.printf("Pole %s | [PoleSec] KEY_PRESENT KEY_FINGERPRINT=%s NONCE_MANAGER_READY NONCE_FAILURE_REASON=NONE (bootstrapped)\n",
                      selfIdStr(),
                      gLoadedMeshKeyFingerprint.c_str());
    } else if (outCtx.meshKeyPresentInNvs) {
        gLastProvisionedMeshKeyHex = meshKey.c_str();
        gLoadedMeshKeyFingerprint  = mscb::security::computeKeyFingerprintFromHex(gLastProvisionedMeshKeyHex);
        gLoadedMeshKeyPresent      = (gLoadedMeshKeyFingerprint != "NONE");
        if (node.setSecurityKeyHex(meshKey.c_str(), gBootEpoch)) {
            Serial.printf("Pole %s | [PoleSec] KEY_PRESENT KEY_FINGERPRINT=%s NONCE_MANAGER_READY NONCE_FAILURE_REASON=NONE\n",
                          selfIdStr(),
                          gLoadedMeshKeyFingerprint.c_str());
        } else {
            Serial.printf("Pole %s | [PoleSec] %s KEY_FINGERPRINT=%s NONCE_MANAGER_FAILED NONCE_FAILURE_REASON=%s\n",
                          selfIdStr(),
                          gLoadedMeshKeyPresent ? "KEY_PRESENT" : "KEY_MISSING",
                          gLoadedMeshKeyFingerprint.c_str(),
                          mscb::security::NonceManager::statusToString(node.securityStatus()));
        }
    } else if (meshKeyCorrupt) {
        gLoadedMeshKeyPresent     = false;
        gLoadedMeshKeyFingerprint = "NONE";
        node.clearSecurityState();
        Serial.printf("Pole %s | [PoleSec] KEY_MISSING KEY_FINGERPRINT=NONE NONCE_MANAGER_FAILED NONCE_FAILURE_REASON=CORRUPT_KEY_IN_NVS\n",
                      selfIdStr());
        Serial.printf("Pole %s | [PoleSec] Provision matching key via Serial: SET_MESH_KEY <32hex>\n",
                      selfIdStr());
    } else {
        gLoadedMeshKeyPresent     = false;
        gLoadedMeshKeyFingerprint = "NONE";
        node.clearSecurityState();
        Serial.printf("Pole %s | [PoleSec] KEY_MISSING KEY_FINGERPRINT=NONE NONCE_MANAGER_FAILED NONCE_FAILURE_REASON=KEY_MISSING\n",
                      selfIdStr());
        Serial.printf("Pole %s | [PoleSec] Provision matching key via Serial: SET_MESH_KEY <32hex>\n",
                      selfIdStr());
    }

    // Power-failure recovery: restore persisted registration, SEQ guard,
    // desired relay operating state, and independent schedule.
    node.restorePersistedState(gLastSavedState, seq, desR, sched, gLastSavedHighSeq);
}

void persistRuntimeState(const mscb::pole::PoleMeshNode& node) {
    const auto currentState = node.regState();
    const uint32_t currentSeq = node.lastExecutedSeq();
    const uint32_t currentHighSeq = node.highestProcessedSeq();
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
        currentHighSeq == gLastSavedHighSeq &&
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
        if (currentHighSeq != gLastSavedHighSeq) {
            prefs.putUInt(kKeyHighSeq, currentHighSeq);
            gLastSavedHighSeq = currentHighSeq;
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
                    Serial.printf("[PoleSec] id=%s Mesh key rejected: must be 32 hexadecimal characters.\n", selfIdStr());
                } else {
                    Preferences prefsCheck;
                    if (!prefsCheck.begin(kPoleNvsNamespace, false)) {
                        Serial.printf("[PoleSec] id=%s ERROR: %s KEY_FINGERPRINT=%s NONCE_MANAGER_FAILED NONCE_FAILURE_REASON=NVS_UNAVAILABLE\n",
                                      selfIdStr(),
                                      gLoadedMeshKeyPresent ? "KEY_PRESENT" : "KEY_MISSING",
                                      gLoadedMeshKeyFingerprint.c_str());
                    } else {
                        prefsCheck.end();
                        if (gNode && gNode->provisionNewMeshKeyHex(hexKey.c_str(), gBootEpoch, gLastProvisionedMeshKeyHex)) {
                            Preferences prefs;
                            bool savedOk = false;
                            if (prefs.begin(kPoleNvsNamespace, false)) {
                                const size_t kw = prefs.putString(kKeyMeshKey, hexKey);
                                const String rb = prefs.getString(kKeyMeshKey, "");
                                prefs.end();
                                savedOk = (kw > 0 && rb == hexKey);
                            }
                            if (savedOk && gNode->isSecurityReady()) {
                                gLastProvisionedMeshKeyHex = hexKey.c_str();
                                gLoadedMeshKeyPresent      = true;
                                gLoadedMeshKeyFingerprint  = fp;
                                gLoadedMeshKeyCorrupt      = false;
                                Serial.printf("[PoleSec] id=%s KEY_PRESENT KEY_FINGERPRINT=%s NONCE_MANAGER_READY NONCE_FAILURE_REASON=NONE (saved to NVS, key redacted)\n",
                                              selfIdStr(),
                                              gLoadedMeshKeyFingerprint.c_str());
                            } else {
                                gNode->clearSecurityState();
                                gLastProvisionedMeshKeyHex.clear();
                                gLoadedMeshKeyPresent     = false;
                                gLoadedMeshKeyFingerprint = "NONE";
                                Serial.printf("[PoleSec] id=%s ERROR: KEY_MISSING KEY_FINGERPRINT=NONE NONCE_MANAGER_FAILED NONCE_FAILURE_REASON=NVS_WRITE_FAILED (readback verification failed)\n",
                                              selfIdStr());
                            }
                        } else {
                            const bool keyPres = gNode ? gNode->hasSuppliedMeshKey() : gLoadedMeshKeyPresent;
                            const std::string errFp = gNode ? gNode->meshKeyFingerprint() : gLoadedMeshKeyFingerprint;
                            const char* reason = gNode
                                ? mscb::security::NonceManager::statusToString(gNode->securityStatus())
                                : "UNINITIALIZED";
                            Serial.printf("[PoleSec] id=%s Mesh key rejected: %s KEY_FINGERPRINT=%s NONCE_MANAGER_FAILED NONCE_FAILURE_REASON=%s\n",
                                          selfIdStr(),
                                          keyPres ? "KEY_PRESENT" : "KEY_MISSING",
                                          errFp.c_str(),
                                          reason);
                        }
                    }
                }
            } else if (gSerialBuf.startsWith("SET_RELAY_POLARITY ")) {
                String polStr = gSerialBuf.substring(19);
                polStr.trim();
                polStr.toUpperCase();
                uint8_t polCode = MSCB_RELAY_POLARITY_UNCONFIRMED;
                auto polEnum = mscb::pole::RelayPolarity::UNCONFIRMED;
                if (polStr == "ACTIVE_LOW") {
#if POLE_RELAY_OWNER_LOCKED_ACTIVE_HIGH
                    Serial.printf("[PoleRelay] id=%s REJECTED: GPIO %d is owner-locked ACTIVE_HIGH (HIGH=ON, LOW=OFF). ACTIVE_LOW forbidden.\n",
                                  selfIdStr(),
                                  POLE_RELAY_PIN);
                    gSerialBuf.clear();
                    continue;
#else
                    polCode = MSCB_RELAY_POLARITY_ACTIVE_LOW;
                    polEnum = mscb::pole::RelayPolarity::ACTIVE_LOW;
#endif
                } else if (polStr == "ACTIVE_HIGH") {
                    polCode = MSCB_RELAY_POLARITY_ACTIVE_HIGH;
                    polEnum = mscb::pole::RelayPolarity::ACTIVE_HIGH;
                } else {
                    Serial.printf("[PoleRelay] id=%s Usage: SET_RELAY_POLARITY ACTIVE_LOW | ACTIVE_HIGH\n", selfIdStr());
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
                    Serial.printf("[PoleRelay] id=%s Saved polarity=%s for GPIO %d (init=%s, readback=%s).\n",
                                  selfIdStr(),
                                  mscb::pole::RelayDriver::polarityToString(polEnum),
                                  gNode->relay().pin(),
                                  gRelayReadyAtBoot ? "READY" : "FAILED",
                                  level == 0xFF ? "N/A" : (level ? "HIGH" : "LOW"));
                } else {
                    Serial.printf("[PoleRelay] id=%s ERROR: Failed to persist relay polarity to NVS.\n", selfIdStr());
                }
            } else if ((gSerialBuf == "SHOW_CONFIG" || gSerialBuf == "SHOW_RELAY_DIAG") && gNode) {
                const auto& rMeas = gNode->voltageSensors().phaseR().latest();
                const auto& yMeas = gNode->voltageSensors().phaseY().latest();
                const auto& bMeas = gNode->voltageSensors().phaseB().latest();
                const uint8_t rb = gNode->relay().readbackLevel();
                const char* rbStr = (rb == 0xFF) ? "N/A" : (rb ? "HIGH" : "LOW");
                const char* initStr = gNode->relay().isInitialized()
                    ? "READY"
                    : (gNode->relay().isPolarityConfirmed() ? "INIT_FAILED" : "UNCONFIRMED_DISABLED");
                const auto nonceSt = gNode->securityStatus();
                const bool nonceReady = gNode->isSecurityReady() && (nonceSt == mscb::security::NonceManagerStatus::READY);
                const bool keyPresent = gNode->hasSuppliedMeshKey() || gLoadedMeshKeyPresent;
                const std::string keyFp = gNode->hasSuppliedMeshKey()
                    ? gNode->meshKeyFingerprint()
                    : gLoadedMeshKeyFingerprint;
                const char* nonceFailReason = nonceReady
                    ? "NONE"
                    : (gLoadedMeshKeyCorrupt && nonceSt == mscb::security::NonceManagerStatus::UNINITIALIZED
                           ? "CORRUPT_KEY_IN_NVS"
                           : (!keyPresent && nonceSt == mscb::security::NonceManagerStatus::UNINITIALIZED
                                  ? "KEY_MISSING"
                                  : mscb::security::NonceManager::statusToString(nonceSt)));

                Serial.printf(
                    "[PoleConfig] id=%s fw_version=%s proto_ver=%u dio0_gpio=%d relay_gpio=%d relay_polarity=%s relay_init=%s "
                    "relay_readback=%s relay_self_test=\"%s\" relay_boot_restore=%s(%s) parent=%s backup=%s hops=%u\n"
                    "[PoleSec] id=%s %s KEY_FINGERPRINT=%s %s NONCE_FAILURE_REASON=%s\n"
                    "[PoleStats] id=%s last_exec_seq=%lu last_cmd_id=%lu tx_q=%u/%u pending_ack_q=%u/%u "
                    "cmd_rx=%lu auth_fail=%lu exec_ok=%lu exec_fail=%lu ack_seal_fail=%lu "
                    "ack_q_full=%lu ack_q_ok=%lu ack_tx_done=%lu ack_tx_fail=%lu ack_retry=%lu ack_fwd_q_full=%lu no_parent=%lu "
                    "sec_reject=%lu last_sec_reason=%s stale_seq=%lu zmpt_pins=%d/%d/%d "
                    "zmpt_cal=R:%s/Y:%s/B:%s volt_st=R:%u/Y:%u/B:%u nvs_pol_conflict=%s time_valid=%s\n"
                    "[Pole3Phase] id=%s R(gpio%d):st=%u(%s) dV=%u mean=%.1f min=%u max=%u n=%u win=%lums | "
                    "Y(gpio%d):st=%u(%s) dV=%u mean=%.1f min=%u max=%u n=%u win=%lums | "
                    "B(gpio%d):st=%u(%s) dV=%u mean=%.1f min=%u max=%u n=%u win=%lums | wins_ok=%lu wins_rej=%lu def=%lu\n",
                    mscb::mesh::formatNodeId(gNode->selfId()).c_str(),
                    MSCB_FW_VERSION,
                    static_cast<unsigned>(mscb::mesh::kProtocolVersion),
                    static_cast<int>(mscb::pole::kConfigurablePoleLoraPins.dio0),
                    gNode->relay().pin(),
                    mscb::pole::RelayDriver::polarityToString(gNode->relay().polarity()),
                    initStr,
                    rbStr,
                    gNode->relay().lastSelfTestResult().summary,
                    gNode->bootRelayRestoreFailed()
                        ? "FAILED"
                        : (gNode->bootRelayRestoreAttempted() ? "OK" : "SKIPPED"),
                    gNode->bootRelayRestoreReason(),
                    gNode->hasParent() ? mscb::mesh::formatNodeId(gNode->primaryParentId()).c_str() : "NONE",
                    gNode->backupParentId() ? mscb::mesh::formatNodeId(gNode->backupParentId()).c_str() : "NONE",
                    static_cast<unsigned>(gNode->hopCount()),
                    mscb::mesh::formatNodeId(gNode->selfId()).c_str(),
                    keyPresent ? "KEY_PRESENT" : "KEY_MISSING",
                    keyFp.c_str(),
                    nonceReady ? "NONCE_MANAGER_READY" : "NONCE_MANAGER_FAILED",
                    nonceFailReason,
                    mscb::mesh::formatNodeId(gNode->selfId()).c_str(),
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
                    gNode->voltageSensors().phaseR().adcPin(),
                    gNode->voltageSensors().phaseY().adcPin(),
                    gNode->voltageSensors().phaseB().adcPin(),
                    gNode->voltageSensors().phaseR().isCalibrationVerified() ? "YES" : "NO",
                    gNode->voltageSensors().phaseY().isCalibrationVerified() ? "YES" : "NO",
                    gNode->voltageSensors().phaseB().isCalibrationVerified() ? "YES" : "NO",
                    static_cast<unsigned>(rMeas.status),
                    static_cast<unsigned>(yMeas.status),
                    static_cast<unsigned>(bMeas.status),
                    gBootCtx.relayNvsConflict ? "YES" : "NO",
                    gNode->isTimeValid() ? "YES" : "NO",
                    mscb::mesh::formatNodeId(gNode->selfId()).c_str(),
                    gNode->voltageSensors().phaseR().adcPin(),
                    static_cast<unsigned>(rMeas.status),
                    mscb::pole::ZmptVoltageSensor::faultDetailToString(rMeas.faultDetail),
                    static_cast<unsigned>(rMeas.voltageDeciV),
                    static_cast<double>(rMeas.meanAdcRaw),
                    static_cast<unsigned>(rMeas.minAdcRaw),
                    static_cast<unsigned>(rMeas.maxAdcRaw),
                    static_cast<unsigned>(rMeas.sampleCount),
                    static_cast<unsigned long>(rMeas.windowDurationMs),
                    gNode->voltageSensors().phaseY().adcPin(),
                    static_cast<unsigned>(yMeas.status),
                    mscb::pole::ZmptVoltageSensor::faultDetailToString(yMeas.faultDetail),
                    static_cast<unsigned>(yMeas.voltageDeciV),
                    static_cast<double>(yMeas.meanAdcRaw),
                    static_cast<unsigned>(yMeas.minAdcRaw),
                    static_cast<unsigned>(yMeas.maxAdcRaw),
                    static_cast<unsigned>(yMeas.sampleCount),
                    static_cast<unsigned long>(yMeas.windowDurationMs),
                    gNode->voltageSensors().phaseB().adcPin(),
                    static_cast<unsigned>(bMeas.status),
                    mscb::pole::ZmptVoltageSensor::faultDetailToString(bMeas.faultDetail),
                    static_cast<unsigned>(bMeas.voltageDeciV),
                    static_cast<double>(bMeas.meanAdcRaw),
                    static_cast<unsigned>(bMeas.minAdcRaw),
                    static_cast<unsigned>(bMeas.maxAdcRaw),
                    static_cast<unsigned>(bMeas.sampleCount),
                    static_cast<unsigned long>(bMeas.windowDurationMs),
                    static_cast<unsigned long>(gNode->voltageSensors().stats().completedWindows),
                    static_cast<unsigned long>(gNode->voltageSensors().stats().rejectedWindows),
                    static_cast<unsigned long>(gNode->voltageSensors().stats().deferredPolls));

                Serial.printf(
                    "[PoleRouteDiag] id=%s route_assign_rx_count=%lu route_assign_ack_enqueued=%lu "
                    "route_assign_ack_tx_ok=%lu route_assign_ack_tx_fail=%lu route_assign_ack_retry=%lu "
                    "route_assign_ack_queue_full=%lu route_assign_ack_dropped=%lu pending_route_ack=%u/%u "
                    "last_route_assign_epoch=%lu last_route_assign_ack_packet_id=%lu "
                    "state=%s ack_q=%s ack_tx=%s drop_reason=%s\n",
                    mscb::mesh::formatNodeId(gNode->selfId()).c_str(),
                    static_cast<unsigned long>(gNode->routeAssignRxCount()),
                    static_cast<unsigned long>(gNode->routeAssignAckEnqueuedCount()),
                    static_cast<unsigned long>(gNode->routeAssignAckTxOkCount()),
                    static_cast<unsigned long>(gNode->routeAssignAckTxFailCount()),
                    static_cast<unsigned long>(gNode->routeAssignAckRetryCount()),
                    static_cast<unsigned long>(gNode->routeAssignAckQueueFullCount()),
                    static_cast<unsigned long>(gNode->routeAssignAckDroppedCount()),
                    static_cast<unsigned>(gNode->pendingRouteAckCount()),
                    static_cast<unsigned>(mscb::pole::PoleMeshNode::kMaxPendingRouteAckQueue),
                    static_cast<unsigned long>(gNode->lastRouteAssignEpoch()),
                    static_cast<unsigned long>(gNode->lastRouteAssignAckPacketId()),
                    gNode->lastRouteAssignStateStr(),
                    gNode->lastRouteAssignAckQueueResult(),
                    gNode->lastRouteAssignAckTxResult(),
                    gNode->lastRouteAssignAckDropReason());

                Serial.println(mscb::pole::formatPoleLoraDiagLine(*gNode, buildPoleLoraDiagContext(millis())).c_str());
                Serial.println(mscb::pole::formatPoleDiscoveryDiagLine(*gNode, buildPoleLoraDiagContext(millis())).c_str());

                if (gSerialBuf == "SHOW_RELAY_DIAG") {
                    const auto& tr = gNode->lastRelayCmdDiag();
                    Serial.printf(
                        "[PoleLastCmdDiag] id=%s cmd_rx_seq=%lu pkt_id=%lu origin=%s dest=%s route=%s %s nonce=%s "
                        "auth=%s target=%s cmd=#%lu seq=%lu decision=%s exec=%s ack_seal=%s ack_q=%s ack_tx=%s ack_retry=%s\n",
                        mscb::mesh::formatNodeId(gNode->selfId()).c_str(),
                        static_cast<unsigned long>(tr.cmdRxSeqNumber),
                        static_cast<unsigned long>(tr.packetId),
                        tr.originResult,
                        tr.destResult,
                        tr.routeResult,
                        tr.keyPresent ? "KEY_PRESENT" : "KEY_MISSING",
                        mscb::security::NonceManager::statusToString(tr.nonceStatus),
                        tr.authResult,
                        tr.authenticatedTargetId ? mscb::mesh::formatNodeId(tr.authenticatedTargetId).c_str() : "NONE",
                        static_cast<unsigned long>(tr.commandId),
                        static_cast<unsigned long>(tr.seq),
                        tr.decision,
                        tr.execStatus,
                        tr.ackSealResult,
                        tr.ackQueueResult,
                        tr.ackTxResult,
                        tr.ackRetryStatus);
                    const char* hint = "READY_OR_IDLE";
                    if (!keyPresent) {
                        hint = "KEY_MISSING: run SET_MESH_KEY <32hex> matching Gateway";
                    } else if (!nonceReady) {
                        hint = "NONCE_MANAGER_FAILED: check NONCE_FAILURE_REASON; rotate to fresh 32-hex key if state missing/corrupt";
                    } else if (gNode->relayCmdRxCount() == 0) {
                        hint = "NO_RELAY_CMD_RX: command never reached this Pole (check LoRa DIO0=2, RF link, parent/route)";
                    } else if (gNode->relayCmdAuthFailCount() > 0 && std::strcmp(gNode->lastSecurityRejectReason(), "AES_GCM_AUTH_FAILED") == 0) {
                        hint = "AES_GCM_AUTH_FAILED: compare KEY_FINGERPRINT with Gateway";
                    } else if (!gNode->relay().isPolarityConfirmed()) {
                        hint = "RELAY_POLARITY_UNCONFIRMED: GPIO26 safely disabled until owner verifies hardware polarity";
                    } else if (gNode->relayAckTxFailCount() > 0) {
                        hint = "ACK_TX_FAIL: check RA-02 antenna/power and parent failover";
                    }
                    Serial.printf("[PoleDiagHint] id=%s %s\n",
                                  mscb::mesh::formatNodeId(gNode->selfId()).c_str(),
                                  hint);
                }
            } else if (gSerialBuf == "SHOW_LORA_DIAG" && gNode) {
                const auto dCtx = buildPoleLoraDiagContext(millis());
                Serial.println(mscb::pole::formatPoleLoraDiagLine(*gNode, dCtx).c_str());
                Serial.println(mscb::pole::formatPoleDiscoveryDiagLine(*gNode, dCtx).c_str());
            } else if (gSerialBuf == "RELAY_SELFTEST" && gNode) {
                const auto st = gNode->relay().runControlledSelfTest(true, false);
                Serial.printf("[PoleRelaySelfTest] id=%s BLOCKED: %s. Ensure live mains/load is disconnected, then send: RELAY_SELFTEST CONFIRM_NO_LIVE_LOAD\n",
                              selfIdStr(),
                              st.summary);
            } else if (gSerialBuf == "RELAY_SELFTEST CONFIRM_NO_LIVE_LOAD" && gNode) {
                const auto st = gNode->relay().runControlledSelfTest(true, true);
                Serial.printf("[PoleRelaySelfTest] id=%s attempted=%s passed=%s step1_off=%s(rb=%u) step2_on=%s(rb=%u) step3_off=%s(rb=%u) summary=\"%s\"\n"
                              "[PoleRelaySelfTest] NOTE: GPIO26 logic-level verification only; verify physical relay contact switching separately with mains disconnected.\n",
                              selfIdStr(),
                              st.attempted ? "YES" : "NO",
                              st.passed ? "PASS" : "FAIL",
                              st.step1OffOk ? "OK" : "FAIL",
                              static_cast<unsigned>(st.step1OffReadback),
                              st.step2OnOk ? "OK" : "FAIL",
                              static_cast<unsigned>(st.step2OnReadback),
                              st.step3ReturnOffOk ? "OK" : "FAIL",
                              static_cast<unsigned>(st.step3ReturnOffReadback),
                              st.summary);
            } else if (!gSerialBuf.isEmpty()) {
                Serial.printf("[Pole] id=%s Commands: SET_MESH_KEY <32hex>, SET_RELAY_POLARITY ACTIVE_LOW|ACTIVE_HIGH, RELAY_SELFTEST CONFIRM_NO_LIVE_LOAD, SHOW_CONFIG, SHOW_RELAY_DIAG, SHOW_LORA_DIAG\n",
                              selfIdStr());
            }
            gSerialBuf.clear();
        } else if (gSerialBuf.length() < 160) {
            gSerialBuf += ch;
        }
    }
}

bool initPoleLora() {
    const auto& pins = mscb::pole::kConfigurablePoleLoraPins;
    Serial.printf("Pole %s | [PoleLoRa] Resolved RA-02 pin map: NSS=%d RST=%d DIO0=%d SCK=%d MISO=%d MOSI=%d (VCC=3.3V)\n",
                  selfIdStr(),
                  pins.nss, pins.rst, pins.dio0, pins.sck, pins.miso, pins.mosi);

    if (!mscb::pole::validatePoleLoraPins(pins)) {
        Serial.printf("Pole %s | [PoleLoRa] ERROR: Invalid Pole RA-02 GPIO configuration; SPI/LoRa init skipped.\n",
                      selfIdStr());
        return false;
    }

    if (!SPI.begin(pins.sck, pins.miso, pins.mosi, pins.nss)) {
        Serial.printf("Pole %s | [PoleLoRa] ERROR: SPI.begin() failed for Pole RA-02.\n", selfIdStr());
        return false;
    }
    LoRa.setPins(pins.nss, pins.rst, pins.dio0);

    const auto& rf = mscb::lora::kActiveRadioConfig;
    if (!LoRa.begin(rf.frequencyHz)) {
        Serial.printf("Pole %s | [PoleLoRa] ERROR: LoRa.begin(433E6) failed. Check RA-02 wiring & 3.3V power.\n",
                      selfIdStr());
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
    LoRa.setGain(0);
    LoRa.receive();

    mscb::lora::ArduinoSx1278RxBus regBus(pins.nss);
    const uint8_t regVer  = regBus.readRegister(mscb::lora::sx1278::kRegVersion);
    const uint8_t regMode = regBus.readRegister(mscb::lora::sx1278::kRegOpMode);
    const uint8_t regMc1  = regBus.readRegister(0x1DU);
    const uint8_t regMc2  = regBus.readRegister(0x1EU);
    const uint8_t regSync = regBus.readRegister(0x39U);
    Serial.printf("Pole %s | [PoleLoRa] Ready: freq=%ld Hz SF%u BW=%ld Hz CR=4/%u Preamble=%u CRC=%s TX=%u dBm Sync=0x%02X "
                  "(reg_ver=0x%02X op_mode=0x%02X mc1=0x%02X mc2=0x%02X sync_rb=0x%02X)\n",
                  selfIdStr(),
                  rf.frequencyHz,
                  rf.spreadingFactor,
                  rf.signalBandwidth,
                  rf.codingRateDenom,
                  static_cast<unsigned>(rf.preambleSymbols),
                  rf.crcEnabled ? "ON" : "OFF",
                  rf.txPowerDbm,
                  rf.syncWord,
                  static_cast<unsigned>(regVer),
                  static_cast<unsigned>(regMode),
                  static_cast<unsigned>(regMc1),
                  static_cast<unsigned>(regMc2),
                  static_cast<unsigned>(regSync));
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
        Serial.printf("Pole %s | [PoleOTA] Trial firmware passed local health checks -> marked VALID (%s).\n",
                      selfIdStr(),
                      mscb::ota::OtaBootValidator::stateToString(nextState));
    } else if (nextState == mscb::ota::OtaBootState::ROLLBACK_FAILED ||
               nextState == mscb::ota::OtaBootState::LOCAL_HEALTH_FAILED) {
        Serial.printf("Pole %s | [PoleOTA] CRITICAL: Trial boot health check failed (%s), state=%s err=%ld.\n",
                      selfIdStr(),
                      gBootValidator.failureReason().c_str(),
                      mscb::ota::OtaBootValidator::stateToString(nextState),
                      static_cast<long>(gBootValidator.lastApiError()));
    }
}

void setup() {
    Serial.begin(115200);
    delay(200);
    gPoleResetReason = mapPoleEspResetReason(esp_reset_reason());

    const uint64_t poleId = mscb::mesh::normalizePoleIdFromMac(ESP.getEfuseMac());
    gSelfPoleIdHex = mscb::mesh::formatNodeId(poleId);
    mscb::pole::PoleMeshConfig poleCfg;
    const uint64_t idMix = poleId ^ (poleId >> 8) ^ (poleId >> 16);
    poleCfg.txStaggerMs = static_cast<uint32_t>(80ULL + ((idMix % 13ULL) * 110ULL));
    gNode = new mscb::pole::PoleMeshNode(poleId, poleCfg);
    gNode->setNonceStore(&gPoleNonceStore);
    gNode->setOtaSessionStore(&gOtaSessionStore);

    const esp_partition_t* runPart = esp_ota_get_running_partition();
    const char* partLabel = (runPart && runPart->label[0] != '\0') ? runPart->label : "unknown";
    const unsigned long partAddr = runPart ? static_cast<unsigned long>(runPart->address) : 0UL;

    Serial.printf("Pole %s | ====================================================\n", selfIdStr());
    Serial.printf("Pole %s | MSCB Smart Street Light Pole (%s)\n", selfIdStr(), MSCB_FW_VERSION);
    Serial.printf("Pole %s | ResetReason=%s%s\n",
                  selfIdStr(),
                  mscb::resetReasonToString(gPoleResetReason),
                  mscb::isBrownoutResetReason(gPoleResetReason)
                      ? " [BROWNOUT_WARNING: inspect physical 5V/3.3V power rail]"
                      : "");
    Serial.printf("Pole %s | Build: %s %s | Slot: %s (0x%06lX)\n",
                  selfIdStr(),
                  __DATE__,
                  __TIME__,
                  partLabel,
                  partAddr);

    const bool zmptPinsValid =
        mscb::pole::validatePoleZmptPins(mscb::pole::kConfigurablePoleZmptPins) &&
        mscb::pole::matchesOwnerLockedPoleZmptPins(mscb::pole::kConfigurablePoleZmptPins);
    const bool zmptOk = gNode->voltageSensors().beginAll() && zmptPinsValid;
    loadSavedConfig(*gNode, gBootCtx);
    const bool relayOk = gRelayReadyAtBoot;
    gBootCtx.relayPinValid = gNode->relay().isPinValid() && gRelayReadyAtBoot;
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
        Serial.printf("Pole %s | [PoleOTA] WARNING: Rollback detected for OTA session=%lu; reporting ROLLBACK_DETECTED.\n",
                      selfIdStr(),
                      static_cast<unsigned long>(rbSess));
    } else if (gBootCtx.pendingOtaSess != 0) {
        gNode->setPendingOtaVerifySession(gBootCtx.pendingOtaSess);
        Serial.printf("Pole %s | [PoleOTA] Restored pending post-OTA verification session=%lu (retained in NVS until Gateway ACK).\n",
                      selfIdStr(),
                      static_cast<unsigned long>(gBootCtx.pendingOtaSess));
    }
    gNode->setOtaBootValidator(&gBootValidator);
    gNode->setDiagCallback(&onPoleDiagEvent, nullptr);
    gNode->setRelayDiagCallback(&onPoleRelayDiag, nullptr);

    gRadioReady = initPoleLora();

    Serial.printf("Pole %s | BootState=%s (%s)\n",
                  selfIdStr(),
                  mscb::ota::OtaBootValidator::stateToString(bootState),
                  mscb::ota::OtaBootValidator::imageStateToString(gBootValidator.initialImageState()));
    const char* regName = (gNode->regState() == mscb::mesh::RegStateWire::ACTIVE)
        ? "ACTIVE"
        : ((gNode->regState() == mscb::mesh::RegStateWire::DELETED)
               ? "DELETED"
               : "UNREGISTERED_OR_PENDING");
    Serial.printf("Pole %s | [PoleNVS] pole_id=%s nvs_opened=%s reg_state=%s reg_state_source=%s "
                  "parent=%s hops=%s fw_version=%s reset_reason=%s\n",
                  selfIdStr(),
                  selfIdStr(),
                  gBootCtx.nvsOpened ? "YES" : "NO",
                  regName,
                  gBootCtx.regStateSourceStr,
                  gNode->hasParent() ? mscb::mesh::formatNodeId(gNode->primaryParentId()).c_str() : "NONE",
                  gNode->hasParent() ? std::to_string(gNode->hopCount()).c_str() : "NONE",
                  MSCB_FW_VERSION,
                  mscb::resetReasonToString(gPoleResetReason));
    Serial.printf("Pole %s | LoRa Radio Status: %s | Parent=%s | Backup=%s | Hops=%u\n",
                  selfIdStr(),
                  gRadioReady ? "READY" : "FAILED",
                  gNode->hasParent() ? mscb::mesh::formatNodeId(gNode->primaryParentId()).c_str() : "NONE",
                  gNode->backupParentId() ? mscb::mesh::formatNodeId(gNode->backupParentId()).c_str() : "NONE",
                  static_cast<unsigned>(gNode->hopCount()));
    Serial.printf("Pole %s | Relay GPIO: %d (Polarity=%s, Init=%s, Readback=%s, NVSConflict=%s)\n",
                  selfIdStr(),
                  gNode->relay().pin(),
                  mscb::pole::RelayDriver::polarityToString(gNode->relay().polarity()),
                  relayOk ? "READY" : "FAILED",
                  (gNode->relay().readbackLevel() == 0xFF)
                      ? "N/A"
                      : (gNode->relay().readbackLevel() ? "HIGH" : "LOW"),
                  gBootCtx.relayNvsConflict ? "YES" : "NO");
    Serial.printf("Pole %s | ZMPT101B 3-Phase ADC1 PinsOK=%s | R=GPIO%d(Cal=%s) Y=GPIO%d(Cal=%s) B=GPIO%d(Cal=%s) | %s\n",
                  selfIdStr(),
                  zmptOk ? "YES" : "INVALID",
                  gNode->voltageSensors().phaseR().adcPin(),
                  gNode->voltageSensors().phaseR().isCalibrationVerified() ? "YES" : "UNCALIBRATED",
                  gNode->voltageSensors().phaseY().adcPin(),
                  gNode->voltageSensors().phaseY().isCalibrationVerified() ? "YES" : "UNCALIBRATED",
                  gNode->voltageSensors().phaseB().adcPin(),
                  gNode->voltageSensors().phaseB().isCalibrationVerified() ? "YES" : "UNCALIBRATED",
                  mscb::pole::ZmptVoltageSensor::adcCalibrationApproach());
    if (!gNode->relay().isPolarityConfirmed()) {
        Serial.printf("Pole %s | [PoleRelay] Relay polarity UNCONFIRMED — GPIO 26 kept disabled. After inspecting hardware, set via Serial: SET_RELAY_POLARITY ACTIVE_LOW | ACTIVE_HIGH\n",
                      selfIdStr());
    }
    Serial.printf("Pole %s | Restored: DesiredRelay=%d | RelayBootRestore=%s(%s) | SchedEnabled=%s | LastSEQ=%lu\n",
                  selfIdStr(),
                  gNode->desiredRelayOn(),
                  gNode->bootRelayRestoreFailed()
                      ? "FAILED"
                      : (gNode->bootRelayRestoreAttempted() ? "OK" : "SKIPPED"),
                  gNode->bootRelayRestoreReason(),
                  gNode->scheduler().schedule().enabled ? "YES" : "NO",
                  static_cast<unsigned long>(gNode->lastExecutedSeq()));
    Serial.printf("Pole %s | ====================================================\n", selfIdStr());
}

void loop() {
    pollSerialProvisioning();

    evaluatePoleBootValidation();

    if (!gBootValidator.isLocalValidationComplete()) {
        if (!gBootFailureLogged &&
            (gBootValidator.state() == mscb::ota::OtaBootState::ROLLBACK_FAILED ||
             gBootValidator.state() == mscb::ota::OtaBootState::LOCAL_HEALTH_FAILED)) {
            gBootFailureLogged = true;
            Serial.printf("Pole %s | [PoleOTA] Boot halted in %s: %s\n",
                          selfIdStr(),
                          mscb::ota::OtaBootValidator::stateToString(gBootValidator.state()),
                          gBootValidator.failureReason().c_str());
        }
        delay(50);
        return;
    }

    if (!gNode) {
        delay(50);
        return;
    }

    const uint32_t now = millis();
    if (!gRadioReady) {
        if (gLastLoraRetryMs == 0 || (now - gLastLoraRetryMs >= 5000UL)) {
            gLastLoraRetryMs = now;
            Serial.printf("Pole %s | [PoleLoRa] Retrying RA-02 initialization...\n", selfIdStr());
            gRadioReady = initPoleLora();
        }
        delay(20);
        return;
    }

    mscb::lora::ArduinoSx1278RxBus rxBus(mscb::pole::kConfigurablePoleLoraPins.nss);
    constexpr size_t kMaxRxFramesPerLoop = 8;
    for (size_t rxFrames = 0; rxFrames < kMaxRxFramesPerLoop; ++rxFrames) {
        uint8_t buf[255];
        size_t len = 0;
        const mscb::lora::Sx1278PollOutcome outcome =
            mscb::lora::pollSx1278OneFrame(rxBus, buf, sizeof(buf), len, gPoleSx1278Diag);

        if (outcome == mscb::lora::Sx1278PollOutcome::NO_RX_DONE) {
            break;
        }
        if (outcome == mscb::lora::Sx1278PollOutcome::SPI_VERSION_MISMATCH ||
            outcome == mscb::lora::Sx1278PollOutcome::CRC_ERROR_IRQ ||
            outcome == mscb::lora::Sx1278PollOutcome::ZERO_BYTE_PACKET ||
            outcome == mscb::lora::Sx1278PollOutcome::TRUNCATED_FIFO_READ) {
            if (gLastRxIrqOrFifoLogMs == 0 || (now - gLastRxIrqOrFifoLogMs >= 5000UL)) {
                gLastRxIrqOrFifoLogMs = now;
                Serial.printf(
                    "[PoleLoRa] id=%s WARNING: SX1278 RX event=%s reg_ver=0x%02X op_mode=0x%02X irq=0x%02X "
                    "rx_nb=%u fifo_addr=0x%02X parse=%d avail_pre=%d read=%u bounded=%u avail_post=%d "
                    "raw_rssi=0x%02X raw_snr=%d rssi=%d snr=%.2f crc_irq=%lu zero_pkt=%lu trunc_fifo=%lu ver_err=%lu\n",
                    selfIdStr(),
                    mscb::lora::sx1278PollOutcomeToString(outcome),
                    static_cast<unsigned>(gPoleSx1278Diag.regVersion),
                    static_cast<unsigned>(gPoleSx1278Diag.regOpMode),
                    static_cast<unsigned>(gPoleSx1278Diag.regIrqFlags),
                    static_cast<unsigned>(gPoleSx1278Diag.regRxNbBytes),
                    static_cast<unsigned>(gPoleSx1278Diag.regFifoRxCurrentAddr),
                    gPoleSx1278Diag.packetSizeFromParsePacket,
                    gPoleSx1278Diag.availableBeforeRead,
                    static_cast<unsigned>(gPoleSx1278Diag.bytesActuallyRead),
                    static_cast<unsigned>(gPoleSx1278Diag.boundedExpectedBytes),
                    gPoleSx1278Diag.availableAfterRead,
                    static_cast<unsigned>(gPoleSx1278Diag.rawRssiRegister),
                    static_cast<int>(gPoleSx1278Diag.rawSnrRegister),
                    static_cast<int>(gPoleSx1278Diag.calculatedRssi),
                    static_cast<double>(gPoleSx1278Diag.calculatedSnr),
                    static_cast<unsigned long>(gPoleSx1278Diag.crcErrorIrqCount),
                    static_cast<unsigned long>(gPoleSx1278Diag.zeroBytePacketCount),
                    static_cast<unsigned long>(gPoleSx1278Diag.truncatedSpiFifoReadCount),
                    static_cast<unsigned long>(gPoleSx1278Diag.spiVersionMismatchCount));
            }
            if (outcome == mscb::lora::Sx1278PollOutcome::SPI_VERSION_MISMATCH) {
                break;
            }
            continue;
        }

        const int16_t rssi = gPoleSx1278Diag.calculatedRssi;
        const float snr    = gPoleSx1278Diag.calculatedSnr;

        if (!gNode->ingestRawFrame(buf, len, rssi, snr, now)) {
            if (gLastRxDecodeFailLogMs == 0 || (now - gLastRxDecodeFailLogMs >= 5000UL)) {
                gLastRxDecodeFailLogMs = now;
                Serial.printf(
                    "[PoleLoRa] id=%s WARNING: Raw RX frame decode failed status=%s obs_ver=%u(local=%u) "
                    "obs_magic=0x%04X bytes=%u parse=%d raw_rssi=0x%02X rssi=%d snr=%.2f "
                    "reg_ver=0x%02X irq=0x%02X rx_nb=%u total_fail=%lu\n",
                    selfIdStr(),
                    mscb::mesh::packetDecodeStatusToString(gNode->lastDecodeStatus()),
                    static_cast<unsigned>(gNode->lastDecodeObservedVersion()),
                    static_cast<unsigned>(mscb::mesh::kProtocolVersion),
                    static_cast<unsigned>(gNode->lastDecodeObservedMagic()),
                    static_cast<unsigned>(len),
                    gPoleSx1278Diag.packetSizeFromParsePacket,
                    static_cast<unsigned>(gPoleSx1278Diag.rawRssiRegister),
                    static_cast<int>(rssi),
                    static_cast<double>(snr),
                    static_cast<unsigned>(gPoleSx1278Diag.regVersion),
                    static_cast<unsigned>(gPoleSx1278Diag.regIrqFlags),
                    static_cast<unsigned>(gPoleSx1278Diag.regRxNbBytes),
                    static_cast<unsigned long>(gNode->packetDecodeFailCount()));
            }
        }
        const uint32_t rejectTotal =
            gNode->gatewayBeaconRejectOriginCount() +
            gNode->gatewayBeaconRejectNextHopCount() +
            gNode->gatewayBeaconPayloadDecodeFailCount();
        if (rejectTotal > gLastLoggedBeaconRejectTotal &&
            (gLastGwBeaconRejectLogMs == 0 || (now - gLastGwBeaconRejectLogMs >= 5000UL))) {
            gLastGwBeaconRejectLogMs = now;
            gLastLoggedBeaconRejectTotal = rejectTotal;
            Serial.printf("[PoleLoRa] id=%s WARNING: GATEWAY_BEACON rejected (origin=%lu, next_hop=%lu, payload_fail=%lu).\n",
                          selfIdStr(),
                          static_cast<unsigned long>(gNode->gatewayBeaconRejectOriginCount()),
                          static_cast<unsigned long>(gNode->gatewayBeaconRejectNextHopCount()),
                          static_cast<unsigned long>(gNode->gatewayBeaconPayloadDecodeFailCount()));
        }
    }

    // Non-blocking interleaved 3-phase ZMPT101B ADC1 sampler (~500 us per step)
    // ALWAYS runs only after draining all pending LoRa RX frames and yields when TX is queued.
    gNode->voltageSensors().poll(now, micros(), gNode->hasPendingTx());

    gNode->tick(now);
    persistRuntimeState(*gNode);

    if (gTxPacer.canTransmitRadio(millis())) {
        mscb::mesh::MeshPacket txPkt;
        if (gNode->popTxPacket(txPkt)) {
            uint8_t wire[mscb::mesh::kMaxPacketBytes];
            size_t wireLen = 0;
            if (mscb::mesh::encodePacket(txPkt, wire, sizeof(wire), wireLen)) {
                if (LoRa.beginPacket()) {
                    gNode->reportTxPacketStarted(txPkt, now);
                    const size_t written = LoRa.write(wire, wireLen);
                    if (written != wireLen) {
                        ++gTxWriteFailCount;
                        LoRa.receive();
                        if (gLastTxStageFailLogMs == 0 || (now - gLastTxStageFailLogMs >= 2000UL)) {
                            gLastTxStageFailLogMs = now;
                            Serial.printf("[PoleLoRa] id=%s ERROR: LoRa.write short (%u/%u) msg=%s; aborted TX.\n",
                                          selfIdStr(),
                                          static_cast<unsigned>(written),
                                          static_cast<unsigned>(wireLen),
                                          mscb::pole::meshMsgTypeToString(static_cast<uint8_t>(txPkt.msgType)));
                        }
                        gNode->reportTxPacketCompleted(txPkt, false, millis());
                    } else {
                        const int endRes = LoRa.endPacket();
                        const bool ok = (endRes == 1);
                        LoRa.receive();
                        const uint32_t txDoneMs = millis();
                        gTxPacer.onRadioTxComplete(wireLen, txDoneMs);
                        if (!ok) {
                            ++gTxEndPacketFailCount;
                        }
                        if (txPkt.msgType == mscb::mesh::MeshMsgType::DISCOVERY_REPORT) {
                            Serial.printf("[PoleLoRa] id=%s Discovery report local TX %s (next_hop=%s; Gateway RX unconfirmed until ROUTE_ASSIGN).\n",
                                          selfIdStr(),
                                          ok ? "OK" : "FAILED",
                                          mscb::mesh::formatNodeId(txPkt.nextHopId).c_str());
                        }
                        gNode->reportTxPacketCompleted(txPkt, ok, txDoneMs);
                    }
                } else {
                    ++gTxBeginPacketFailCount;
                    LoRa.receive();
                    if (gLastTxStageFailLogMs == 0 || (now - gLastTxStageFailLogMs >= 2000UL)) {
                        gLastTxStageFailLogMs = now;
                        Serial.printf("[PoleLoRa] id=%s ERROR: LoRa.beginPacket() failed msg=%s.\n",
                                      selfIdStr(),
                                      mscb::pole::meshMsgTypeToString(static_cast<uint8_t>(txPkt.msgType)));
                    }
                    gNode->reportTxPacketCompleted(txPkt, false, now);
                }
            } else {
                if (gLastTxStageFailLogMs == 0 || (now - gLastTxStageFailLogMs >= 2000UL)) {
                    gLastTxStageFailLogMs = now;
                    Serial.printf("[PoleLoRa] id=%s ERROR: encodePacket() failed msg=%s payload_len=%u.\n",
                                  selfIdStr(),
                                  mscb::pole::meshMsgTypeToString(static_cast<uint8_t>(txPkt.msgType)),
                                  static_cast<unsigned>(txPkt.payloadLen));
                }
                gNode->reportTxPacketEncodeFailed(txPkt, now);
            }
        }
    }

    if (gNode->consumeOtaPersistFailure()) {
        const esp_partition_t* running = esp_ota_get_running_partition();
        if (running) {
            esp_ota_set_boot_partition(running);
        }
        Serial.printf("Pole %s | [PoleOTA] ERROR: Failed to persist ota_psess in NVS; aborted OTA reboot.\n",
                      selfIdStr());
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
            Serial.printf("Pole %s | [PoleOTA] ERROR: NVS verification of ota_psess/ota_tpart failed; reboot aborted.\n",
                          selfIdStr());
        } else {
            Serial.printf("Pole %s | [PoleOTA] Verified SHA-256, image header & NVS ota_psess. Rebooting to activate new firmware...\n",
                          selfIdStr());
            delay(300);
            ESP.restart();
        }
    }

    if (now - gLastStatusMs >= 15000) {
        gLastStatusMs = now;
        const auto& rVm = gNode->voltageSensors().phaseR().latest();
        const auto& yVm = gNode->voltageSensors().phaseY().latest();
        const auto& bVm = gNode->voltageSensors().phaseB().latest();
        Serial.printf("[Pole] id=%s parent=%s backup=%s hops=%u raw_rx=%lu dec_ok=%lu dec_fail=%lu gw_rx=%lu disc_q=%lu disc_tx_ok=%lu disc_tx_fail=%lu route_rx=%lu "
                      "relay=%u volt_st=R:%u/Y:%u/B:%u R=%.1fV Y=%.1fV B=%.1fV hb_q=%lu hb_tx=%lu hb_fail=%lu(%s) time=%s\n",
                      mscb::mesh::formatNodeId(gNode->selfId()).c_str(),
                      gNode->hasParent() ? mscb::mesh::formatNodeId(gNode->primaryParentId()).c_str() : "NONE",
                      gNode->backupParentId() ? mscb::mesh::formatNodeId(gNode->backupParentId()).c_str() : "NONE",
                      static_cast<unsigned>(gNode->hopCount()),
                      static_cast<unsigned long>(gNode->rawRxPacketCount()),
                      static_cast<unsigned long>(gNode->packetDecodeOkCount()),
                      static_cast<unsigned long>(gNode->packetDecodeFailCount()),
                      static_cast<unsigned long>(gNode->gatewayBeaconRxCount()),
                      static_cast<unsigned long>(gNode->discoveryQueuedCount()),
                      static_cast<unsigned long>(gNode->discoveryTxOkCount()),
                      static_cast<unsigned long>(gNode->discoveryTxFailCount()),
                      static_cast<unsigned long>(gNode->routeAssignRxCount()),
                      static_cast<unsigned>(gNode->relay().currentState()),
                      static_cast<unsigned>(rVm.status),
                      static_cast<unsigned>(yVm.status),
                      static_cast<unsigned>(bVm.status),
                      rVm.valid ? (static_cast<double>(rVm.voltageDeciV) / 10.0) : 0.0,
                      yVm.valid ? (static_cast<double>(yVm.voltageDeciV) / 10.0) : 0.0,
                      bVm.valid ? (static_cast<double>(bVm.voltageDeciV) / 10.0) : 0.0,
                      static_cast<unsigned long>(gNode->heartbeatQueuedCount()),
                      static_cast<unsigned long>(gNode->heartbeatTxCompletedCount()),
                      static_cast<unsigned long>(gNode->heartbeatTxFailCount()),
                      gNode->lastHeartbeatTxResult(),
                      gNode->isTimeValid() ? "SYNCED" : "UNSYNCED");
    }
}
