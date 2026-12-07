#include <unity.h>

#include <cmath>
#include <map>
#include <string>
#include <vector>

#include "command_manager.h"
#include "gateway_pins.h"
#include "gateway_reliability.h"
#include "lora_radio_config.h"
#include "mesh_protocol.h"
#include "offline_monitor.h"
#include "pole_mesh_node.h"
#include "pole_pins.h"
#include "pole_registry.h"
#include "relay_driver.h"
#include "secure_mesh.h"
#include "telegram_router.h"
#include "zmpt_sensor.h"

using namespace mscb;

void setUp() {}
void tearDown() {}

namespace {

constexpr char   kTestAesKeyHex[] = "00112233445566778899AABBCCDDEEFF";
constexpr double kPi            = 3.14159265358979323846;

class InMemoryAtomicFs : public IAtomicFsBackend {
public:
    std::map<std::string, std::string> files;
    bool failWriteTemp = false;
    bool corruptReadback = false;
    bool failBackupRotate = false;
    bool failCommitRename = false;

    bool exists(const char* path) const override {
        return path && files.find(path) != files.end();
    }

    bool readAll(const char* path, std::string& outData) const override {
        if (!path) return false;
        auto it = files.find(path);
        if (it == files.end()) return false;
        if (corruptReadback && std::string(path).find(".tmp") != std::string::npos) {
            outData = it->second + "CORRUPTED";
            return true;
        }
        outData = it->second;
        return true;
    }

    bool writeAll(const char* path, const std::string& data) override {
        if (!path) return false;
        if (failWriteTemp && std::string(path).find(".tmp") != std::string::npos) {
            return false;
        }
        files[path] = data;
        return true;
    }

    bool renameFile(const char* fromPath, const char* toPath) override {
        if (!fromPath || !toPath) return false;
        std::string from(fromPath);
        std::string to(toPath);
        if (failBackupRotate && to.find(".bak") != std::string::npos) {
            return false;
        }
        if (failCommitRename && to.find(".json") != std::string::npos) {
            return false;
        }
        auto it = files.find(from);
        if (it == files.end()) return false;
        files[to] = it->second;
        files.erase(it);
        return true;
    }

