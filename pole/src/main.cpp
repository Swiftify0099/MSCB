#include <Arduino.h>
#include <LoRa.h>
#include <Preferences.h>
#include <SPI.h>
#include <Update.h>
#include <esp_ota_ops.h>

#include "lora_radio_config.h"
#include "mesh_protocol.h"
#include "pole_mesh_node.h"
#include "pole_pins.h"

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

mscb::pole::PoleMeshNode* gNode = nullptr;
mscb::mesh::RegStateWire gLastSavedState = mscb::mesh::RegStateWire::UNREGISTERED_OR_PENDING;
uint32_t gLastSavedSeq = 0;
int8_t gLastSavedDesiredRelay = -1;
mscb::PoleSchedule gLastSavedSched{};
uint32_t gBootEpoch = 1;
bool gRadioReady = false;
uint32_t gLastStatusMs = 0;
uint32_t gLastVoltageSampleMs = 0;
String gSerialBuf;

void loadSavedConfig(mscb::pole::PoleMeshNode& node) {
    Preferences prefs;
    if (prefs.begin(kPoleNvsNamespace, false)) {
        const uint8_t st   = prefs.getUChar(kKeyRegState, 0);
        const uint32_t seq = prefs.getUInt(kKeyLastSeq, 0);
        const int8_t desR  = prefs.getChar(kKeyDesiredRelay, -1);

        mscb::PoleSchedule sched;
        sched.enabled     = prefs.getBool(kKeySchedEn, false);
        sched.onHour      = prefs.getUChar(kKeySchedOnH, 18);
        sched.onMinute    = prefs.getUChar(kKeySchedOnM, 0);
        sched.offHour     = prefs.getUChar(kKeySchedOffH, 6);
        sched.offMinute   = prefs.getUChar(kKeySchedOffM, 0);
        sched.scheduleSeq = prefs.getUInt(kKeySchedSeq, 0);

        gBootEpoch = prefs.getUInt(kKeyBootEpoch, 0) + 1;
        prefs.putUInt(kKeyBootEpoch, gBootEpoch);

        String meshKey = prefs.getString(kKeyMeshKey, "");
        if (meshKey.isEmpty() && strlen(MSCB_MESH_AES_KEY_HEX) == 32) {
            meshKey = MSCB_MESH_AES_KEY_HEX;
            prefs.putString(kKeyMeshKey, meshKey);
        }
        prefs.end();

        gLastSavedState        = static_cast<mscb::mesh::RegStateWire>(st);
        gLastSavedSeq          = seq;
        gLastSavedDesiredRelay = desR;
        gLastSavedSched        = sched;

        node.setBootEpoch(gBootEpoch);
        if (meshKey.length() == 32) {
            node.setSecurityKeyHex(meshKey.c_str(), gBootEpoch);
            Serial.println("[PoleSec] AES-128-GCM mesh key loaded from NVS.");
        } else {
            Serial.println("[PoleSec] Mesh key unset. Provision via Serial: SET_MESH_KEY <32hex>");
        }

        // Power-failure recovery: restore persisted registration, SEQ guard,
        // desired relay operating state, and independent schedule.
        node.restorePersistedState(gLastSavedState, seq, desR, sched);

        // Phase 5 post-OTA boot verification
        const uint32_t pendingOtaSess = prefs.getUInt(kKeyOtaPendingSess, 0);
        if (pendingOtaSess != 0) {
            node.setPendingOtaVerifySession(pendingOtaSess);
            Preferences p2;
            if (p2.begin(kPoleNvsNamespace, false)) {
                p2.putUInt(kKeyOtaPendingSess, 0);
                p2.end();
            }
            Serial.printf("[PoleOTA] New firmware booted cleanly (session=%lu); confirming with Gateway.\n",
                          static_cast<unsigned long>(pendingOtaSess));
        }
    }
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
                const String hexKey = gSerialBuf.substring(13);
                if (gNode && gNode->setSecurityKeyHex(hexKey.c_str(), gBootEpoch)) {
                    Preferences prefs;
                    if (prefs.begin(kPoleNvsNamespace, false)) {
                        prefs.putString(kKeyMeshKey, hexKey);
                        prefs.end();
                    }
                    Serial.println("[PoleSec] AES-128-GCM mesh key saved to NVS (redacted).");
                } else {
                    Serial.println("[PoleSec] Invalid 32-hex AES-128 key.");
                }
            } else if (gSerialBuf == "SHOW_CONFIG" && gNode) {
                const auto& vm = gNode->voltageSensor().latest();
                Serial.printf("[Pole] id=%s relay_pin=%d polarity=%u zmpt_pin=%d zmpt_cal=%s volt_st=%u seq=%lu time_valid=%s\n",
                              mscb::mesh::formatNodeId(gNode->selfId()).c_str(),
                              gNode->relay().pin(),
                              static_cast<unsigned>(gNode->relay().polarity()),
                              gNode->voltageSensor().adcPin(),
                              gNode->voltageSensor().isCalibrationVerified() ? "YES" : "NO",
                              static_cast<unsigned>(vm.status),
                              static_cast<unsigned long>(gNode->lastExecutedSeq()),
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
    SPI.begin(pins.sck, pins.miso, pins.mosi, pins.nss);
    LoRa.setPins(pins.nss, pins.rst, pins.dio0);

    if (!LoRa.begin(mscb::lora::kFrequencyHz)) {
        Serial.println("[PoleLoRa] ERROR: LoRa.begin(433E6) failed. Check configurable pins & 3.3V power.");
        return false;
    }

    LoRa.setSpreadingFactor(mscb::lora::kSpreadingFactor);
    LoRa.setSignalBandwidth(mscb::lora::kSignalBandwidth);
    LoRa.setCodingRate4(mscb::lora::kCodingRateDenom);
    LoRa.setTxPower(mscb::lora::kTxPowerDbm);
    LoRa.setSyncWord(mscb::lora::kSyncWord);
    if (mscb::lora::kEnableCrc) {
        LoRa.enableCrc();
    }
    LoRa.receive();
    return true;
}

} // namespace

