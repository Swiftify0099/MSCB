#include <unity.h>

#include <cstring>
#include <string>
#include <vector>

#include "config_store.h"
#include "gateway_app.h"
#include "gateway_pins.h"
#include "lora_radio_config.h"
#include "mesh_protocol.h"
#include "ota_boot_validator.h"
#include "ota_protocol.h"
#include "pole_mesh_node.h"
#include "pole_pins.h"
#include "secure_mesh.h"

using namespace mscb;

void setUp() {}
void tearDown() {}

namespace {

bool buildWireGatewayBeacon(uint32_t seq,
                            uint32_t packetId,
                            uint64_t originId,
                            uint64_t nextHopId,
                            uint8_t* outWire,
                            size_t outCap,
                            size_t& outLen) {
    mesh::MeshPacket pkt;
    pkt.msgType     = mesh::MeshMsgType::GATEWAY_BEACON;
    pkt.originId    = originId;
    pkt.finalDestId = mesh::kBroadcastNodeId;
    pkt.prevHopId   = originId;
    pkt.nextHopId   = nextHopId;
    pkt.packetId    = packetId;
    pkt.hopCount    = 0;
    pkt.maxHops     = 1;

    mesh::GatewayBeaconPayload bp{seq};
    if (!mesh::encodeGatewayBeacon(bp, pkt.payload, sizeof(pkt.payload), pkt.payloadLen)) {
        return false;
    }
    return mesh::encodePacket(pkt, outWire, outCap, outLen);
}

struct ConsoleCapture {
    std::vector<std::string> lines;
    GatewayRuntimeDiagSnapshot snap;
    uint32_t loraDiagCbCount = 0;
    uint32_t configDiagCbCount = 0;

    std::string joined() const {
        std::string all;
        for (const auto& l : lines) {
            all += l;
            all += '\n';
        }
        return all;
    }
};

class MockHaltedPlatform : public ota::IOtaBootPlatform {
public:
    bool getRunningPartitionInfo(ota::OtaRunningPartitionInfo& outInfo) const override {
        outInfo.valid = true;
        outInfo.address = 0x150000UL;
        outInfo.subtype = 0x11;
        outInfo.label = "ota_1";
        outInfo.appDescReadable = true;
        outInfo.appVersion = "5.0.0-phase5";
        return true;
    }
    ota::OtaPartitionImageState getRunningPartitionState() const override {
        return ota::OtaPartitionImageState::PENDING_VERIFY;
    }
    uint32_t getLastInvalidPartitionAddress() const override { return 0; }
    bool isRollbackPossible() const override { return true; }
    bool markAppValidCancelRollback(int32_t& outErrCode) override {
        outErrCode = 0;
        return true;
    }
    bool markAppInvalidRollbackAndReboot(int32_t& outErrCode) override {
        outErrCode = -1;
        return false;
    }
};

} // namespace

// 1. Locked shared RF parameters remain strictly synchronized.
void test_locked_shared_rf_config_unchanged() {
    const auto& rf = lora::kActiveRadioConfig;
    TEST_ASSERT_EQUAL_INT32(433000000L, rf.frequencyHz);
    TEST_ASSERT_EQUAL_UINT8(7, rf.spreadingFactor);
    TEST_ASSERT_EQUAL_INT32(125000L, rf.signalBandwidth);
    TEST_ASSERT_EQUAL_UINT8(5, rf.codingRateDenom);
    TEST_ASSERT_EQUAL_UINT16(8, rf.preambleSymbols);
    TEST_ASSERT_TRUE(rf.crcEnabled);
    TEST_ASSERT_EQUAL_UINT8(20, rf.txPowerDbm);
    TEST_ASSERT_EQUAL_UINT8(0x12, rf.syncWord);
    TEST_ASSERT_FALSE(rf.implicitHeader);
}

// 2. Locked Gateway pins (10, 14, 2, 12, 13, 11) valid and legacy pins rejected.
void test_locked_gateway_pins_and_legacy_rejection() {
    const auto& gp = hardware::kGatewayLoraPins;
    TEST_ASSERT_EQUAL_INT8(10, gp.nss);
    TEST_ASSERT_EQUAL_INT8(14, gp.rst);
    TEST_ASSERT_EQUAL_INT8(2, gp.dio0);
    TEST_ASSERT_EQUAL_INT8(12, gp.sck);
    TEST_ASSERT_EQUAL_INT8(13, gp.miso);
    TEST_ASSERT_EQUAL_INT8(11, gp.mosi);

    const auto okRpt = hardware::validateGatewayLoraPins(gp, true);
    TEST_ASSERT_TRUE(okRpt.validForBoard);
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(okRpt.issueCount));

    const auto badRpt = hardware::validateGatewayLoraPins(hardware::kSuppliedGatewayLoraPins, true);
    TEST_ASSERT_FALSE(badRpt.validForBoard);
}

