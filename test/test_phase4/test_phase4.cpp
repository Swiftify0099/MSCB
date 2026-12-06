#include <unity.h>

#include <cmath>
#include <string>
#include <vector>

#include "mesh_protocol.h"
#include "offline_monitor.h"
#include "pole_mesh_node.h"
#include "pole_registry.h"
#include "pole_scheduler.h"
#include "telegram_router.h"
#include "zmpt_sensor.h"

using namespace mscb;

void setUp() {}
void tearDown() {}

namespace {
constexpr char kAesKeyHex[] = "00112233445566778899AABBCCDDEEFF";
constexpr double kPi = 3.14159265358979323846;
} // namespace

void test_zmpt101b_calibration_disconnection_and_rms_accuracy() {
    // 1. Uncalibrated sensor MUST NOT fabricate 230V
    pole::ZmptVoltageSensor uncal(34, false, 0.0f, 3.3f);
    TEST_ASSERT_TRUE(uncal.begin());
    uint16_t midRail[80];
    for (size_t i = 0; i < 80; ++i) {
        midRail[i] = static_cast<uint16_t>(2048 + std::lround(400.0 * std::sin(2.0 * kPi * i / 40.0)));
    }
    const auto rUncal = uncal.processRawSamples(midRail, 80, 1000);
    TEST_ASSERT_FALSE(rUncal.valid);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::VoltageSensorStatus::UNCALIBRATED),
                            static_cast<uint8_t>(rUncal.status));
    TEST_ASSERT_EQUAL_UINT16(0, rUncal.voltageDeciV);

    // 2. Disconnected/shorted sensor (mean near 0 or 4095) flagged DISCONNECTED
    pole::ZmptVoltageSensor sensor(34, true, 500.0f, 3.3f);
    uint16_t shorted[80];
    for (size_t i = 0; i < 80; ++i) shorted[i] = 10;
    const auto rDisc = sensor.processRawSamples(shorted, 80, 2000);
    TEST_ASSERT_FALSE(rDisc.valid);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::VoltageSensorStatus::DISCONNECTED),
                            static_cast<uint8_t>(rDisc.status));

    // 3. Invalid ADC pin rejected
    pole::ZmptVoltageSensor badPin(28, true, 500.0f, 3.3f);
    TEST_ASSERT_FALSE(badPin.begin());

    // 4. Valid calibrated sine wave: Vadc_rms = 0.460V -> * 500.0 = 230.0 V
    const double targetAdcVrms = 0.460;
    const double peakCounts = targetAdcVrms * std::sqrt(2.0) * (4095.0 / 3.3);
    uint16_t sine230[80];
    for (size_t i = 0; i < 80; ++i) {
        sine230[i] = static_cast<uint16_t>(2048 + std::lround(peakCounts * std::sin(2.0 * kPi * i / 40.0)));
    }
    const auto rValid = sensor.processRawSamples(sine230, 80, 3000);
    TEST_ASSERT_TRUE(rValid.valid);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::VoltageSensorStatus::VALID),
                            static_cast<uint8_t>(rValid.status));
    TEST_ASSERT_INT_WITHIN(15, 2300, rValid.voltageDeciV); // ~230.0 V +/- 1.5V quantization
    TEST_ASSERT_TRUE(sensor.hasLastValid());
}