    bool removeFile(const char* path) override {
        if (!path) return false;
        return files.erase(path) > 0;
    }
};

bool dummyJsonValidator(const std::string& s) {
    return s.find("\"poles\":[") != std::string::npos && !s.empty() && s.back() == '}';
}

void generateSineWave(uint16_t* dst, size_t n, double peakCounts, double bias = 2048.0) {
    for (size_t i = 0; i < n; ++i) {
        const double v = bias + peakCounts * std::sin(2.0 * kPi * static_cast<double>(i) / 40.0);
        long r = std::lround(v);
        if (r < 0) r = 0;
        if (r > 4095) r = 4095;
        dst[i] = static_cast<uint16_t>(r);
    }
}

mesh::MeshPacket buildSignedRelayCmd(security::SecureMeshCodec& gwCodec,
                                     const std::vector<uint64_t>& route,
                                     uint64_t targetId,
                                     uint32_t commandId,
                                     uint32_t seq,
                                     uint8_t action) {
    security::RelayCommandPlain plain{};
    plain.targetPoleId = targetId;
    plain.commandId    = commandId;
    plain.seq          = seq;
    plain.action       = action;
    uint8_t sealed[64]{};
    uint8_t sealedLen = 0;
    TEST_ASSERT_TRUE(gwCodec.sealRelayCommand(plain, mesh::kGatewayNodeId, targetId, sealed, sizeof(sealed), sealedLen));

    mesh::MeshPacket pkt{};
    pkt.msgType     = mesh::MeshMsgType::RELAY_CMD;
    pkt.originId    = mesh::kGatewayNodeId;
    pkt.finalDestId = targetId;
    pkt.prevHopId   = mesh::kGatewayNodeId;
    pkt.nextHopId   = route[0];
    pkt.packetId    = 100 + seq;
    pkt.maxHops     = mesh::kMaxMeshHops;
    TEST_ASSERT_TRUE(mesh::wrapRouteEnvelope(route, sealed, sealedLen, pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
    return pkt;
}

} // namespace

// Phase 7A: Owner-locked pins, LoRa RF, ADC1 3-phase map, and input-only safety guards
void test_phase7a_owner_locked_pins_and_rf_config() {
    // Three-phase ZMPT101B owner-locked ADC1 pins + R alias
    TEST_ASSERT_EQUAL_INT(34, POLE_ZMPT_R_ADC_PIN);
    TEST_ASSERT_EQUAL_INT(35, POLE_ZMPT_Y_ADC_PIN);
    TEST_ASSERT_EQUAL_INT(32, POLE_ZMPT_B_ADC_PIN);
    TEST_ASSERT_EQUAL_INT(34, POLE_ZMPT_ADC_PIN);
    TEST_ASSERT_TRUE(pole::matchesOwnerLockedPoleZmptPins(pole::kConfigurablePoleZmptPins));
    TEST_ASSERT_TRUE(pole::validatePoleZmptPins(pole::kConfigurablePoleZmptPins));

    // Reject duplicate ZMPT pins or pins overlapping LoRa / Relay / SPI flash
    TEST_ASSERT_FALSE(pole::validatePoleZmptPins({34, 34, 32}));
    TEST_ASSERT_FALSE(pole::validatePoleZmptPins({34, 35, 26})); // Relay GPIO26
    TEST_ASSERT_FALSE(pole::validatePoleZmptPins({34, 35, 5}));  // LoRa NSS GPIO5
    TEST_ASSERT_FALSE(pole::validatePoleZmptPins({34, 35, 28})); // Unbonded flash GPIO28

    // Input-only GPIO34/35 must NEVER validate for output, only for input/ADC1
    TEST_ASSERT_FALSE(pole::isValidPoleEsp32Gpio(34, true));
    TEST_ASSERT_FALSE(pole::isValidPoleEsp32Gpio(35, true));
    TEST_ASSERT_TRUE(pole::isValidPoleEsp32Adc1Pin(34));
    TEST_ASSERT_TRUE(pole::isValidPoleEsp32Adc1Pin(35));
    TEST_ASSERT_TRUE(pole::isValidPoleEsp32Adc1Pin(32));

    // Pole LoRa pins UNCHANGED
    const auto& pl = pole::kConfigurablePoleLoraPins;
    TEST_ASSERT_EQUAL_INT8(5, pl.nss);
    TEST_ASSERT_EQUAL_INT8(14, pl.rst);
    TEST_ASSERT_EQUAL_INT8(2, pl.dio0);
    TEST_ASSERT_EQUAL_INT8(18, pl.sck);
    TEST_ASSERT_EQUAL_INT8(19, pl.miso);
    TEST_ASSERT_EQUAL_INT8(23, pl.mosi);
    TEST_ASSERT_TRUE(pole::matchesEasyEdaPoleLoraPins(pl));

    // Relay GPIO26 & owner-locked ACTIVE_HIGH
    TEST_ASSERT_EQUAL_INT(26, POLE_RELAY_PIN);
    TEST_ASSERT_EQUAL_INT(MSCB_RELAY_POLARITY_ACTIVE_HIGH, POLE_RELAY_POLARITY);
    TEST_ASSERT_EQUAL_INT(1, POLE_RELAY_OWNER_LOCKED_ACTIVE_HIGH);

    // Gateway pins & locked LoRa RF parameters UNCHANGED
    TEST_ASSERT_EQUAL_INT8(10, hardware::kGatewayLoraPins.nss);
    TEST_ASSERT_EQUAL_INT8(14, hardware::kGatewayLoraPins.rst);
    TEST_ASSERT_EQUAL_INT8(2, hardware::kGatewayLoraPins.dio0);
    TEST_ASSERT_EQUAL_INT8(12, hardware::kGatewayLoraPins.sck);
    TEST_ASSERT_EQUAL_INT8(13, hardware::kGatewayLoraPins.miso);
    TEST_ASSERT_EQUAL_INT8(11, hardware::kGatewayLoraPins.mosi);
    TEST_ASSERT_EQUAL_INT32(433000000L, lora::kActiveRadioConfig.frequencyHz);
    TEST_ASSERT_EQUAL_UINT8(7, lora::kActiveRadioConfig.spreadingFactor);
    TEST_ASSERT_EQUAL_INT32(125000L, lora::kActiveRadioConfig.signalBandwidth);
    TEST_ASSERT_EQUAL_UINT8(5, lora::kActiveRadioConfig.codingRateDenom);
    TEST_ASSERT_EQUAL_UINT8(20, lora::kActiveRadioConfig.txPowerDbm);
    TEST_ASSERT_EQUAL_UINT8(0x12, lora::kActiveRadioConfig.syncWord);
    TEST_ASSERT_EQUAL_UINT16(8, lora::kActiveRadioConfig.preambleSymbols);
    TEST_ASSERT_TRUE(lora::kActiveRadioConfig.crcEnabled);
}

// Phase 7B: Independent 3-phase calibration, RMS, fault detection, and non-blocking interleaved scheduler
void test_phase7b_three_phase_independent_sensors_and_nonblocking_scheduler() {
    pole::ThreePhaseZmptSampler sampler;

    // 1. Default boot MUST be uncalibrated on all three channels (never fabricate 230V)
    TEST_ASSERT_TRUE(sampler.allPinsValid());
    TEST_ASSERT_TRUE(sampler.beginAll());
    TEST_ASSERT_FALSE(sampler.phaseR().isCalibrationVerified());
    TEST_ASSERT_FALSE(sampler.phaseY().isCalibrationVerified());
    TEST_ASSERT_FALSE(sampler.phaseB().isCalibrationVerified());

    // Simulate non-blocking interleaved window over 40ms before calibration
    uint16_t rawR[80], rawY[80], rawB[80];
    generateSineWave(rawR, 80, 0.460 * std::sqrt(2.0) * (4095.0 / 3.3));
    generateSineWave(rawY, 80, 0.42222 * std::sqrt(2.0) * (4095.0 / 3.3));
    generateSineWave(rawB, 80, 0.48333 * std::sqrt(2.0) * (4095.0 / 3.3));

    TEST_ASSERT_TRUE(sampler.startWindow(1000, 1000000UL));
    for (size_t i = 0; i < 80; ++i) {
        const uint32_t tMs = 1000 + static_cast<uint32_t>((i * 500UL) / 1000UL);
        const uint32_t tUs = 1000000UL + static_cast<uint32_t>(i * 500UL);
        const bool done = sampler.stepSample(rawR[i], rawY[i], rawB[i], tMs, tUs);
        if (i < 79) {
            TEST_ASSERT_FALSE(done);
            TEST_ASSERT_TRUE(sampler.isSamplingActive());
        } else {
            TEST_ASSERT_TRUE(done);
            TEST_ASSERT_FALSE(sampler.isSamplingActive());
        }
    }
    TEST_ASSERT_EQUAL_UINT32(1, sampler.stats().completedWindows);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::VoltageSensorStatus::UNCALIBRATED),
                            static_cast<uint8_t>(sampler.phaseR().latest().status));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::VoltageSensorStatus::UNCALIBRATED),
                            static_cast<uint8_t>(sampler.phaseY().latest().status));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::VoltageSensorStatus::UNCALIBRATED),
                            static_cast<uint8_t>(sampler.phaseB().latest().status));

    // 2. Calibrate R, Y, B with DIFFERENT independent factors; Y disconnected -> R & B remain VALID!
    sampler.configurePhase(pole::ZmptPhaseId::PHASE_R, 34, true, 500.0f, 3.3f); // 0.460*500 = 230.0V
    sampler.configurePhase(pole::ZmptPhaseId::PHASE_Y, 35, true, 540.0f, 3.3f); // 0.42222*540 = 228.0V
    sampler.configurePhase(pole::ZmptPhaseId::PHASE_B, 32, true, 480.0f, 3.3f); // 0.48333*480 = 232.0V
    TEST_ASSERT_TRUE(sampler.beginAll());

    TEST_ASSERT_TRUE(sampler.startWindow(3000, 3000000UL));
    for (size_t i = 0; i < 80; ++i) {
        const uint32_t tMs = 3000 + static_cast<uint32_t>((i * 500UL) / 1000UL);
        const uint32_t tUs = 3000000UL + static_cast<uint32_t>(i * 500UL);
        // Short Y channel to GND (< 400 raw) while R & B measure valid AC
        (void)sampler.stepSample(rawR[i], 15U, rawB[i], tMs, tUs);
    }
    TEST_ASSERT_TRUE(sampler.phaseR().latest().valid);
    TEST_ASSERT_INT_WITHIN(15, 2300, sampler.phaseR().latest().voltageDeciV);
    TEST_ASSERT_FALSE(sampler.phaseY().latest().valid);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::VoltageSensorStatus::DISCONNECTED),
                            static_cast<uint8_t>(sampler.phaseY().latest().status));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(pole::ZmptFaultDetail::DISCONNECTED_LOW),
                            static_cast<uint8_t>(sampler.phaseY().latest().faultDetail));
    TEST_ASSERT_TRUE(sampler.phaseB().latest().valid);
    TEST_ASSERT_INT_WITHIN(15, 2320, sampler.phaseB().latest().voltageDeciV);

    // 3. All 3 calibrated and healthy -> independent R, Y, B voltages without factor sharing
    TEST_ASSERT_TRUE(sampler.startWindow(5000, 5000000UL));
    for (size_t i = 0; i < 80; ++i) {
        const uint32_t tMs = 5000 + static_cast<uint32_t>((i * 500UL) / 1000UL);
        const uint32_t tUs = 5000000UL + static_cast<uint32_t>(i * 500UL);
        (void)sampler.stepSample(rawR[i], rawY[i], rawB[i], tMs, tUs);
    }
    TEST_ASSERT_INT_WITHIN(15, 2300, sampler.phaseR().latest().voltageDeciV);
    TEST_ASSERT_INT_WITHIN(15, 2280, sampler.phaseY().latest().voltageDeciV);
    TEST_ASSERT_INT_WITHIN(15, 2320, sampler.phaseB().latest().voltageDeciV);

    // 4. Interrupted scheduler gap (> 5ms) rejects window honestly without fabricating
    TEST_ASSERT_TRUE(sampler.startWindow(7000, 7000000UL));
    TEST_ASSERT_FALSE(sampler.stepSample(rawR[0], rawY[0], rawB[0], 7000, 7000000UL));
    TEST_ASSERT_TRUE(sampler.stepSample(rawR[1], rawY[1], rawB[1], 7025, 7025000UL)); // +25ms stall
    TEST_ASSERT_FALSE(sampler.isSamplingActive());
    TEST_ASSERT_FALSE(sampler.phaseR().latest().valid);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(pole::ZmptFaultDetail::INTERRUPTED),
                            static_cast<uint8_t>(sampler.phaseR().latest().faultDetail));
    // Prior valid value (230.0V at t=5040ms) preserved in lastValid!
    TEST_ASSERT_TRUE(sampler.phaseR().hasLastValid());
    TEST_ASSERT_INT_WITHIN(15, 2300, sampler.phaseR().lastValidDeciV());

    // 5. Floating / rail-clipped / out-of-range sample rejection
    uint16_t floating[80];
    for (size_t i = 0; i < 80; ++i) floating[i] = (i % 2 == 0) ? 2U : 4093U;
    const auto flRes = sampler.phaseR().processRawSamples(floating, 80, 8000);
    TEST_ASSERT_FALSE(flRes.valid);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(pole::ZmptFaultDetail::FLOATING),
                            static_cast<uint8_t>(flRes.faultDetail));

    // LoRa priority: deferSampling defers starting window cleanly
    const uint32_t defBefore = sampler.stats().deferredPolls;
    TEST_ASSERT_FALSE(sampler.poll(9000, 9000000UL, true /* deferSampling */));
    TEST_ASSERT_FALSE(sampler.isSamplingActive());
    TEST_ASSERT_EQUAL_UINT32(defBefore + 1, sampler.stats().deferredPolls);
}