// 3. Locked Pole pins (5, 14, 2, 18, 19, 23), DIO0=2, Relay=26, UNCONFIRMED.
void test_locked_pole_pins_and_relay_polarity_guard() {
    const auto& pp = pole::kConfigurablePoleLoraPins;
    TEST_ASSERT_EQUAL_INT8(5, pp.nss);
    TEST_ASSERT_EQUAL_INT8(14, pp.rst);
    TEST_ASSERT_EQUAL_INT8(2, pp.dio0);
    TEST_ASSERT_EQUAL_INT8(18, pp.sck);
    TEST_ASSERT_EQUAL_INT8(19, pp.miso);
    TEST_ASSERT_EQUAL_INT8(23, pp.mosi);
    TEST_ASSERT_TRUE(pole::validatePoleLoraPins(pp));
    TEST_ASSERT_EQUAL_INT(26, POLE_RELAY_PIN);
    TEST_ASSERT_EQUAL_INT(MSCB_RELAY_POLARITY_ACTIVE_HIGH, POLE_RELAY_POLARITY);
    TEST_ASSERT_EQUAL_INT(34, POLE_ZMPT_R_ADC_PIN);
    TEST_ASSERT_EQUAL_INT(35, POLE_ZMPT_Y_ADC_PIN);
    TEST_ASSERT_EQUAL_INT(32, POLE_ZMPT_B_ADC_PIN);
    TEST_ASSERT_EQUAL_INT(POLE_ZMPT_R_ADC_PIN, POLE_ZMPT_ADC_PIN);
}

// 4-6. Gateway Beacon wire encode -> Pole raw ingest -> broadcast & unicast filter acceptance.
void test_pole_raw_ingest_accepts_broadcast_and_unicast_gateway_beacon() {
    constexpr uint64_t kPoleId = 0x84C394F57630ULL;
    pole::PoleMeshNode node(kPoleId);

    uint8_t wire[mesh::kMaxPacketBytes]{};
    size_t wireLen = 0;
    TEST_ASSERT_TRUE(buildWireGatewayBeacon(
        1, 10, mesh::kGatewayNodeId, mesh::kBroadcastNodeId, wire, sizeof(wire), wireLen));

    TEST_ASSERT_TRUE(node.ingestRawFrame(wire, wireLen, -62, 9.25f, 1000));
    TEST_ASSERT_EQUAL_UINT32(1, node.rawRxPacketCount());
    TEST_ASSERT_EQUAL_UINT32(static_cast<uint32_t>(wireLen), node.rawRxByteCount());
    TEST_ASSERT_EQUAL_UINT32(1, node.packetDecodeOkCount());
    TEST_ASSERT_EQUAL_UINT32(0, node.packetDecodeFailCount());
    TEST_ASSERT_EQUAL_UINT32(1, node.decodedGatewayBeaconCount());
    TEST_ASSERT_EQUAL_UINT32(1, node.gatewayBeaconValidCount());
    TEST_ASSERT_EQUAL_UINT32(1, node.gatewayBeaconRxCount());
    TEST_ASSERT_EQUAL_UINT32(0, node.gatewayBeaconRejectOriginCount());
    TEST_ASSERT_EQUAL_UINT32(0, node.gatewayBeaconRejectNextHopCount());
    TEST_ASSERT_EQUAL_UINT32(0, node.gatewayBeaconPayloadDecodeFailCount());
    TEST_ASSERT_TRUE(node.hasLastRxPacket());
    TEST_ASSERT_EQUAL_INT16(-62, node.lastRxRssi());
    TEST_ASSERT_EQUAL_UINT32(1000, node.lastRxMs());
    TEST_ASSERT_TRUE(node.hasLastDecodedMsg());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::MeshMsgType::GATEWAY_BEACON),
                            node.lastDecodedMsgType());

    // Unicast nextHop == selfId_ also accepted
    TEST_ASSERT_TRUE(buildWireGatewayBeacon(
        2, 11, mesh::kGatewayNodeId, kPoleId, wire, sizeof(wire), wireLen));
    TEST_ASSERT_TRUE(node.ingestRawFrame(wire, wireLen, -64, 8.5f, 5000));
    TEST_ASSERT_EQUAL_UINT32(2, node.rawRxPacketCount());
    TEST_ASSERT_EQUAL_UINT32(2, node.packetDecodeOkCount());
    TEST_ASSERT_EQUAL_UINT32(2, node.decodedGatewayBeaconCount());
    TEST_ASSERT_EQUAL_UINT32(2, node.gatewayBeaconValidCount());
    TEST_ASSERT_EQUAL_UINT32(2, node.gatewayBeaconRxCount());
}