void test_offline_detection_single_alerts_and_parent_recovery_grace() {
    PoleRegistry reg;
    std::string err;

    auto addActive = [&](uint64_t id, const std::string& name, uint64_t parentId) {
        mesh::DiscoveryReportPayload rpt{};
        rpt.poleId = id; rpt.selectedParentId = parentId;
        rpt.hopCount = (parentId == mesh::kGatewayNodeId) ? 1 : 2;
        rpt.parentLinkScore = 88;
        reg.onDiscoveryReport(rpt, 1000);
        TEST_ASSERT_TRUE(reg.registerPendingPole(id, name, "Road", parentId, 100, err));
    };

    const uint64_t p1 = 0x111100000001ULL;
    const uint64_t p1b = 0x1B1B00000002ULL;
    const uint64_t c1 = 0xCCCC00000003ULL;
    addActive(p1, "Parent-1", mesh::kGatewayNodeId);
    addActive(p1b, "Backup-1B", mesh::kGatewayNodeId);
    addActive(c1, "Child-1", p1);

    OfflineMonitorConfig cfg;
    cfg.heartbeatTimeoutMs   = 50000;
    cfg.routeRecoveryGraceMs = 20000;
    OfflineMonitor monitor(cfg);

    // Initial heartbeats with valid voltage 228.5V on Child-1
    auto sendHb = [&](uint64_t id, uint64_t parent, uint16_t dV, uint32_t nowMs, uint32_t epoch) {
        mesh::HeartbeatPayload hb{};
        hb.poleId = id; hb.parentId = parent; hb.hopCount = (parent == mesh::kGatewayNodeId) ? 1 : 2;
        hb.parentRssi = -70; hb.parentSnrX4 = 32; hb.linkScore = 88;
        hb.relayState = 1;
        hb.voltageStatus = static_cast<uint8_t>(mesh::VoltageSensorStatus::VALID);
        hb.voltageDeciV = dV;
        hb.lastValidVoltAgeSec = 1;
        reg.updateHeartbeatTelemetry(hb, nowMs, epoch);
        HealthAlertEvent rec;
        return monitor.onPoleCommunication(reg, id, nowMs, epoch, rec);
    };

    TEST_ASSERT_FALSE(sendHb(p1, mesh::kGatewayNodeId, 2310, 10000, 1750000010));
    TEST_ASSERT_FALSE(sendHb(p1b, mesh::kGatewayNodeId, 2305, 40000, 1750000040));
    TEST_ASSERT_FALSE(sendHb(c1, p1, 2285, 11000, 1750000011));

    // At t=60500ms: P1 timed out (60500-10000 >= 50000), C1 is only 49500ms silent AND gets recovery grace!
    auto alerts = monitor.evaluate(reg, 60500, 1750000060);
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(alerts.size()));
    TEST_ASSERT_EQUAL_UINT64(p1, alerts[0].poleId);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(HealthAlertType::POLE_OFFLINE),
                            static_cast<uint8_t>(alerts[0].type));

    // At t=65000ms: C1 would have timed out without route-recovery grace, but grace prevents false Offline!
    // P1 does NOT emit duplicate Offline alert.
    alerts = monitor.evaluate(reg, 65000, 1750000065);
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(alerts.size()));

    // C1 recovers via Backup-1B at t=68000ms -> ZERO false Offline alert was ever generated for C1!
    TEST_ASSERT_FALSE(sendHb(c1, p1b, 2290, 68000, 1750000068));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(PoleOnlineState::ONLINE),
                            static_cast<uint8_t>(reg.find(c1)->onlineState));
    TEST_ASSERT_EQUAL_UINT64(p1b, reg.find(c1)->parentId);

    // Confirm P1 Offline cleared live voltage while preserving Last Known Voltage 231.0V
    const PoleRecord* p1Rec = reg.find(p1);
    TEST_ASSERT_FALSE(p1Rec->currentVoltageValid);
    TEST_ASSERT_TRUE(p1Rec->lastKnownVoltageValid);
    TEST_ASSERT_EQUAL_UINT16(2310, p1Rec->lastKnownVoltageDeciV);

    // P1 comes back online -> emits exactly ONE Recovery alert
    HealthAlertEvent recEv;
    mesh::HeartbeatPayload p1Hb{};
    p1Hb.poleId = p1; p1Hb.parentId = mesh::kGatewayNodeId; p1Hb.hopCount = 1;
    p1Hb.linkScore = 90; p1Hb.voltageStatus = 0; p1Hb.voltageDeciV = 2300;
    reg.updateHeartbeatTelemetry(p1Hb, 80000, 1750000080);
    TEST_ASSERT_TRUE(monitor.onPoleCommunication(reg, p1, 80000, 1750000080, recEv));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(HealthAlertType::POLE_RECOVERED),
                            static_cast<uint8_t>(recEv.type));

    // Subsequent heartbeat does NOT emit duplicate Recovery alert
    TEST_ASSERT_FALSE(monitor.onPoleCommunication(reg, p1, 95000, 1750000095, recEv));

    // Telegram monitoring display separates Live Voltage vs Last Known Voltage honestly
    TelegramRouter router;
    RouterInputContext ctx;
    ctx.authorizedAdminChatId = "10001";
    ctx.poles = reg.all();
    ctx.currentMillis = 80500;
    const auto view = router.handleIncoming("10001", "av:CCCC00000003", true, ctx);
    TEST_ASSERT_TRUE(view.replyText.find("229.0 V (Live)") != std::string::npos);
    TEST_ASSERT_TRUE(view.replyText.find("229.0 V (Last Known)") != std::string::npos);
}