// Phase 7C: Backward-compatible 34-byte & extended 49-byte Heartbeat codec + 3-phase registry
void test_phase7c_heartbeat_34_49_bytes_and_registry_isolation() {
    // 1. Encode & decode extended 49-byte 3-phase heartbeat
    mesh::HeartbeatPayload inHb{};
    inHb.poleId               = 0x111122223333ULL;
    inHb.parentId             = mesh::kGatewayNodeId;
    inHb.hopCount             = 1;
    inHb.parentRssi           = -66;
    inHb.parentSnrX4          = 34;
    inHb.linkScore            = 91;
    inHb.relayState           = 1;
    inHb.voltageStatus        = static_cast<uint8_t>(mesh::VoltageSensorStatus::VALID);
    inHb.voltageDeciV         = 2312;
    inHb.lastValidVoltAgeSec  = 2;
    inHb.lastExecutedSeq      = 7;
    inHb.timeValid            = 1;
    inHb.schedEnabled         = 1;
    inHb.hasThreePhaseExt     = true;
    inHb.extVersion           = mesh::kHeartbeatExtV1Version;
    inHb.yVoltageStatus       = static_cast<uint8_t>(mesh::VoltageSensorStatus::DISCONNECTED);
    inHb.yVoltageDeciV        = 9999; // Must be zeroed on encode when status != VALID
    inHb.yLastValidVoltAgeSec = 140;
    inHb.bVoltageStatus       = static_cast<uint8_t>(mesh::VoltageSensorStatus::VALID);
    inHb.bVoltageDeciV        = 2296;
    inHb.bLastValidVoltAgeSec = 3;

    uint8_t wire[64]{};
    uint8_t wireLen = 0;
    TEST_ASSERT_TRUE(mesh::encodeHeartbeat(inHb, wire, sizeof(wire), wireLen));
    TEST_ASSERT_EQUAL_UINT8(49, wireLen);

    mesh::HeartbeatPayload dec{};
    TEST_ASSERT_TRUE(mesh::decodeHeartbeat(wire, wireLen, dec));
    TEST_ASSERT_TRUE(dec.hasThreePhaseExt);
    TEST_ASSERT_EQUAL_UINT8(1, dec.extVersion);
    TEST_ASSERT_EQUAL_UINT16(2312, dec.voltageDeciV);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::VoltageSensorStatus::DISCONNECTED), dec.yVoltageStatus);
    TEST_ASSERT_EQUAL_UINT16(0, dec.yVoltageDeciV);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::VoltageSensorStatus::VALID), dec.bVoltageStatus);
    TEST_ASSERT_EQUAL_UINT16(2296, dec.bVoltageDeciV);

    // 2. Old 34-byte heartbeat works cleanly and keeps Y/B UNCALIBRATED without copying R
    mesh::HeartbeatPayload legacyHb = inHb;
    legacyHb.hasThreePhaseExt = false;
    legacyHb.extVersion = 0;
    uint8_t wire34[64]{};
    uint8_t len34 = 0;
    TEST_ASSERT_TRUE(mesh::encodeHeartbeat(legacyHb, wire34, sizeof(wire34), len34));
    TEST_ASSERT_EQUAL_UINT8(34, len34);

    mesh::HeartbeatPayload dec34{};
    TEST_ASSERT_TRUE(mesh::decodeHeartbeat(wire34, len34, dec34));
    TEST_ASSERT_FALSE(dec34.hasThreePhaseExt);
    TEST_ASSERT_EQUAL_UINT16(2312, dec34.voltageDeciV);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::VoltageSensorStatus::UNCALIBRATED), dec34.yVoltageStatus);
    TEST_ASSERT_EQUAL_UINT16(0, dec34.yVoltageDeciV);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::VoltageSensorStatus::UNCALIBRATED), dec34.bVoltageStatus);

    // 3. Truncated / unknown / malformed extension data safely ignored without crashing
    mesh::HeartbeatPayload decTrunc{};
    TEST_ASSERT_TRUE(mesh::decodeHeartbeat(wire, 40, decTrunc));
    TEST_ASSERT_FALSE(decTrunc.hasThreePhaseExt);
    TEST_ASSERT_TRUE(decTrunc.extMalformed);
    TEST_ASSERT_EQUAL_UINT16(2312, decTrunc.voltageDeciV);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::VoltageSensorStatus::UNCALIBRATED), decTrunc.yVoltageStatus);

    uint8_t badVer[49]{};
    for (int i = 0; i < 49; ++i) badVer[i] = wire[i];
    badVer[34] = 99;
    mesh::HeartbeatPayload decBadVer{};
    TEST_ASSERT_TRUE(mesh::decodeHeartbeat(badVer, 49, decBadVer));
    TEST_ASSERT_FALSE(decBadVer.hasThreePhaseExt);
    TEST_ASSERT_TRUE(decBadVer.extMalformed);

    // 4. PoleRegistry & OfflineMonitor maintain independent phase live/last-known states
    PoleRegistry reg;
    std::string err;
    mesh::DiscoveryReportPayload dr{};
    dr.poleId = inHb.poleId; dr.selectedParentId = mesh::kGatewayNodeId; dr.hopCount = 1; dr.parentLinkScore = 90;
    reg.onDiscoveryReport(dr, 1000);
    TEST_ASSERT_TRUE(reg.registerPendingPole(inHb.poleId, "P3Phase", "Zone1", mesh::kGatewayNodeId, 100, err));

    OfflineMonitor monitor({50000, 20000});
    HealthAlertEvent ev;
    reg.updateHeartbeatTelemetry(dec, 2000, 1750000100);
    monitor.onPoleCommunication(reg, inHb.poleId, 2000, 1750000100, ev);

    const PoleRecord* rec = reg.find(inHb.poleId);
    TEST_ASSERT_NOT_NULL(rec);
    TEST_ASSERT_TRUE(rec->currentVoltageValid);
    TEST_ASSERT_EQUAL_UINT16(2312, rec->currentVoltageDeciV);
    TEST_ASSERT_FALSE(rec->phaseY.currentValid);
    TEST_ASSERT_FALSE(rec->phaseY.lastKnownValid);
    TEST_ASSERT_TRUE(rec->phaseB.currentValid);
    TEST_ASSERT_EQUAL_UINT16(2296, rec->phaseB.currentDeciV);

    // Going offline clears all 3 live valid flags while keeping R & B Last Known independent
    const auto alerts = monitor.evaluate(reg, 60000, 1750000160);
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(alerts.size()));
    rec = reg.find(inHb.poleId);
    TEST_ASSERT_FALSE(rec->currentVoltageValid);
    TEST_ASSERT_FALSE(rec->phaseB.currentValid);
    TEST_ASSERT_TRUE(rec->lastKnownVoltageValid);
    TEST_ASSERT_EQUAL_UINT16(2312, rec->lastKnownVoltageDeciV);
    TEST_ASSERT_TRUE(rec->phaseB.lastKnownValid);
    TEST_ASSERT_EQUAL_UINT16(2296, rec->phaseB.lastKnownDeciV);

    // Telegram Active Detail renders R/Y/B independently
    TelegramRouter router;
    RouterInputContext ctx{};
    ctx.authorizedAdminChatId = "10001";
    ctx.poles = reg.all();
    const auto view = router.handleIncoming("10001", "av:111122223333", true, ctx);
    TEST_ASSERT_TRUE(view.replyText.find("Phase R (GPIO34): Unavailable (Pole Offline)") != std::string::npos);
    TEST_ASSERT_TRUE(view.replyText.find("231.2 V (Last Known)") != std::string::npos);
    TEST_ASSERT_TRUE(view.replyText.find("Phase B (GPIO32): Unavailable (Pole Offline)") != std::string::npos);
    TEST_ASSERT_TRUE(view.replyText.find("229.6 V (Last Known)") != std::string::npos);
}