// 7. Corrupted wire CRC / truncated raw RX frame increments raw_rx + decode_fail, not beacon_rx.
void test_pole_corrupted_and_truncated_raw_rx_frames_counted_and_rejected() {
    constexpr uint64_t kPoleId = 0x84C394F57630ULL;
    pole::PoleMeshNode node(kPoleId);

    uint8_t wire[mesh::kMaxPacketBytes]{};
    size_t wireLen = 0;
    TEST_ASSERT_TRUE(buildWireGatewayBeacon(
        1, 10, mesh::kGatewayNodeId, mesh::kBroadcastNodeId, wire, sizeof(wire), wireLen));

    uint8_t badCrc[mesh::kMaxPacketBytes]{};
    std::memcpy(badCrc, wire, wireLen);
    badCrc[wireLen - 1] ^= 0xFF;

    TEST_ASSERT_FALSE(node.ingestRawFrame(badCrc, wireLen, -85, 2.0f, 1200));
    TEST_ASSERT_EQUAL_UINT32(1, node.rawRxPacketCount());
    TEST_ASSERT_EQUAL_UINT32(static_cast<uint32_t>(wireLen), node.rawRxByteCount());
    TEST_ASSERT_EQUAL_UINT32(0, node.packetDecodeOkCount());
    TEST_ASSERT_EQUAL_UINT32(1, node.packetDecodeFailCount());
    TEST_ASSERT_EQUAL_UINT32(0, node.decodedGatewayBeaconCount());
    TEST_ASSERT_EQUAL_UINT32(0, node.gatewayBeaconRxCount());
    TEST_ASSERT_FALSE(node.hasParent());
    TEST_ASSERT_EQUAL_INT16(-85, node.lastRxRssi());

    // Truncated frame
    TEST_ASSERT_FALSE(node.ingestRawFrame(wire, 12, -88, -1.0f, 1500));
    TEST_ASSERT_EQUAL_UINT32(2, node.rawRxPacketCount());
    TEST_ASSERT_EQUAL_UINT32(static_cast<uint32_t>(wireLen + 12), node.rawRxByteCount());
    TEST_ASSERT_EQUAL_UINT32(2, node.packetDecodeFailCount());
    TEST_ASSERT_FALSE(node.hasParent());
}