void test_individual_schedule_time_sync_and_power_restart_recovery() {
    // Overnight schedule: 18:30 ON -> 06:00 OFF (IST +19800s)
    PoleSchedule s;
    std::string err;
    TEST_ASSERT_TRUE(parseScheduleText("18:30 06:00", s, err));
    TEST_ASSERT_TRUE(isScheduleWindowOn(s, 18, 30));
    TEST_ASSERT_TRUE(isScheduleWindowOn(s, 23, 59));
    TEST_ASSERT_TRUE(isScheduleWindowOn(s, 5, 59));
    TEST_ASSERT_FALSE(isScheduleWindowOn(s, 6, 0));
    TEST_ASSERT_FALSE(isScheduleWindowOn(s, 12, 0));

    // Independent per-Pole schedules & power-restart recovery on PoleMeshNode
    const uint64_t poleId = 0x444400000001ULL;
    security::MemoryNonceStore poleNonce, gwNonce;
    pole::PoleMeshNode initialPole(poleId);
    initialPole.setNonceStore(&poleNonce);
    TEST_ASSERT_TRUE(initialPole.provisionNewMeshKeyHex(kAesKeyHex, 1));

    pole::PoleMeshNode rebootedPole(poleId);
    rebootedPole.setNonceStore(&poleNonce);
    TEST_ASSERT_TRUE(rebootedPole.setSecurityKeyHex(kAesKeyHex, 2));
    rebootedPole.relay().setConfig(26, pole::RelayPolarity::ACTIVE_HIGH);
    TEST_ASSERT_TRUE(rebootedPole.relay().begin());

    // Simulate power restoration with persisted: ACTIVE, lastSeq=5, desiredRelayOn=1 (ON), schedule 18:30-06:00
    s.scheduleSeq = 3;
    rebootedPole.restorePersistedState(mesh::RegStateWire::ACTIVE, 5, 1, s);

    // 1. Previous desired ON state immediately restored on reboot
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::ON),
                            static_cast<uint8_t>(rebootedPole.relay().currentState()));
    // 2. Local time is INVALID after reboot (never fakes RTC!)
    TEST_ASSERT_FALSE(rebootedPole.isTimeValid());

    // Attach to Gateway beacon so node can request time sync & accept responses
    mesh::MeshPacket gwB{};
    gwB.msgType = mesh::MeshMsgType::GATEWAY_BEACON;
    gwB.originId = mesh::kGatewayNodeId; gwB.prevHopId = mesh::kGatewayNodeId; gwB.packetId = 1;
    mesh::GatewayBeaconPayload gbp{1};
    mesh::encodeGatewayBeacon(gbp, gwB.payload, sizeof(gwB.payload), gwB.payloadLen);
    rebootedPole.onReceivePacket(gwB, -68, 8.0f, 1000);
    rebootedPole.tick(1000);

    bool sawTimeReq = false;
    mesh::MeshPacket tx;
    while (rebootedPole.popTxPacket(tx)) {
        if (tx.msgType == mesh::MeshMsgType::TIME_SYNC_REQ) {
            sawTimeReq = true;
        }
    }
    TEST_ASSERT_TRUE(sawTimeReq);

    // 3. Outdated/superseded command (SEQ=4 <= 5) MUST be rejected after reboot
    security::SecureMeshCodec gwCodec;
    gwCodec.setNonceStore(&gwNonce);
    TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kAesKeyHex, mesh::kGatewayNodeId));
    uint8_t sealed[64];
    uint8_t sealedLen = 0;
    security::RelayCommandPlain staleCmd{poleId, 90, 4, 0, 0}; // OFF with stale SEQ=4
    TEST_ASSERT_TRUE(gwCodec.sealRelayCommand(staleCmd, mesh::kGatewayNodeId, poleId, sealed, sizeof(sealed), sealedLen));
    mesh::MeshPacket stalePkt;
    stalePkt.msgType = mesh::MeshMsgType::RELAY_CMD;
    stalePkt.originId = mesh::kGatewayNodeId;
    stalePkt.finalDestId = poleId;
    stalePkt.prevHopId = mesh::kGatewayNodeId;
    stalePkt.nextHopId = poleId;
    stalePkt.packetId = 50;
    TEST_ASSERT_TRUE(mesh::wrapRouteEnvelope({poleId}, sealed, sealedLen, stalePkt.payload, sizeof(stalePkt.payload), stalePkt.payloadLen));
    rebootedPole.onReceivePacket(stalePkt, -68, 8.0f, 1100);
    TEST_ASSERT_EQUAL_UINT32(1, rebootedPole.staleSeqRejectCount());
    // Relay stays ON!
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::ON),
                            static_cast<uint8_t>(rebootedPole.relay().currentState()));

    // 4. Invalid Gateway TimeSyncResp (timeValid=0) rejected; valid TimeSyncResp at 12:00 UTC+0 (07:00-ish or 12:00 daytime) updates time & executes OFF window!
    // Pick Unix epoch 1735689600 (2025-01-01 00:00:00 UTC) + 12*3600 = 12:00 UTC (tzOffset=0) -> outside 18:30-06:00 -> turns OFF!
    mesh::TimeSyncRespPayload badResp{1, 100, 0, 0};
    uint8_t tInner[16];
    uint8_t tLen = 0;
    mesh::encodeTimeSyncResp(badResp, tInner, sizeof(tInner), tLen);
    mesh::MeshPacket tPkt;
    tPkt.msgType = mesh::MeshMsgType::TIME_SYNC_RESP;
    tPkt.originId = mesh::kGatewayNodeId; tPkt.finalDestId = poleId;
    tPkt.prevHopId = mesh::kGatewayNodeId; tPkt.nextHopId = poleId; tPkt.packetId = 51;
    mesh::wrapRouteEnvelope({poleId}, tInner, tLen, tPkt.payload, sizeof(tPkt.payload), tPkt.payloadLen);
    rebootedPole.onReceivePacket(tPkt, -68, 8.0f, 1200);
    TEST_ASSERT_FALSE(rebootedPole.isTimeValid());

    mesh::TimeSyncRespPayload goodResp{1, 1735689600UL + 12UL * 3600UL, 0, 1};
    mesh::encodeTimeSyncResp(goodResp, tInner, sizeof(tInner), tLen);
    tPkt.packetId = 52;
    mesh::wrapRouteEnvelope({poleId}, tInner, tLen, tPkt.payload, sizeof(tPkt.payload), tPkt.payloadLen);
    rebootedPole.onReceivePacket(tPkt, -68, 8.0f, 1300);
    TEST_ASSERT_TRUE(rebootedPole.isTimeValid());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::OFF),
                            static_cast<uint8_t>(rebootedPole.relay().currentState()));
}