// Phase 7D & 7E: Pending retries, RouteAssign queue, Parent-Child delete protection, Atomic/Backup Flash, Callback Dedup
void test_phase7de_registration_delete_restore_and_crash_safe_storage() {
    // 1. Parent-child delete protection in BOTH PoleRegistry & TelegramRouter
    PoleRegistry reg;
    std::string err;
    auto addPole = [&](uint64_t id, const std::string& name, uint64_t parentId) {
        mesh::DiscoveryReportPayload dr{};
        dr.poleId = id; dr.selectedParentId = parentId;
        dr.hopCount = (parentId == mesh::kGatewayNodeId) ? 1 : 2;
        dr.parentLinkScore = 88;
        TEST_ASSERT_EQUAL_INT(static_cast<int>(DiscoveryOutcome::NEW_PENDING),
                              static_cast<int>(reg.onDiscoveryReport(dr, 1000)));
        TEST_ASSERT_TRUE(reg.registerPendingPole(id, name, "Road", parentId, 100, err));
    };

    const uint64_t p1 = 0xAA0100000001ULL;
    const uint64_t p2 = 0xAA0200000002ULL;
    addPole(p1, "Pole-1", mesh::kGatewayNodeId);
    addPole(p2, "Pole-2", p1); // Child depends on P1

    // Attempt to delete Pole-1 while active child Pole-2 depends on it -> MUST block!
    TEST_ASSERT_FALSE(reg.deletePole(p1, 200, err));
    TEST_ASSERT_TRUE(err.find("active") != std::string::npos);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(PoleRegState::ACTIVE),
                          static_cast<int>(reg.find(p1)->state));

    // TelegramRouter UI also refuses delete confirmation & adc: delete when children active
    TelegramRouter router;
    RouterInputContext ctx{};
    ctx.authorizedAdminChatId = "10001";
    ctx.poles = reg.all();
    const auto delAsk = router.handleIncoming("10001", "ad:AA0100000001", true, ctx);
    TEST_ASSERT_TRUE(delAsk.replyText.find("Cannot delete Pole") != std::string::npos);
    TEST_ASSERT_TRUE(delAsk.inlineKeyboardJson.find("adc:AA0100000001") == std::string::npos);
    const auto staleTap = router.handleIncoming("10001", "adc:AA0100000001", true, ctx);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(RouterActionType::NONE), static_cast<int>(staleTap.action));

    // Delete child P2 first, then parent P1 -> BOTH soft-delete cleanly, re-detection stays DELETED, restore works
    TEST_ASSERT_TRUE(reg.deletePole(p2, 210, err));
    TEST_ASSERT_TRUE(reg.deletePole(p1, 220, err));
    mesh::DiscoveryReportPayload reDet{};
    reDet.poleId = p1; reDet.selectedParentId = mesh::kGatewayNodeId; reDet.hopCount = 1;
    TEST_ASSERT_EQUAL_INT(static_cast<int>(DiscoveryOutcome::REDETECTED_DELETED),
                          static_cast<int>(reg.onDiscoveryReport(reDet, 3000)));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(PoleRegState::DELETED), static_cast<int>(reg.find(p1)->state));
    TEST_ASSERT_TRUE(reg.restoreDeletedPole(p1, 300, err));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(PoleRegState::ACTIVE), static_cast<int>(reg.find(p1)->state));

    // 2. Crash-safe atomic save, write-failure protection, readback mismatch protection, and .bak recovery
    InMemoryAtomicFs fs;
    const std::string v1Json = "{\"version\":3,\"poles\":[{\"id\":\"AA0100000001\"}]}";
    const std::string v2Json = "{\"version\":3,\"poles\":[{\"id\":\"AA0100000001\"},{\"id\":\"AA0200000002\"}]}";

    TEST_ASSERT_EQUAL_INT(static_cast<int>(AtomicSaveStatus::OK),
                          static_cast<int>(saveAtomicWithBackup(fs, "/mscb_poles.json", "/mscb_poles.tmp", "/mscb_poles.bak", v1Json, dummyJsonValidator)));

    // Write failure or readback mismatch leaves existing v1Json primary intact
    fs.failWriteTemp = true;
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AtomicSaveStatus::FAIL_WRITE_TEMP),
                          static_cast<int>(saveAtomicWithBackup(fs, "/mscb_poles.json", "/mscb_poles.tmp", "/mscb_poles.bak", v2Json, dummyJsonValidator)));
    fs.failWriteTemp = false;
    std::string loaded;
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AtomicLoadStatus::PRIMARY_OK),
                          static_cast<int>(loadWithBackupFallback(fs, "/mscb_poles.json", "/mscb_poles.bak", dummyJsonValidator, loaded)));
    TEST_ASSERT_EQUAL_STRING(v1Json.c_str(), loaded.c_str());

    fs.corruptReadback = true;
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AtomicSaveStatus::FAIL_READBACK_MISMATCH),
                          static_cast<int>(saveAtomicWithBackup(fs, "/mscb_poles.json", "/mscb_poles.tmp", "/mscb_poles.bak", v2Json, dummyJsonValidator)));
    fs.corruptReadback = false;

    // Clean v2 save creates .bak containing v1Json
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AtomicSaveStatus::OK),
                          static_cast<int>(saveAtomicWithBackup(fs, "/mscb_poles.json", "/mscb_poles.tmp", "/mscb_poles.bak", v2Json, dummyJsonValidator)));
    TEST_ASSERT_TRUE(fs.exists("/mscb_poles.bak"));

    // Corrupt primary JSON -> automatic fallback to intact .bak WITHOUT deleting corrupt primary!
    fs.files["/mscb_poles.json"] = "{corrupt trunc";
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AtomicLoadStatus::BACKUP_RECOVERED),
                          static_cast<int>(loadWithBackupFallback(fs, "/mscb_poles.json", "/mscb_poles.bak", dummyJsonValidator, loaded)));
    TEST_ASSERT_EQUAL_STRING(v1Json.c_str(), loaded.c_str());
    TEST_ASSERT_TRUE(fs.exists("/mscb_poles.json"));

    // Corrupt both -> FAILED_CORRUPT cleanly reported, files never auto-wiped!
    fs.files["/mscb_poles.bak"] = "bad";
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AtomicLoadStatus::FAILED_CORRUPT),
                          static_cast<int>(loadWithBackupFallback(fs, "/mscb_poles.json", "/mscb_poles.bak", dummyJsonValidator, loaded)));
    TEST_ASSERT_TRUE(fs.exists("/mscb_poles.json"));

    // 3. PendingRouteAssignQueue retry/backoff + CallbackDeduplicator
    PendingRouteAssignQueue rq;
    TEST_ASSERT_TRUE(rq.enqueue(p1, 1000));
    TEST_ASSERT_TRUE(rq.enqueue(p1, 1000)); // Deduplicated!
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(rq.size()));
    DeferredRouteAssignEntry ent{};
    TEST_ASSERT_TRUE(rq.popNextReady(1000, ent));
    rq.reportOutcome(ent, false, 1010); // Schedules retry +250ms
    TEST_ASSERT_FALSE(rq.popNextReady(1200, ent));
    TEST_ASSERT_TRUE(rq.popNextReady(1270, ent));
    rq.reportOutcome(ent, true, 1270);
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(rq.size()));

    CallbackDeduplicator dedup;
    TEST_ASSERT_FALSE(dedup.seenOrRecord("cb_1"));
    TEST_ASSERT_TRUE(dedup.seenOrRecord("cb_1"));  // Duplicate tap blocked
    TEST_ASSERT_FALSE(dedup.seenOrRecord("cb_2"));
}