// 8-10. Gateway Beacon filter strictly rejects wrong origin, wrong nextHop, and bad payload.
void test_pole_gateway_beacon_filters_reject_origin_nexthop_and_bad_payload() {
    constexpr uint64_t kPoleId = 0x84C394F57630ULL;
    pole::PoleMeshNode node(kPoleId);

    uint8_t wire[mesh::kMaxPacketBytes]{};
    size_t wireLen = 0;

    // Wrong origin
    TEST_ASSERT_TRUE(buildWireGatewayBeacon(
        1, 20, 0x222200000001ULL, mesh::kBroadcastNodeId, wire, sizeof(wire), wireLen));
    TEST_ASSERT_TRUE(node.ingestRawFrame(wire, wireLen, -70, 7.0f, 1000));
    TEST_ASSERT_EQUAL_UINT32(1, node.decodedGatewayBeaconCount());
    TEST_ASSERT_EQUAL_UINT32(1, node.gatewayBeaconRejectOriginCount());
    TEST_ASSERT_EQUAL_UINT32(0, node.gatewayBeaconValidCount());
    TEST_ASSERT_FALSE(node.hasParent());

    // Wrong nextHop
    TEST_ASSERT_TRUE(buildWireGatewayBeacon(
        2, 21, mesh::kGatewayNodeId, 0x999900000001ULL, wire, sizeof(wire), wireLen));
    TEST_ASSERT_TRUE(node.ingestRawFrame(wire, wireLen, -70, 7.0f, 1100));
    TEST_ASSERT_EQUAL_UINT32(2, node.decodedGatewayBeaconCount());
    TEST_ASSERT_EQUAL_UINT32(1, node.gatewayBeaconRejectNextHopCount());
    TEST_ASSERT_EQUAL_UINT32(0, node.gatewayBeaconValidCount());
    TEST_ASSERT_FALSE(node.hasParent());

    // Malformed payload (truncated < 4 bytes)
    mesh::MeshPacket badPayloadPkt;
    badPayloadPkt.msgType     = mesh::MeshMsgType::GATEWAY_BEACON;
    badPayloadPkt.originId    = mesh::kGatewayNodeId;
    badPayloadPkt.finalDestId = mesh::kBroadcastNodeId;
    badPayloadPkt.prevHopId   = mesh::kGatewayNodeId;
    badPayloadPkt.nextHopId   = mesh::kBroadcastNodeId;
    badPayloadPkt.packetId    = 22;
    badPayloadPkt.hopCount    = 0;
    badPayloadPkt.maxHops     = 1;
    badPayloadPkt.payloadLen  = 2;
    badPayloadPkt.payload[0]  = 0x01;
    badPayloadPkt.payload[1]  = 0x02;
    TEST_ASSERT_TRUE(mesh::encodePacket(badPayloadPkt, wire, sizeof(wire), wireLen));
    TEST_ASSERT_TRUE(node.ingestRawFrame(wire, wireLen, -70, 7.0f, 1200));
    TEST_ASSERT_EQUAL_UINT32(3, node.decodedGatewayBeaconCount());
    TEST_ASSERT_EQUAL_UINT32(1, node.gatewayBeaconPayloadDecodeFailCount());
    TEST_ASSERT_EQUAL_UINT32(0, node.gatewayBeaconValidCount());
    TEST_ASSERT_FALSE(node.hasParent());
}

// 11. Valid Gateway Beacon selects parent, queues discovery, tracks parent age & timeout.
void test_pole_parent_selection_discovery_age_and_timeout_status() {
    constexpr uint64_t kPoleId = 0x84C394F57630ULL;
    pole::PoleMeshConfig cfg;
    cfg.neighborTimeoutMs = 15000;
    pole::PoleMeshNode node(kPoleId, cfg);

    uint8_t wire[mesh::kMaxPacketBytes]{};
    size_t wireLen = 0;
    TEST_ASSERT_TRUE(buildWireGatewayBeacon(
        1, 100, mesh::kGatewayNodeId, mesh::kBroadcastNodeId, wire, sizeof(wire), wireLen));

    TEST_ASSERT_TRUE(node.ingestRawFrame(wire, wireLen, -58, 10.5f, 1000));
    node.tick(1050);

    TEST_ASSERT_TRUE(node.hasParent());
    TEST_ASSERT_EQUAL_UINT64(mesh::kGatewayNodeId, node.primaryParentId());
    TEST_ASSERT_EQUAL_UINT8(1, node.hopCount());
    TEST_ASSERT_EQUAL_INT16(-58, node.primaryParentRssi());
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(1, node.discoveryQueuedCount());

    uint32_t ageMs = 0;
    TEST_ASSERT_TRUE(node.parentAgeMs(2500, ageMs));
    TEST_ASSERT_EQUAL_UINT32(1500, ageMs);
    TEST_ASSERT_EQUAL_STRING("ACTIVE", node.parentTimeoutStatus(2500));

    mesh::MeshPacket txPkt;
    bool foundDisc = false;
    while (node.popTxPacket(txPkt)) {
        if (txPkt.msgType == mesh::MeshMsgType::DISCOVERY_REPORT) {
            foundDisc = true;
            TEST_ASSERT_EQUAL_UINT64(mesh::kGatewayNodeId, txPkt.finalDestId);
            TEST_ASSERT_EQUAL_UINT64(mesh::kGatewayNodeId, txPkt.nextHopId);
        }
    }
    TEST_ASSERT_TRUE(foundDisc);

    // Expire parent beyond neighborTimeoutMs (1000 + 15000 = 16000)
    node.tick(17000);
    TEST_ASSERT_FALSE(node.hasParent());
    TEST_ASSERT_EQUAL_UINT32(1, node.parentLossCount());
    TEST_ASSERT_EQUAL_STRING("TIMED_OUT", node.parentTimeoutStatus(17000));
}