void test_parent_child_heartbeat_forwarding_and_loss() {
    pole::PoleMeshConfig cfg;
    cfg.heartbeatIntervalMs   = 5000;
    cfg.childOfflineTimeoutMs = 15000;

    const uint64_t parentId = 0xAAAA00000001ULL;
    const uint64_t childId  = 0xCCCC00000002ULL;
    pole::PoleMeshNode parent(parentId, cfg);
    pole::PoleMeshNode child(childId, cfg);
    parent.setPersistedRegState(mesh::RegStateWire::ACTIVE);
    child.setPersistedRegState(mesh::RegStateWire::ACTIVE);

    // Attach Parent -> Gateway, Child -> Parent
    mesh::MeshPacket gwB{};
    gwB.msgType = mesh::MeshMsgType::GATEWAY_BEACON;
    gwB.originId = mesh::kGatewayNodeId; gwB.prevHopId = mesh::kGatewayNodeId; gwB.packetId = 1;
    mesh::GatewayBeaconPayload gbp{1};
    mesh::encodeGatewayBeacon(gbp, gwB.payload, sizeof(gwB.payload), gwB.payloadLen);
    parent.onReceivePacket(gwB, -65, 9.0f, 1000);
    parent.tick(1000);

    mesh::MeshPacket tx;
    while (parent.popTxPacket(tx)) {
        if (tx.msgType == mesh::MeshMsgType::POLE_BEACON) {
            child.onReceivePacket(tx, -67, 8.0f, 1000);
        }
    }

    // Child emits HEARTBEAT -> Parent forwards HEARTBEAT upstream to Gateway
    child.tick(6000);
    bool forwardedHb = false;
    while (child.popTxPacket(tx)) {
        parent.onReceivePacket(tx, -67, 8.0f, 6000);
    }
    while (parent.popTxPacket(tx)) {
        if (tx.msgType == mesh::MeshMsgType::HEARTBEAT &&
            tx.originId == childId &&
            tx.nextHopId == mesh::kGatewayNodeId) {
            forwardedHb = true;
        }
    }
    TEST_ASSERT_TRUE(forwardedHb);

    // Child goes silent -> at t=22000ms Parent detects missing child heartbeat and sends CHILD_STATUS
    parent.onReceivePacket(gwB, -65, 9.0f, 20000);
    parent.tick(22000);
    bool childLostReported = false;
    while (parent.popTxPacket(tx)) {
        if (tx.msgType == mesh::MeshMsgType::CHILD_STATUS) {
            mesh::ChildStatusPayload cs;
            TEST_ASSERT_TRUE(mesh::decodeChildStatus(tx.payload, tx.payloadLen, cs));
            if (cs.childPoleId == childId &&
                cs.parentPoleId == parentId &&
                cs.eventCode == static_cast<uint8_t>(mesh::ChildEventCode::HEARTBEAT_LOST)) {
                childLostReported = true;
            }
        }
    }
    TEST_ASSERT_TRUE(childLostReported);
}

int main(int argc, char** argv) {
    UNITY_BEGIN();
    RUN_TEST(test_zmpt101b_calibration_disconnection_and_rms_accuracy);
    RUN_TEST(test_offline_detection_single_alerts_and_parent_recovery_grace);
    RUN_TEST(test_individual_schedule_time_sync_and_power_restart_recovery);
    RUN_TEST(test_parent_child_heartbeat_forwarding_and_loss);
    return UNITY_END();
}