void setup() {
    Serial.begin(115200);
    delay(200);

    const uint64_t poleId = mscb::mesh::normalizePoleIdFromMac(ESP.getEfuseMac());
    gNode = new mscb::pole::PoleMeshNode(poleId);

    const bool relayOk = gNode->relay().begin();
    const bool zmptOk  = gNode->voltageSensor().begin();
    loadSavedConfig(*gNode);

    // Mark running OTA slot valid after NVS & peripheral initialization succeed
    esp_ota_mark_app_valid_cancel_rollback();

    Serial.println("====================================================");
    Serial.printf("MSCB Smart Street Light Pole (%s)\n", MSCB_FW_VERSION);
    Serial.printf("Pole Hardware ID: %s\n", mscb::mesh::formatNodeId(poleId).c_str());
    Serial.printf("Relay GPIO: %d (Init=%s) | ZMPT101B ADC GPIO: %d (PinOK=%s, Cal=%s)\n",
                  gNode->relay().pin(),
                  relayOk ? "READY" : "UNCONFIRMED/BLOCKED",
                  gNode->voltageSensor().adcPin(),
                  zmptOk ? "YES" : "INVALID",
                  gNode->voltageSensor().isCalibrationVerified() ? "YES" : "UNCALIBRATED");
    Serial.printf("Restored: DesiredRelay=%d | SchedEnabled=%s | LastSEQ=%lu\n",
                  gNode->desiredRelayOn(),
                  gNode->scheduler().schedule().enabled ? "YES" : "NO",
                  static_cast<unsigned long>(gNode->lastExecutedSeq()));
    Serial.println("====================================================");

    gRadioReady = initPoleLora();
}

void loop() {
    pollSerialProvisioning();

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

    mscb::mesh::MeshPacket txPkt;
    while (gNode->popTxPacket(txPkt)) {
        uint8_t wire[mscb::mesh::kMaxPacketBytes];
        size_t wireLen = 0;
        if (mscb::mesh::encodePacket(txPkt, wire, sizeof(wire), wireLen)) {
            if (LoRa.beginPacket()) {
                LoRa.write(wire, wireLen);
                const bool ok = (LoRa.endPacket() == 1);
                LoRa.receive();
                if (!ok && txPkt.nextHopId == gNode->primaryParentId()) {
                    gNode->reportParentTxFailure(now);
                }
            }
        }
    }

    if (gNode->shouldRebootForOta()) {
        Preferences prefs;
        if (prefs.begin(kPoleNvsNamespace, false)) {
            prefs.putUInt(kKeyOtaPendingSess, gNode->pendingOtaSessionId());
            prefs.end();
        }
        Serial.println("[PoleOTA] Verified SHA-256 & image header. Rebooting to activate new firmware...");
        delay(300);
        ESP.restart();
    }

    if (now - gLastStatusMs >= 15000) {
        gLastStatusMs = now;
        const auto& vm = gNode->voltageSensor().latest();
        Serial.printf("[Pole] id=%s parent=%s hops=%u relay=%u volt_st=%u volt=%.1fV hb=%lu time=%s\n",
                      mscb::mesh::formatNodeId(gNode->selfId()).c_str(),
                      mscb::mesh::formatNodeId(gNode->primaryParentId()).c_str(),
                      static_cast<unsigned>(gNode->hopCount()),
                      static_cast<unsigned>(gNode->relay().currentState()),
                      static_cast<unsigned>(vm.status),
                      vm.valid ? (static_cast<double>(vm.voltageDeciV) / 10.0) : 0.0,
                      static_cast<unsigned long>(gNode->heartbeatSentCount()),
                      gNode->isTimeValid() ? "SYNCED" : "UNSYNCED");
    }
}