// 12-13. GatewayBeaconScheduler state transitions, RadioTxPacer block, TX fail backoff, encode fail, & recovery.
void test_gateway_beacon_scheduler_failures_pacer_and_fast_retry() {
    GatewayBeaconScheduler sched(4000, 500);

    // Initial state
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(GatewayBeaconStage::NOT_SCHEDULED),
                            static_cast<uint8_t>(sched.currentState()));
    TEST_ASSERT_EQUAL_STRING("NOT_SCHEDULED", sched.lastFailureReason().c_str());

    // Blocked by boot validation
    sched.noteBootValidationBlocked();
    TEST_ASSERT_EQUAL_STRING("BLOCKED_BOOT_VALIDATION",
                             gatewayBeaconStageToString(sched.currentState()));
    TEST_ASSERT_EQUAL_STRING("BLOCKED_BOOT_VALIDATION", sched.lastFailureReason().c_str());

    // Radio not ready
    sched.reset();
    TEST_ASSERT_FALSE(sched.evaluatePollDecision(false, false, 100));
    TEST_ASSERT_EQUAL_STRING("RADIO_NOT_READY", gatewayBeaconStageToString(sched.currentState()));
    TEST_ASSERT_EQUAL_STRING("RADIO_NOT_READY", sched.lastFailureReason().c_str());

    // Radio ready, blocked by RadioTxPacer
    TEST_ASSERT_FALSE(sched.evaluatePollDecision(true, false, 100));
    TEST_ASSERT_EQUAL_STRING("BLOCKED_TX_PACER", gatewayBeaconStageToString(sched.currentState()));
    TEST_ASSERT_EQUAL_UINT32(1, sched.blockedPacerCount());
    TEST_ASSERT_EQUAL_STRING("BLOCKED_TX_PACER", sched.lastFailureReason().c_str());

    // Allowed at t=150, encode OK, LoRa TX fails
    TEST_ASSERT_TRUE(sched.evaluatePollDecision(true, true, 150));
    TEST_ASSERT_EQUAL_UINT32(1, sched.beginAttempt());
    sched.recordEncodeResult(true, 150);
    sched.recordTxResult(false, 155, "LORA_END_PACKET_FAILED");
    TEST_ASSERT_EQUAL_UINT32(1, sched.attemptCount());
    TEST_ASSERT_EQUAL_UINT32(1, sched.encodeOkCount());
    TEST_ASSERT_EQUAL_UINT32(0, sched.txOkCount());
    TEST_ASSERT_EQUAL_UINT32(1, sched.txFailCount());
    TEST_ASSERT_FALSE(sched.hasLastSuccess());
    TEST_ASSERT_EQUAL_STRING("LORA_TX_FAILED", gatewayBeaconStageToString(sched.lastTxResult()));
    TEST_ASSERT_EQUAL_STRING("LORA_TX_FAILED", sched.lastFailureReason().c_str());
    TEST_ASSERT_EQUAL_STRING("LORA_END_PACKET_FAILED", sched.lastRadioTxDetail().c_str());

    // Bounded retry backoff: blocked at t=400 (< 500ms after failure), due at t=660 (does NOT wait 4000ms)
    TEST_ASSERT_FALSE(sched.evaluatePollDecision(true, true, 400));
    TEST_ASSERT_EQUAL_STRING("NOT_SCHEDULED", gatewayBeaconStageToString(sched.currentState()));
    TEST_ASSERT_TRUE(sched.evaluatePollDecision(true, true, 660));
    TEST_ASSERT_EQUAL_UINT32(2, sched.beginAttempt());
    sched.recordEncodeResult(true, 660);
    sched.recordTxResult(true, 665, "OK");
    TEST_ASSERT_EQUAL_UINT32(1, sched.txOkCount());
    TEST_ASSERT_TRUE(sched.hasLastSuccess());
    TEST_ASSERT_EQUAL_UINT32(665, sched.lastSuccessMs());
    TEST_ASSERT_EQUAL_STRING("LOCAL_TX_SUCCEEDED", gatewayBeaconStageToString(sched.lastTxResult()));
    TEST_ASSERT_EQUAL_STRING("LORA_TX_FAILED", sched.lastFailureReason().c_str());

    // Next normal beacon held until +4000ms
    TEST_ASSERT_FALSE(sched.evaluatePollDecision(true, true, 2000));
    TEST_ASSERT_TRUE(sched.evaluatePollDecision(true, true, 4665));

    // Packet encode fail path
    GatewayBeaconScheduler encSched(4000, 500);
    TEST_ASSERT_TRUE(encSched.evaluatePollDecision(true, true, 100));
    TEST_ASSERT_EQUAL_UINT32(1, encSched.beginAttempt());
    encSched.recordEncodeResult(false, 102);
    TEST_ASSERT_EQUAL_UINT32(1, encSched.encodeFailCount());
    TEST_ASSERT_EQUAL_UINT32(1, encSched.txFailCount());
    TEST_ASSERT_EQUAL_STRING("PACKET_ENCODE_FAILED",
                             gatewayBeaconStageToString(encSched.lastTxResult()));
    TEST_ASSERT_EQUAL_STRING("PACKET_ENCODE_FAILED", encSched.lastFailureReason().c_str());
}