// Phase 7F: Owner-locked ACTIVE_HIGH NVS conflict detection + 3-Pole Individual/Branch/All ON/OFF control
void test_phase7f_active_high_nvs_conflict_and_three_pole_control() {
    // 1. NVS polarity resolution refuses conflicting saved ACTIVE_LOW
    const auto cLow = pole::resolveOwnerLockedRelayPolarity(true, MSCB_RELAY_POLARITY_ACTIVE_LOW, true);
    TEST_ASSERT_TRUE(cLow.conflictDetected);
    TEST_ASSERT_TRUE(cLow.nvsWriteRequired);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(pole::RelayPolarity::ACTIVE_HIGH),
                          static_cast<int>(cLow.effectivePolarity));

    const auto cAbsent = pole::resolveOwnerLockedRelayPolarity(false, 0xFF, true);
    TEST_ASSERT_FALSE(cAbsent.conflictDetected);
    TEST_ASSERT_TRUE(cAbsent.nvsWriteRequired);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(pole::RelayPolarity::ACTIVE_HIGH),
                          static_cast<int>(cAbsent.effectivePolarity));

    const auto cOk = pole::resolveOwnerLockedRelayPolarity(true, MSCB_RELAY_POLARITY_ACTIVE_HIGH, true);
    TEST_ASSERT_FALSE(cOk.conflictDetected);
    TEST_ASSERT_FALSE(cOk.nvsWriteRequired);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(pole::RelayPolarity::ACTIVE_HIGH),
                          static_cast<int>(cOk.effectivePolarity));

    // 2. Three Poles (P1, P2, P3) with GPIO26 ACTIVE_HIGH executing All ON & All OFF + verified ACKs
    security::MemoryNonceStore gwNonce, n1, n2, n3;
    security::SecureMeshCodec gwCodec;
    gwCodec.setNonceStore(&gwNonce);
    TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kTestAesKeyHex, mesh::kGatewayNodeId));

    const uint64_t ids[3] = {0xBB0100000001ULL, 0xBB0200000002ULL, 0xBB0300000003ULL};
    pole::PoleMeshNode p1(ids[0]), p2(ids[1]), p3(ids[2]);
    pole::PoleMeshNode* nodes[3] = {&p1, &p2, &p3};
    security::MemoryNonceStore* stores[3] = {&n1, &n2, &n3};

    CommandManager cmdMgr;
    for (int i = 0; i < 3; ++i) {
        nodes[i]->setNonceStore(stores[i]);
        TEST_ASSERT_TRUE(nodes[i]->provisionNewMeshKeyHex(kTestAesKeyHex, 1));
        TEST_ASSERT_TRUE(nodes[i]->relay().begin());
        TEST_ASSERT_EQUAL_INT(static_cast<int>(pole::RelayPolarity::ACTIVE_HIGH),
                              static_cast<int>(nodes[i]->relay().polarity()));
        TEST_ASSERT_EQUAL_UINT8(0, nodes[i]->relay().readbackLevel()); // Safe OFF at boot
        // Attach direct to Gateway
        mesh::MeshPacket gwB{};
        gwB.msgType = mesh::MeshMsgType::GATEWAY_BEACON;
        gwB.originId = mesh::kGatewayNodeId;
        gwB.prevHopId = mesh::kGatewayNodeId;
        gwB.finalDestId = mesh::kBroadcastNodeId;
        gwB.packetId = 1;
        gwB.maxHops = 1;
        mesh::GatewayBeaconPayload gbp{1};
        mesh::encodeGatewayBeacon(gbp, gwB.payload, sizeof(gwB.payload), gwB.payloadLen);
        nodes[i]->onReceivePacket(gwB, -62, 9.0f, 1000);
        nodes[i]->tick(1050);
    }

    // Gateway All ON command across all 3 Poles
    const auto enqOn = cmdMgr.enqueueTargets(
        {{ids[0], "P1"}, {ids[1], "P2"}, {ids[2], "P3"}},
        1 /* ON */,
        CommandScope::ALL,
        2000);
    TEST_ASSERT_EQUAL_UINT32(3, static_cast<uint32_t>(enqOn.queuedCount));

    for (int i = 0; i < 3; ++i) {
        PoleCommandRecord cmdRec{};
        TEST_ASSERT_TRUE(cmdMgr.popNextReadyToSend(cmdRec, 2100 + i));
        TEST_ASSERT_TRUE(cmdMgr.markSent(cmdRec.commandId, 2100 + i));

        int idx = (cmdRec.targetPoleId == ids[0]) ? 0 : ((cmdRec.targetPoleId == ids[1]) ? 1 : 2);
        const mesh::MeshPacket cmdPkt = buildSignedRelayCmd(gwCodec, {ids[idx]}, ids[idx], cmdRec.commandId, cmdRec.seq, 1);
        nodes[idx]->onReceivePacket(cmdPkt, -62, 9.0f, 2120 + i);
        TEST_ASSERT_EQUAL_UINT8(1, nodes[idx]->relay().readbackLevel()); // ACTIVE_HIGH ON -> HIGH(1)
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::ON),
                                static_cast<uint8_t>(nodes[idx]->relay().currentState()));

        // Verify signed RELAY_ACK returns & confirms in CommandManager
        mesh::MeshPacket tx{};
        bool gotAck = false;
        while (nodes[idx]->popTxPacket(tx)) {
            if (tx.msgType == mesh::MeshMsgType::RELAY_ACK) {
                security::RelayAckPlain ack{};
                TEST_ASSERT_TRUE(gwCodec.openRelayAck(tx.payload, tx.payloadLen, tx.originId, tx.finalDestId, ack));
                PoleCommandRecord upd{};
                AckMatchOutcome out{};
                TEST_ASSERT_TRUE(cmdMgr.onAckReceived(ack, 2150 + i, upd, out));
                TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::CONFIRMED_ON),
                                        static_cast<uint8_t>(upd.status));
                TEST_ASSERT_EQUAL_UINT8(1, upd.gpioReadback);
                gotAck = true;
            }
        }
        TEST_ASSERT_TRUE(gotAck);
    }

    // Individual OFF on Pole 2 while P1 & P3 stay ON
    const auto enqP2Off = cmdMgr.enqueueTargets({{ids[1], "P2"}}, 0 /* OFF */, CommandScope::INDIVIDUAL, 3000);
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(enqP2Off.queuedCount));
    PoleCommandRecord p2Off{};
    TEST_ASSERT_TRUE(cmdMgr.popNextReadyToSend(p2Off, 3010));
    TEST_ASSERT_TRUE(cmdMgr.markSent(p2Off.commandId, 3010));
    p2.onReceivePacket(buildSignedRelayCmd(gwCodec, {ids[1]}, ids[1], p2Off.commandId, p2Off.seq, 0), -62, 9.0f, 3020);
    TEST_ASSERT_EQUAL_UINT8(0, p2.relay().readbackLevel()); // OFF -> LOW(0)
    TEST_ASSERT_EQUAL_UINT8(1, p1.relay().readbackLevel()); // P1 unaffected
    TEST_ASSERT_EQUAL_UINT8(1, p3.relay().readbackLevel()); // P3 unaffected
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_phase7a_owner_locked_pins_and_rf_config);
    RUN_TEST(test_phase7b_three_phase_independent_sensors_and_nonblocking_scheduler);
    RUN_TEST(test_phase7c_heartbeat_34_49_bytes_and_registry_isolation);
    RUN_TEST(test_phase7de_registration_delete_restore_and_crash_safe_storage);
    RUN_TEST(test_phase7f_active_high_nvs_conflict_and_three_pole_control);
    return UNITY_END();
}