// 14. Gateway SHOW_LORA_DIAG / SHOW_CONFIG + halted loop indicator + Pole formatPoleLoraDiagLine + secret redaction.
void test_gateway_and_pole_show_lora_diag_outputs_all_required_fields() {
    // Part A: Gateway halted in boot validation still services SHOW_LORA_DIAG and reports BLOCKED_BOOT_VALIDATION
    MockHaltedPlatform plat;
    ota::OtaBootValidator val(&plat);
    val.begin(100, 1, 0x150000UL, 0);

    ota::OtaLocalHealthChecks failChecks{};
    failChecks.runningPartitionValid = true;
    failChecks.appDescReadable = true;
    failChecks.radioRequired = true;
    failChecks.radioInitialized = false;
    failChecks.fatalInitError = true;
    failChecks.fatalReason = "RADIO_INIT_FAILED";
    val.evaluate(failChecks, 200);

    GatewayBeaconScheduler sched;
    bool normalActive = false;
    GatewayLoopHooks hooks;
    struct Ctx {
        GatewayBeaconScheduler* sched;
        bool* normalActive;
        bool ranNormal = false;
    } loopCtx{&sched, &normalActive};
    hooks.ctx = &loopCtx;
    hooks.onBootHalted = [](ota::OtaBootState, const std::string&, void* p) {
        auto* c = static_cast<Ctx*>(p);
        *c->normalActive = false;
        c->sched->noteBootValidationBlocked();
    };
    hooks.runNormalServices = [](void* p) {
        auto* c = static_cast<Ctx*>(p);
        c->ranNormal = true;
    };
    TEST_ASSERT_FALSE(executeGatewayLoopIteration(val, hooks));
    TEST_ASSERT_FALSE(loopCtx.ranNormal);
    TEST_ASSERT_FALSE(normalActive);

    GatewayConfig cfg;
    cfg.gatewayId = "MSCB-GW-DIAG";
    cfg.wifiSsid = "MSCB-Lab";
    cfg.wifiPassword = "UltraSecretWifiPass";
    cfg.telegramBotToken = "999999:UltraSecretBotToken";
    cfg.telegramAdminChatId = "123456";
    cfg.meshAesKeyHex = "00112233445566778899AABBCCDDEEFF";

    ConsoleCapture cap;
    cap.snap.gatewayId = cfg.gatewayId;
    cap.snap.firmwareVersion = "5.0.0-phase5";
    cap.snap.loraReady = false;
    cap.snap.localHealthState = "HALTED_BOOT_VALIDATION";
    cap.snap.normalLoopActive = normalActive;
    cap.snap.meshPollCount = 0;
    cap.snap.radioFrequencyHz = lora::kActiveRadioConfig.frequencyHz;
    cap.snap.radioSpreadingFactor = lora::kActiveRadioConfig.spreadingFactor;
    cap.snap.radioBandwidthHz = lora::kActiveRadioConfig.signalBandwidth;
    cap.snap.radioCodingRateDenom = lora::kActiveRadioConfig.codingRateDenom;
    cap.snap.radioPreambleSymbols = lora::kActiveRadioConfig.preambleSymbols;
    cap.snap.radioCrcEnabled = lora::kActiveRadioConfig.crcEnabled;
    cap.snap.radioTxPowerDbm = lora::kActiveRadioConfig.txPowerDbm;
    cap.snap.radioSyncWord = lora::kActiveRadioConfig.syncWord;
    cap.snap.radioImplicitHeader = lora::kActiveRadioConfig.implicitHeader;
    cap.snap.pinNss = hardware::kGatewayLoraPins.nss;
    cap.snap.pinRst = hardware::kGatewayLoraPins.rst;
    cap.snap.pinDio0 = hardware::kGatewayLoraPins.dio0;
    cap.snap.pinSck = hardware::kGatewayLoraPins.sck;
    cap.snap.pinMiso = hardware::kGatewayLoraPins.miso;
    cap.snap.pinMosi = hardware::kGatewayLoraPins.mosi;
    cap.snap.beaconAttemptCount = sched.attemptCount();
    cap.snap.beaconEncodeOkCount = sched.encodeOkCount();
    cap.snap.beaconTxCount = sched.txOkCount();
    cap.snap.beaconTxFailCount = sched.txFailCount();
    cap.snap.beaconBlockedPacerCount = sched.blockedPacerCount();
    cap.snap.beaconLastSeq = sched.lastSeq();
    cap.snap.beaconSchedulerState = gatewayBeaconStageToString(sched.currentState());
    cap.snap.beaconLastTxResult = gatewayBeaconStageToString(sched.lastTxResult());
    cap.snap.beaconLastTxMs = sched.lastTxAttemptMs();
    cap.snap.meshTxCount = 0;
    cap.snap.meshRxCount = 0;
    cap.snap.packetDecodeOkCount = 0;
    cap.snap.packetDecodeFailCount = 0;
    cap.snap.lastFailureReason = sched.lastFailureReason();

    GatewaySerialConsole console;
    console.setConfig(&cfg);
    console.setOutputCallback(
        [](const std::string& line, void* ctx) {
            static_cast<ConsoleCapture*>(ctx)->lines.push_back(line);
        },
        &cap);
    console.setShowConfigDiagCallback(
        [](void* ctx) {
            auto* c = static_cast<ConsoleCapture*>(ctx);
            ++c->configDiagCbCount;
            c->lines.push_back(formatGatewayConfigLine(c->snap));
            c->lines.push_back(formatGatewayMeshDiagLine(c->snap));
            c->lines.push_back(formatGatewayLoraDiagLine(c->snap));
        },
        &cap);
    console.setShowLoraDiagCallback(
        [](void* ctx) {
            auto* c = static_cast<ConsoleCapture*>(ctx);
            ++c->loraDiagCbCount;
            c->lines.push_back(formatGatewayLoraDiagLine(c->snap));
        },
        &cap);

    const std::string cmd = "SHOW_LORA_DIAG\r\nSHOW_CONFIG\n";
    console.pollBytes(cmd.data(), cmd.size());
    TEST_ASSERT_EQUAL_UINT32(1, cap.loraDiagCbCount);
    TEST_ASSERT_EQUAL_UINT32(1, cap.configDiagCbCount);

    const std::string gwOut = cap.joined();
    TEST_ASSERT_TRUE(gwOut.find("cmd=SHOW_LORA_DIAG") != std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("[GatewayLoraDiag]") != std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("gateway_lora_ready=NO") != std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("gateway_boot_state=HALTED_BOOT_VALIDATION") != std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("gateway_normal_loop_active=NO") != std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("gateway_mesh_poll_count=0") != std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("gateway_pins=NSS:10,RST:14,DIO0:2,SCK:12,MISO:13,MOSI:11") != std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("gateway_radio_frequency_hz=433000000") != std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("gateway_radio_sf=7") != std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("gateway_radio_bw_hz=125000") != std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("gateway_radio_sync_word=0x12") != std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("beacon_attempt_count=0") != std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("beacon_encode_ok=0") != std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("beacon_tx_ok=0") != std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("beacon_tx_fail=0") != std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("beacon_last_seq=0") != std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("beacon_last_tx_result=BLOCKED_BOOT_VALIDATION") != std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("beacon_last_tx_ms=0") != std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("mesh_tx_count=0") != std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("mesh_rx_count=0") != std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("packet_decode_ok=0") != std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("packet_decode_fail=0") != std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("last_failure_reason=BLOCKED_BOOT_VALIDATION") != std::string::npos);
    // Secrets redacted everywhere
    TEST_ASSERT_TRUE(gwOut.find("UltraSecretWifiPass") == std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("UltraSecretBotToken") == std::string::npos);
    TEST_ASSERT_TRUE(gwOut.find("00112233445566778899AABBCCDDEEFF") == std::string::npos);

    // Part B: Pole SHOW_LORA_DIAG formatter includes all required Pole fields
    constexpr uint64_t kPoleId = 0x84C394F57630ULL;
    pole::PoleMeshNode poleNode(kPoleId);
    uint8_t wire[mesh::kMaxPacketBytes]{};
    size_t wireLen = 0;
    TEST_ASSERT_TRUE(buildWireGatewayBeacon(
        7, 50, mesh::kGatewayNodeId, mesh::kBroadcastNodeId, wire, sizeof(wire), wireLen));
    TEST_ASSERT_TRUE(poleNode.ingestRawFrame(wire, wireLen, -61, 9.5f, 3000));
    poleNode.tick(3100);

    pole::PoleLoraDiagContext pCtx;
    pCtx.loraInitialized   = true;
    pCtx.pinNss            = pole::kConfigurablePoleLoraPins.nss;
    pCtx.pinRst            = pole::kConfigurablePoleLoraPins.rst;
    pCtx.pinDio0           = pole::kConfigurablePoleLoraPins.dio0;
    pCtx.pinSck            = pole::kConfigurablePoleLoraPins.sck;
    pCtx.pinMiso           = pole::kConfigurablePoleLoraPins.miso;
    pCtx.pinMosi           = pole::kConfigurablePoleLoraPins.mosi;
    pCtx.frequencyHz       = lora::kActiveRadioConfig.frequencyHz;
    pCtx.spreadingFactor   = lora::kActiveRadioConfig.spreadingFactor;
    pCtx.signalBandwidthHz = lora::kActiveRadioConfig.signalBandwidth;
    pCtx.codingRateDenom   = lora::kActiveRadioConfig.codingRateDenom;
    pCtx.preambleSymbols   = lora::kActiveRadioConfig.preambleSymbols;
    pCtx.crcEnabled        = lora::kActiveRadioConfig.crcEnabled;
    pCtx.txPowerDbm        = lora::kActiveRadioConfig.txPowerDbm;
    pCtx.syncWord          = lora::kActiveRadioConfig.syncWord;
    pCtx.implicitHeader    = lora::kActiveRadioConfig.implicitHeader;
    pCtx.nowMs             = 3500;

    const std::string poleDiag = pole::formatPoleLoraDiagLine(poleNode, pCtx);
    TEST_ASSERT_TRUE(poleDiag.find("[PoleLoraDiag]") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("pole_id=84C394F57630") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("lora_init=READY") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("pole_pins=NSS:5,RST:14,DIO0:2,SCK:18,MISO:19,MOSI:23") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("freq_hz=433000000 sf=7 bw_hz=125000 cr=4/5 preamble=8 crc=ON tx_dbm=20 sync_word=0x12 header=EXPLICIT") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("raw_rx_packet_count=1") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("packet_decode_ok=1") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("packet_decode_fail=0") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("decoded_gateway_beacon_count=1") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("gateway_beacon_valid_count=1") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("gateway_beacon_reject_origin=0") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("gateway_beacon_reject_next_hop=0") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("gateway_beacon_payload_decode_fail=0") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("gateway_beacon_rx_count=1") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("last_rx_rssi=-61") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("last_rx_snr=9.50") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("last_decoded_msg_type=GATEWAY_BEACON") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("last_rx_ms=3000") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("parent=GATEWAY") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("backup_parent=NONE") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("parent_rssi=-61") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("parent_snr=9.50") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("parent_age_ms=500") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("parent_timeout_status=ACTIVE") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("discovery_queued_count=1") != std::string::npos);
    TEST_ASSERT_TRUE(poleDiag.find("route_assign_rx_count=0") != std::string::npos);
}

int main(int argc, char** argv) {
    UNITY_BEGIN();
    RUN_TEST(test_locked_shared_rf_config_unchanged);
    RUN_TEST(test_locked_gateway_pins_and_legacy_rejection);
    RUN_TEST(test_locked_pole_pins_and_relay_polarity_guard);
    RUN_TEST(test_pole_raw_ingest_accepts_broadcast_and_unicast_gateway_beacon);
    RUN_TEST(test_pole_corrupted_and_truncated_raw_rx_frames_counted_and_rejected);
    RUN_TEST(test_pole_gateway_beacon_filters_reject_origin_nexthop_and_bad_payload);
    RUN_TEST(test_pole_parent_selection_discovery_age_and_timeout_status);
    RUN_TEST(test_gateway_beacon_scheduler_failures_pacer_and_fast_retry);
    RUN_TEST(test_gateway_and_pole_show_lora_diag_outputs_all_required_fields);
    return UNITY_END();
}
