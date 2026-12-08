#include <unity.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "command_manager.h"
#include "gateway_reliability.h"
#include "mesh_protocol.h"
#include "offline_monitor.h"
#include "pole_mesh_node.h"
#include "pole_registry.h"
#include "relay_driver.h"
#include "secure_mesh.h"
#include "telegram_router.h"

using namespace mscb;

namespace {

constexpr uint64_t kPole1Id = 0x112233445566ULL;
constexpr uint64_t kPole2Id = 0xAABBCCDDEEFFULL;
constexpr uint32_t kEpochSec = 1710000000UL;
const char* kMeshKeyHex = "00112233445566778899AABBCCDDEEFF";
const char* kWrongKeyHex = "FFEEDDCCBBAA99887766554433221100";

RouterInputContext makeBaseRouterCtx(const PoleRegistry& reg, uint32_t nowMs = 50000) {
    RouterInputContext ctx;
    ctx.authorizedAdminChatId = "10001";
    ctx.wifiConnected = true;
    ctx.currentSsid = "MSCB_GW";
    ctx.currentIp = "192.168.1.50";
    ctx.currentRssi = -55;
    ctx.loraSummary = "READY";
    ctx.meshSecurityReady = true;
    ctx.bootSessionId = "BOOT-TEST";
    ctx.currentMillis = nowMs;
    ctx.gatewayTimeValid = true;
    ctx.gatewayUnixEpochSec = kEpochSec;
    ctx.poles = reg.all();
    return ctx;
}

mesh::MeshPacket makeSignedRelayAckPkt(security::SecureMeshCodec& poleCodec,
                                       uint64_t originId,
                                       uint64_t poleId,
                                       uint32_t commandId,
                                       uint32_t seq,
                                       security::AckExecStatus execSt,
                                       security::RelayOutputState relayState,
                                       uint8_t gpioReadback,
                                       uint32_t lastExecSeq) {
    security::RelayAckPlain plain{};
    plain.poleId = poleId;
    plain.commandId = commandId;
    plain.seq = seq;
    plain.execStatus = static_cast<uint8_t>(execSt);
    plain.actualRelayState = static_cast<uint8_t>(relayState);
    plain.gpioReadback = gpioReadback;
    plain.hopCount = 1;
    plain.lastExecSeq = lastExecSeq;

    mesh::MeshPacket pkt{};
    pkt.msgType = mesh::MeshMsgType::RELAY_ACK;
    pkt.originId = originId;
    pkt.finalDestId = mesh::kGatewayNodeId;
    pkt.prevHopId = originId;
    pkt.nextHopId = mesh::kGatewayNodeId;
    pkt.packetId = commandId + 500;
    pkt.hopCount = 1;
    pkt.maxHops = mesh::kMaxMeshHops;
    TEST_ASSERT_TRUE(poleCodec.sealRelayAck(plain, originId, mesh::kGatewayNodeId, pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
    return pkt;
}

class MockAtomicFsBackend : public IAtomicFsBackend {
public:
    bool allowTempWrite = true;
    bool allowRenameToPrimary = true;
    std::string primaryData;
    std::string tempData;
    std::string backupData;

    bool exists(const char* path) const override {
        const std::string p(path);
        if (p == "/reg.json") return !primaryData.empty();
        if (p == "/reg.tmp") return !tempData.empty();
        if (p == "/reg.bak") return !backupData.empty();
        return false;
    }
    bool readAll(const char* path, std::string& outData) const override {
        const std::string p(path);
        if (p == "/reg.json" && !primaryData.empty()) { outData = primaryData; return true; }
        if (p == "/reg.tmp" && !tempData.empty()) { outData = tempData; return true; }
        if (p == "/reg.bak" && !backupData.empty()) { outData = backupData; return true; }
        return false;
    }
    bool writeAll(const char* path, const std::string& data) override {
        const std::string p(path);
        if (p == "/reg.tmp") {
            if (!allowTempWrite) return false;
            tempData = data;
            return true;
        }
        if (p == "/reg.json") { primaryData = data; return true; }
        if (p == "/reg.bak") { backupData = data; return true; }
        return false;
    }
    bool renameFile(const char* fromPath, const char* toPath) override {
        const std::string f(fromPath), t(toPath);
        if (f == "/reg.json" && t == "/reg.bak") {
            backupData = primaryData;
            primaryData.clear();
            return true;
        }
        if (f == "/reg.tmp" && t == "/reg.json") {
            if (!allowRenameToPrimary) return false;
            primaryData = tempData;
            tempData.clear();
            return true;
        }
        if (f == "/reg.bak" && t == "/reg.json") {
            primaryData = backupData;
            backupData.clear();
            return true;
        }
        return false;
    }
    bool removeFile(const char* path) override {
        const std::string p(path);
        if (p == "/reg.tmp") { tempData.clear(); return true; }
        if (p == "/reg.bak") { backupData.clear(); return true; }
        if (p == "/reg.json") { primaryData.clear(); return true; }
        return false;
    }
};

} // namespace

void setUp() {}
void tearDown() {}

// ============================================================================
// Phase 2 Tests — Relay ACK Correctness (GPIO26 ACTIVE_HIGH & Security)
// ============================================================================
void test_relay_ack_active_high_matrix_and_security_guards() {
    security::MemoryNonceStore gwNonce, poleNonce, rogueNonce;
    security::SecureMeshCodec gwCodec, poleCodec, rogueCodec;
    gwCodec.setNonceStore(&gwNonce);
    poleCodec.setNonceStore(&poleNonce);
    rogueCodec.setNonceStore(&rogueNonce);
    TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kMeshKeyHex, mesh::kGatewayNodeId));
    TEST_ASSERT_TRUE(poleCodec.provisionNewKeyHex(kMeshKeyHex, kPole1Id));
    TEST_ASSERT_TRUE(rogueCodec.provisionNewKeyHex(kWrongKeyHex, kPole1Id));

    CommandManager mgr;

    // Helper lambda to enqueue & mark sent
    auto dispatchCmd = [&](uint8_t action, uint32_t nowMs) -> PoleCommandRecord {
        const auto enq = mgr.enqueueTargets({{kPole1Id, "Chandoli vasaht"}}, action, CommandScope::INDIVIDUAL, nowMs);
        TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(enq.queuedCount));
        PoleCommandRecord rec{};
        TEST_ASSERT_TRUE(mgr.popNextReadyToSend(rec, nowMs + 10));
        TEST_ASSERT_TRUE(mgr.markSent(rec.commandId, nowMs + 10, 1, 3000));
        return rec;
    };

    // 1. ON + HIGH -> CONFIRMED_ON
    {
        const PoleCommandRecord rec = dispatchCmd(1, 1000);
        // Queued / local TX alone never confirms!
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::SENT_AWAITING_ACK),
                                static_cast<uint8_t>(mgr.findByCommandId(rec.commandId)->status));
        const auto pkt = makeSignedRelayAckPkt(
            poleCodec, kPole1Id, kPole1Id, rec.commandId, rec.seq,
            security::AckExecStatus::OK, security::RelayOutputState::ON, 1, rec.seq);
        security::RelayAckPlain opened{};
        TEST_ASSERT_TRUE(gwCodec.openRelayAck(pkt.payload, pkt.payloadLen, pkt.originId, pkt.finalDestId, opened));
        PoleCommandRecord updated{};
        AckMatchOutcome outcome{};
        TEST_ASSERT_TRUE(mgr.onAckReceived(opened, 1100, updated, outcome));
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(AckMatchOutcome::MATCHED), static_cast<uint8_t>(outcome));
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::CONFIRMED_ON), static_cast<uint8_t>(updated.status));
        TEST_ASSERT_EQUAL_UINT8(1, updated.gpioReadback);

        // Duplicate ACK must NOT succeed again or emit second confirmation
        TEST_ASSERT_FALSE(mgr.onAckReceived(opened, 1120, updated, outcome));
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(AckMatchOutcome::REJECTED_ALREADY_COMPLETED),
                                static_cast<uint8_t>(outcome));
    }

    // 2. ON + LOW (even if execStatus erroneously OK & relayState ON) -> FAILED!
    {
        const PoleCommandRecord rec = dispatchCmd(1, 2000);
        const auto pkt = makeSignedRelayAckPkt(
            poleCodec, kPole1Id, kPole1Id, rec.commandId, rec.seq,
            security::AckExecStatus::OK, security::RelayOutputState::ON, 0, rec.seq);
        security::RelayAckPlain opened{};
        TEST_ASSERT_TRUE(gwCodec.openRelayAck(pkt.payload, pkt.payloadLen, pkt.originId, pkt.finalDestId, opened));
        PoleCommandRecord updated{};
        AckMatchOutcome outcome{};
        TEST_ASSERT_TRUE(mgr.onAckReceived(opened, 2100, updated, outcome));
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::FAILED), static_cast<uint8_t>(updated.status));
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::UNKNOWN),
                                static_cast<uint8_t>(updated.confirmedRelay));
    }

    // 3. OFF + LOW -> CONFIRMED_OFF
    {
        const PoleCommandRecord rec = dispatchCmd(0, 3000);
        const auto pkt = makeSignedRelayAckPkt(
            poleCodec, kPole1Id, kPole1Id, rec.commandId, rec.seq,
            security::AckExecStatus::OK, security::RelayOutputState::OFF, 0, rec.seq);
        security::RelayAckPlain opened{};
        TEST_ASSERT_TRUE(gwCodec.openRelayAck(pkt.payload, pkt.payloadLen, pkt.originId, pkt.finalDestId, opened));
        PoleCommandRecord updated{};
        AckMatchOutcome outcome{};
        TEST_ASSERT_TRUE(mgr.onAckReceived(opened, 3100, updated, outcome));
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::CONFIRMED_OFF), static_cast<uint8_t>(updated.status));
        TEST_ASSERT_EQUAL_UINT8(0, updated.gpioReadback);
    }

    // 4. OFF + HIGH -> FAILED!
    {
        const PoleCommandRecord rec = dispatchCmd(0, 4000);
        const auto pkt = makeSignedRelayAckPkt(
            poleCodec, kPole1Id, kPole1Id, rec.commandId, rec.seq,
            security::AckExecStatus::OK, security::RelayOutputState::OFF, 1, rec.seq);
        security::RelayAckPlain opened{};
        TEST_ASSERT_TRUE(gwCodec.openRelayAck(pkt.payload, pkt.payloadLen, pkt.originId, pkt.finalDestId, opened));
        PoleCommandRecord updated{};
        AckMatchOutcome outcome{};
        TEST_ASSERT_TRUE(mgr.onAckReceived(opened, 4100, updated, outcome));
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::FAILED), static_cast<uint8_t>(updated.status));
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::UNKNOWN),
                                static_cast<uint8_t>(updated.confirmedRelay));
    }

    // 5. Invalid authentication, wrong Pole ID, wrong Command ID, wrong SEQ, stale ACK
    {
        const PoleCommandRecord rec = dispatchCmd(1, 5000);

        // Wrong AES key -> decryption fails
        const auto badAuthPkt = makeSignedRelayAckPkt(
            rogueCodec, kPole1Id, kPole1Id, rec.commandId, rec.seq,
            security::AckExecStatus::OK, security::RelayOutputState::ON, 1, rec.seq);
        security::RelayAckPlain badAuthAck{};
        TEST_ASSERT_FALSE(gwCodec.openRelayAck(badAuthPkt.payload, badAuthPkt.payloadLen,
                                               badAuthPkt.originId, badAuthPkt.finalDestId, badAuthAck));

        // Wrong Pole ID
        PoleCommandRecord updated{};
        AckMatchOutcome outcome{};
        security::RelayAckPlain wrongPole{kPole2Id, rec.commandId, rec.seq, 0, 1, 1, 1, rec.seq};
        TEST_ASSERT_FALSE(mgr.onAckReceived(wrongPole, 5100, updated, outcome));
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(AckMatchOutcome::POLE_ID_MISMATCH),
                                static_cast<uint8_t>(outcome));

        // Wrong Command ID
        security::RelayAckPlain wrongCmd{kPole1Id, rec.commandId + 99, rec.seq, 0, 1, 1, 1, rec.seq};
        TEST_ASSERT_FALSE(mgr.onAckReceived(wrongCmd, 5110, updated, outcome));
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(AckMatchOutcome::UNKNOWN_COMMAND_ID),
                                static_cast<uint8_t>(outcome));

        // Wrong SEQ
        security::RelayAckPlain wrongSeq{kPole1Id, rec.commandId, rec.seq - 1, 0, 1, 1, 1, rec.seq};
        TEST_ASSERT_FALSE(mgr.onAckReceived(wrongSeq, 5120, updated, outcome));
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(AckMatchOutcome::SEQ_MISMATCH),
                                static_cast<uint8_t>(outcome));

        // Original command still awaiting ACK cleanly
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::SENT_AWAITING_ACK),
                                static_cast<uint8_t>(mgr.findByCommandId(rec.commandId)->status));

        // Stale rejection ACK never confirms success
        security::RelayAckPlain staleNack{kPole1Id, rec.commandId, rec.seq,
                                          static_cast<uint8_t>(security::AckExecStatus::REJECTED_STALE_SEQ),
                                          static_cast<uint8_t>(security::RelayOutputState::OFF), 0, 1, rec.seq + 5};
        TEST_ASSERT_TRUE(mgr.onAckReceived(staleNack, 5130, updated, outcome));
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::FAILED), static_cast<uint8_t>(updated.status));
    }
}

// ============================================================================
// Phase 3 Tests — Fast & Clean Telegram Command Results
// ============================================================================
void test_telegram_terminal_cmd_priority_concise_format_and_dedup() {
    // 1. Exact concise formatting
    {
        MeshAdminNotice ackOn{};
        ackOn.type = MeshNoticeType::CMD_ACK_RESULT;
        ackOn.poleId = kPole1Id;
        ackOn.commandId = 1;
        ackOn.seq = 1;
        ackOn.cmdStatus = CommandStatus::CONFIRMED_ON;
        ackOn.actualRelayState = 1;
        ackOn.gpioReadback = 1;
        ackOn.requestedAction = 1;
        ackOn.execStatus = static_cast<uint8_t>(security::AckExecStatus::OK);
        TEST_ASSERT_EQUAL_STRING("Chandoli vasaht \xe2\x80\x94 ON CONFIRMED \xe2\x9c\x85",
                                 formatConciseRelayResultText("Chandoli vasaht", ackOn).c_str());

        MeshAdminNotice failLow{};
        failLow.type = MeshNoticeType::CMD_ACK_RESULT;
        failLow.poleId = kPole1Id;
        failLow.commandId = 2;
        failLow.seq = 2;
        failLow.cmdStatus = CommandStatus::FAILED;
        failLow.actualRelayState = static_cast<uint8_t>(security::RelayOutputState::UNKNOWN);
        failLow.gpioReadback = 0;
        failLow.requestedAction = 1;
        failLow.execStatus = static_cast<uint8_t>(security::AckExecStatus::GPIO_READBACK_MISMATCH);
        TEST_ASSERT_EQUAL_STRING("Chandoli vasaht \xe2\x80\x94 ON FAILED \xe2\x9d\x8c (GPIO26 readback LOW)",
                                 formatConciseRelayResultText("Chandoli vasaht", failLow).c_str());

        MeshAdminNotice ackOff{};
        ackOff.type = MeshNoticeType::CMD_ACK_RESULT;
        ackOff.poleId = kPole1Id;
        ackOff.commandId = 3;
        ackOff.seq = 3;
        ackOff.cmdStatus = CommandStatus::CONFIRMED_OFF;
        ackOff.actualRelayState = 0;
        ackOff.gpioReadback = 0;
        ackOff.requestedAction = 0;
        ackOff.execStatus = static_cast<uint8_t>(security::AckExecStatus::OK);
        TEST_ASSERT_EQUAL_STRING("Chandoli vasaht \xe2\x80\x94 OFF CONFIRMED \xe2\x9c\x85",
                                 formatConciseRelayResultText("Chandoli vasaht", ackOff).c_str());

        MeshAdminNotice toNotice{};
        toNotice.type = MeshNoticeType::CMD_TIMEOUT_RESULT;
        toNotice.poleId = kPole1Id;
        toNotice.commandId = 4;
        toNotice.seq = 4;
        toNotice.cmdStatus = CommandStatus::TIMEOUT;
        toNotice.requestedAction = 1;
        TEST_ASSERT_EQUAL_STRING("Chandoli vasaht \xe2\x80\x94 ON NOT CONFIRMED (ACK timeout)",
                                 formatConciseRelayResultText("Chandoli vasaht", toNotice).c_str());
    }

    // 2. Router ON/OFF callbacks must NOT spam Telegram with "Queueing..." replies
    {
        PoleRegistry reg;
        mesh::DiscoveryReportPayload rpt{};
        rpt.poleId = kPole1Id;
        rpt.selectedParentId = mesh::kGatewayNodeId;
        rpt.hopCount = 1;
        reg.onDiscoveryReport(rpt, 100);
        std::string err;
        TEST_ASSERT_TRUE(reg.registerPendingPole(kPole1Id, "Chandoli vasaht", "Loc", mesh::kGatewayNodeId, kEpochSec, err));
        TEST_ASSERT_TRUE(reg.confirmRouteAssign(kPole1Id, 1, 200, 1, static_cast<uint8_t>(PoleRegState::ACTIVE),
                                                mesh::kGatewayNodeId, {kPole1Id}));
        TelegramRouter router;
        const RouterInputContext ctx = makeBaseRouterCtx(reg);
        for (const char* cb : {"ao:112233445566", "af:112233445566", "bo:112233445566", "bf:112233445566", "cmd:all_on", "cmd:all_off"}) {
            const RouterOutput out = router.handleIncoming("10001", cb, true, ctx);
            TEST_ASSERT_FALSE(out.shouldReply);
            TEST_ASSERT_TRUE(out.replyText.empty());
        }
    }

    // 3. Dedicated terminal command queue beats background P2/P3, uses short retry, deduplicates, reports overflow
    TelegramDispatchController ctrl;
    for (uint32_t i = 0; i < 6; ++i) {
        MeshAdminNotice bg{};
        bg.type = MeshNoticeType::ROUTE_ASSIGN_RESULT;
        bg.poleId = kPole2Id + i;
        bg.seq = i + 1;
        bg.routeAssignStatus = RouteAssignStatus::TIMED_OUT;
        TEST_ASSERT_TRUE(ctrl.enqueueMeshNoticeChecked(bg, 1000));
    }
    MeshAdminNotice p2Alert{};
    p2Alert.type = MeshNoticeType::POLE_OFFLINE_ALERT;
    p2Alert.poleId = kPole2Id;
    TEST_ASSERT_TRUE(ctrl.enqueueMeshNoticeChecked(p2Alert, 1005));

    // Timeout notice queued first, then authoritative ACK arrives for same commandId -> upgrades cleanly!
    MeshAdminNotice toItem{};
    toItem.type = MeshNoticeType::CMD_TIMEOUT_RESULT;
    toItem.poleId = kPole1Id;
    toItem.commandId = 55;
    toItem.seq = 10;
    toItem.cmdStatus = CommandStatus::TIMEOUT;
    toItem.requestedAction = 1;
    TEST_ASSERT_TRUE(ctrl.enqueueMeshNoticeChecked(toItem, 1010));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(ctrl.terminalCmdDepth()));

    MeshAdminNotice ackItem{};
    ackItem.type = MeshNoticeType::CMD_ACK_RESULT;
    ackItem.poleId = kPole1Id;
    ackItem.commandId = 55;
    ackItem.seq = 10;
    ackItem.cmdStatus = CommandStatus::CONFIRMED_ON;
    ackItem.actualRelayState = 1;
    ackItem.gpioReadback = 1;
    ackItem.requestedAction = 1;
    TEST_ASSERT_TRUE(ctrl.enqueueMeshNoticeChecked(ackItem, 1020));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(ctrl.terminalCmdDepth())); // No duplicate!

    // Pop terminal command BEFORE P2/P3, fail once -> short retry backoff <= 2000ms (not 10s+)
    TelegramDispatchController::QueuedMeshItem popped{};
    TEST_ASSERT_TRUE(ctrl.popNextTerminalCommandResult(1025, popped));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(MeshNoticeType::CMD_ACK_RESULT),
                            static_cast<uint8_t>(popped.notice.type));
    ctrl.reportMeshNoticeOutcome(popped, false, 1050, 5);
    TEST_ASSERT_EQUAL_UINT32(1, ctrl.deliveryFailCount());
    // Short backoff check (~1000ms for attempt 1, never 10000ms)
    TEST_ASSERT_FALSE(ctrl.popNextTerminalCommandResult(1500, popped));
    TEST_ASSERT_TRUE(ctrl.popNextTerminalCommandResult(2050, popped));
    ctrl.reportMeshNoticeOutcome(popped, true, 2060, 5);
    TEST_ASSERT_EQUAL_UINT32(1, ctrl.deliveredCount());

    // Duplicate ACK for already-delivered cmdId=55 must be deduplicated cleanly
    TEST_ASSERT_TRUE(ctrl.enqueueMeshNoticeChecked(ackItem, 2100));
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(ctrl.terminalCmdDepth()));

    // Overflow of dedicated terminal queue is counted honestly
    for (size_t i = 0; i < TelegramDispatchController::kMaxTerminalCmdCapacity; ++i) {
        MeshAdminNotice item{};
        item.type = MeshNoticeType::CMD_ACK_RESULT;
        item.poleId = kPole1Id;
        item.commandId = static_cast<uint32_t>(100 + i);
        item.seq = static_cast<uint32_t>(100 + i);
        item.cmdStatus = CommandStatus::CONFIRMED_ON;
        TEST_ASSERT_TRUE(ctrl.enqueueMeshNoticeChecked(item, 3000));
    }
    MeshAdminNotice overflowItem{};
    overflowItem.type = MeshNoticeType::CMD_ACK_RESULT;
    overflowItem.poleId = kPole1Id;
    overflowItem.commandId = 9999;
    overflowItem.seq = 9999;
    TEST_ASSERT_FALSE(ctrl.enqueueMeshNoticeChecked(overflowItem, 3005));
    TEST_ASSERT_EQUAL_UINT32(1, ctrl.droppedCount());
}

// ============================================================================
// Phase 4 Tests — False Offline Alerts & Pole Heartbeat TX Separation
// ============================================================================
void test_offline_detection_verified_ack_liveness_and_heartbeat_tx_tracking() {
    // Part A: Gateway liveness & recovery via authenticated RELAY_ACK (even FAILED exec)
    PoleRegistry reg;
    mesh::DiscoveryReportPayload rpt{};
    rpt.poleId = kPole1Id;
    rpt.selectedParentId = mesh::kGatewayNodeId;
    rpt.hopCount = 1;
    rpt.parentLinkScore = 90;
    reg.onDiscoveryReport(rpt, 1000);
    std::string err;
    TEST_ASSERT_TRUE(reg.registerPendingPole(kPole1Id, "P1", "Main", mesh::kGatewayNodeId, kEpochSec, err));
    TEST_ASSERT_TRUE(reg.confirmRouteAssign(kPole1Id, 1, 1100, 1, static_cast<uint8_t>(PoleRegState::ACTIVE),
                                            mesh::kGatewayNodeId, {kPole1Id}));

    OfflineMonitorConfig offCfg{};
    TEST_ASSERT_EQUAL_UINT32(50000UL, offCfg.heartbeatTimeoutMs);
    OfflineMonitor monitor(offCfg);
    HealthAlertEvent recEv{};

    // Initial heartbeat at t=10000 keeps Pole online
    TEST_ASSERT_FALSE(monitor.onPoleCommunication(reg, kPole1Id, 10000, kEpochSec + 10, recEv));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(PoleOnlineState::ONLINE),
                            static_cast<uint8_t>(reg.find(kPole1Id)->onlineState));

    // Delayed heartbeat simulated, valid authenticated OFF command ACK arrives at t=40000
    security::MemoryNonceStore gwNonce, poleNonce;
    security::SecureMeshCodec gwCodec, poleCodec;
    gwCodec.setNonceStore(&gwNonce);
    poleCodec.setNonceStore(&poleNonce);
    TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kMeshKeyHex, mesh::kGatewayNodeId));
    TEST_ASSERT_TRUE(poleCodec.provisionNewKeyHex(kMeshKeyHex, kPole1Id));
    CommandManager cmdMgr;
    const auto enq = cmdMgr.enqueueTargets({{kPole1Id, "P1"}}, 0, CommandScope::INDIVIDUAL, 39000);
    PoleCommandRecord sentRec{};
    TEST_ASSERT_TRUE(cmdMgr.popNextReadyToSend(sentRec, 39010));
    TEST_ASSERT_TRUE(cmdMgr.markSent(sentRec.commandId, 39010, 1, 3000));
    const auto ackPkt = makeSignedRelayAckPkt(
        poleCodec, kPole1Id, kPole1Id, sentRec.commandId, sentRec.seq,
        security::AckExecStatus::OK, security::RelayOutputState::OFF, 0, sentRec.seq);
    security::RelayAckPlain openedAck{};
    TEST_ASSERT_TRUE(gwCodec.openRelayAck(ackPkt.payload, ackPkt.payloadLen, ackPkt.originId, ackPkt.finalDestId, openedAck));
    PoleCommandRecord updatedCmd{};
    AckMatchOutcome ackOutcome{};
    TEST_ASSERT_TRUE(cmdMgr.onAckReceived(openedAck, 40000, updatedCmd, ackOutcome));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::CONFIRMED_OFF), static_cast<uint8_t>(updatedCmd.status));
    TEST_ASSERT_FALSE(monitor.onPoleCommunication(reg, kPole1Id, 40000, kEpochSec + 40, recEv));

    // At t=61000 (>50s since last heartbeat at 10000, only 21s since ACK at 40000) -> NOT offline!
    TEST_ASSERT_TRUE(monitor.evaluate(reg, 61000, kEpochSec + 61).empty());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(PoleOnlineState::ONLINE),
                            static_cast<uint8_t>(reg.find(kPole1Id)->onlineState));

    // Unmatched ACK must NOT refresh liveness -> silent Pole goes OFFLINE at t=40000+50000 = 90000
    security::RelayAckPlain unmatchedAck{kPole1Id, 9999, 99, 0, 1, 1, 1, 99};
    TEST_ASSERT_FALSE(cmdMgr.onAckReceived(unmatchedAck, 85000, updatedCmd, ackOutcome));
    const auto offlineAlerts = monitor.evaluate(reg, 90000, kEpochSec + 90);
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(offlineAlerts.size()));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(PoleOnlineState::CONFIRMED_OFFLINE),
                            static_cast<uint8_t>(reg.find(kPole1Id)->onlineState));

    // Failed relay execution with valid authenticated & matched ACK STILL recovers Pole ONCE!
    const auto enqFail = cmdMgr.enqueueTargets({{kPole1Id, "P1"}}, 1, CommandScope::INDIVIDUAL, 95000);
    TEST_ASSERT_TRUE(cmdMgr.popNextReadyToSend(sentRec, 95010));
    TEST_ASSERT_TRUE(cmdMgr.markSent(sentRec.commandId, 95010, 1, 3000));
    const auto failAckPkt = makeSignedRelayAckPkt(
        poleCodec, kPole1Id, kPole1Id, sentRec.commandId, sentRec.seq,
        security::AckExecStatus::GPIO_READBACK_MISMATCH, security::RelayOutputState::UNKNOWN, 0, sentRec.seq);
    TEST_ASSERT_TRUE(gwCodec.openRelayAck(failAckPkt.payload, failAckPkt.payloadLen,
                                          failAckPkt.originId, failAckPkt.finalDestId, openedAck));
    TEST_ASSERT_TRUE(cmdMgr.onAckReceived(openedAck, 96000, updatedCmd, ackOutcome));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::FAILED), static_cast<uint8_t>(updatedCmd.status));
    TEST_ASSERT_TRUE(monitor.onPoleCommunication(reg, kPole1Id, 96000, kEpochSec + 96, recEv));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(HealthAlertType::POLE_RECOVERED), static_cast<uint8_t>(recEv.type));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(PoleOnlineState::ONLINE),
                            static_cast<uint8_t>(reg.find(kPole1Id)->onlineState));
    // Second communication must NOT emit duplicate recovery alert
    TEST_ASSERT_FALSE(monitor.onPoleCommunication(reg, kPole1Id, 97000, kEpochSec + 97, recEv));

    // Part B: Pole heartbeat enqueue vs actual radio TX completion vs TX failure + bounded retry
    pole::PoleMeshConfig poleCfg{};
    poleCfg.heartbeatIntervalMs = 15000;
    pole::PoleMeshNode pole(kPole1Id, poleCfg);
    pole.setNonceStore(&poleNonce);
    TEST_ASSERT_TRUE(pole.provisionNewMeshKeyHex(kMeshKeyHex, 1));
    pole.relay().setConfig(26, pole::RelayPolarity::ACTIVE_HIGH);
    TEST_ASSERT_TRUE(pole.relay().begin());

    // Attach to Gateway & become ACTIVE
    mesh::MeshPacket gwBeacon{};
    gwBeacon.msgType = mesh::MeshMsgType::GATEWAY_BEACON;
    gwBeacon.originId = mesh::kGatewayNodeId;
    gwBeacon.finalDestId = mesh::kBroadcastNodeId;
    gwBeacon.prevHopId = mesh::kGatewayNodeId;
    gwBeacon.nextHopId = mesh::kBroadcastNodeId;
    gwBeacon.packetId = 1;
    mesh::GatewayBeaconPayload bp{};
    bp.gatewaySeq = 1;
    TEST_ASSERT_TRUE(mesh::encodeGatewayBeacon(bp, gwBeacon.payload, sizeof(gwBeacon.payload), gwBeacon.payloadLen));
    pole.onReceivePacket(gwBeacon, -55, 9.0f, 1000);
    pole.tick(1010);

    mesh::RouteAssignPayload ra{};
    ra.regState = static_cast<uint8_t>(mesh::RegStateWire::ACTIVE);
    ra.assignedParentId = mesh::kGatewayNodeId;
    ra.epoch = 5;
    uint8_t inner[32];
    uint8_t innerLen = 0;
    TEST_ASSERT_TRUE(mesh::encodeRouteAssign(ra, inner, sizeof(inner), innerLen));
    mesh::MeshPacket raPkt{};
    raPkt.msgType = mesh::MeshMsgType::ROUTE_ASSIGN;
    raPkt.originId = mesh::kGatewayNodeId;
    raPkt.finalDestId = kPole1Id;
    raPkt.prevHopId = mesh::kGatewayNodeId;
    raPkt.nextHopId = kPole1Id;
    raPkt.packetId = 2;
    TEST_ASSERT_TRUE(mesh::wrapRouteEnvelope({kPole1Id}, inner, innerLen, raPkt.payload, sizeof(raPkt.payload), raPkt.payloadLen));
    pole.onReceivePacket(raPkt, -55, 9.0f, 1020);
    mesh::MeshPacket drain{};
    while (pole.popTxPacket(drain)) {
        pole.reportTxPacketCompleted(drain, true, 1030);
    }

    // Trigger initial heartbeat enqueue at t=2000
    pole.tick(2000);
    TEST_ASSERT_EQUAL_UINT32(1, pole.heartbeatQueuedCount());
    TEST_ASSERT_EQUAL_UINT32(0, pole.heartbeatTxCompletedCount());

    mesh::MeshPacket hbPkt{};
    bool foundHb = false;
    while (pole.popTxPacket(hbPkt)) {
        if (hbPkt.msgType == mesh::MeshMsgType::HEARTBEAT) {
            foundHb = true;
            break;
        }
    }
    TEST_ASSERT_TRUE(foundHb);
    // Simulate local radio TX failure -> NOT counted as completed TX, schedules retry!
    pole.reportTxPacketStarted(hbPkt, 2010);
    pole.reportTxPacketCompleted(hbPkt, false, 2050);
    TEST_ASSERT_EQUAL_UINT32(0, pole.heartbeatTxCompletedCount());
    TEST_ASSERT_EQUAL_UINT32(0, pole.heartbeatSentCount());
    TEST_ASSERT_EQUAL_UINT32(1, pole.heartbeatTxFailCount());
    TEST_ASSERT_TRUE(pole.hasPendingHeartbeatRetry());

    // Before backoff (2500 < 2050 + 1500) -> no premature retry; after backoff (3600) -> retries!
    pole.tick(2500);
    TEST_ASSERT_EQUAL_UINT32(1, pole.heartbeatQueuedCount());
    pole.tick(3600);
    TEST_ASSERT_EQUAL_UINT32(2, pole.heartbeatQueuedCount());

    foundHb = false;
    while (pole.popTxPacket(hbPkt)) {
        if (hbPkt.msgType == mesh::MeshMsgType::HEARTBEAT) {
            foundHb = true;
            break;
        }
    }
    TEST_ASSERT_TRUE(foundHb);
    pole.reportTxPacketStarted(hbPkt, 3610);
    pole.reportTxPacketCompleted(hbPkt, true, 3650);
    TEST_ASSERT_EQUAL_UINT32(1, pole.heartbeatTxCompletedCount());
    TEST_ASSERT_EQUAL_UINT32(1, pole.heartbeatSentCount());
    TEST_ASSERT_TRUE(pole.lastHeartbeatTxOk());
    TEST_ASSERT_EQUAL_STRING("TX_DONE_GW_UNCONFIRMED", pole.lastHeartbeatTxResult());
}

// ============================================================================
// Phase 5 Tests — Delete & Re-register Lifecycle
// ============================================================================
void test_delete_redetect_and_admin_reregister_lifecycle() {
    PoleRegistry reg;
    mesh::DiscoveryReportPayload rpt{};
    rpt.poleId = kPole1Id;
    rpt.selectedParentId = mesh::kGatewayNodeId;
    rpt.hopCount = 1;
    rpt.parentLinkScore = 90;
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(DiscoveryOutcome::NEW_PENDING),
                            static_cast<uint8_t>(reg.onDiscoveryReport(rpt, 100)));

    // Register P2 (parent Gateway) and P1 (parent P2 -> 2 hops)
    rpt.poleId = kPole2Id;
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(DiscoveryOutcome::NEW_PENDING),
                            static_cast<uint8_t>(reg.onDiscoveryReport(rpt, 150)));
    std::string err;
    TEST_ASSERT_TRUE(reg.registerPendingPole(kPole2Id, "ParentPole", "Road", mesh::kGatewayNodeId, kEpochSec, err));
    TEST_ASSERT_TRUE(reg.confirmRouteAssign(kPole2Id, 1, 200, 1, static_cast<uint8_t>(PoleRegState::ACTIVE),
                                            mesh::kGatewayNodeId, {kPole2Id}));

    TEST_ASSERT_TRUE(reg.registerPendingPole(kPole1Id, "OldName", "OldLoc", mesh::kGatewayNodeId, kEpochSec, err));
    TEST_ASSERT_TRUE(reg.confirmRouteAssign(kPole1Id, 2, 300, 1, static_cast<uint8_t>(PoleRegState::ACTIVE),
                                            mesh::kGatewayNodeId, {kPole1Id}));

    // Track route confirmation emissions across Delete -> Re-register (even same parent/hops)
    RouteAssignNoticeTracker tracker;
    TEST_ASSERT_TRUE(tracker.shouldEmitRouteState(kPole1Id, 2, RouteAssignStatus::DESTINATION_CONFIRMED,
                                                  static_cast<uint8_t>(PoleRegState::ACTIVE),
                                                  mesh::kGatewayNodeId, 1));

    // 1. Delete ACTIVE Pole -> persisted as DELETED
    MockAtomicFsBackend fs;
    TEST_ASSERT_TRUE(reg.deletePole(kPole1Id, kEpochSec + 10, err));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(PoleRegState::DELETED),
                            static_cast<uint8_t>(reg.find(kPole1Id)->state));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(PoleRouteOrigin::DELETE),
                            static_cast<uint8_t>(reg.find(kPole1Id)->routeAssignOrigin));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(AtomicSaveStatus::OK),
                            static_cast<uint8_t>(saveAtomicWithBackup(fs, "/reg.json", "/reg.tmp", "/reg.bak", "{\"v\":3}", nullptr)));
    // Delete ROUTE_ASSIGN_ACK clears prior active-route suppression in tracker
    TEST_ASSERT_TRUE(tracker.shouldEmitRouteState(kPole1Id, 3, RouteAssignStatus::DESTINATION_CONFIRMED,
                                                  static_cast<uint8_t>(PoleRegState::DELETED),
                                                  mesh::kGatewayNodeId, 1));

    // 2. Re-detected DELETED Pole stays DELETED (never auto-activated!)
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(DiscoveryOutcome::REDETECTED_DELETED),
                            static_cast<uint8_t>(reg.onDiscoveryReport(rpt = {kPole1Id, mesh::kGatewayNodeId, 0, 1, -60, 24, 90, 88, 12}, 5000)));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(PoleRegState::DELETED),
                            static_cast<uint8_t>(reg.find(kPole1Id)->state));
    TEST_ASSERT_TRUE(reg.find(kPole1Id)->redetectedAfterDelete);

    // 3. Telegram exposes Deleted detail & Re-register action (keeping original hardware Pole ID!)
    TelegramRouter router;
    RouterInputContext ctx = makeBaseRouterCtx(reg, 6000);
    const RouterOutput delDetail = router.handleIncoming("10001", "dv:112233445566", true, ctx);
    TEST_ASSERT_NOT_NULL(std::strstr(delDetail.inlineKeyboardJson.c_str(), "drr:112233445566"));

    const RouterOutput step1 = router.handleIncoming("10001", "drr:112233445566", true, ctx);
    TEST_ASSERT_NOT_NULL(std::strstr(step1.replyText.c_str(), "112233445566"));
    const RouterOutput step2 = router.handleIncoming("10001", "NewPoleName", false, ctx);
    TEST_ASSERT_TRUE(step2.shouldReply);
    const RouterOutput step3 = router.handleIncoming("10001", "NewRoadLoc", false, ctx);
    TEST_ASSERT_TRUE(step3.shouldReply);
    // Select parent Gateway (or ParentPole kPole2Id)
    const RouterOutput step4 = router.handleIncoming("10001", "pp:AABBCCDDEEFF", true, ctx);
    TEST_ASSERT_NOT_NULL(std::strstr(step4.replyText.c_str(), "Re-registration"));
    TEST_ASSERT_NOT_NULL(std::strstr(step4.inlineKeyboardJson.c_str(), "Approve Re-registration"));

    const RouterOutput confirmOut = router.handleIncoming("10001", "pc:112233445566", true, ctx);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(RouterActionType::REREGISTER_POLE),
                            static_cast<uint8_t>(confirmOut.action));
    TEST_ASSERT_EQUAL_UINT64(kPole1Id, confirmOut.targetPoleId);
    TEST_ASSERT_EQUAL_UINT64(kPole2Id, confirmOut.selectedParentId);
    TEST_ASSERT_EQUAL_STRING("NewPoleName", confirmOut.poleName.c_str());
    TEST_ASSERT_EQUAL_STRING("NewRoadLoc", confirmOut.poleLocation.c_str());

    // 4. Failed persistence rolls back safely (preserving DELETED state and original saved fields)
    std::vector<PoleRecord> rollbackSnapshot = reg.all();
    TEST_ASSERT_TRUE(reg.reregisterDeletedPole(confirmOut.targetPoleId, confirmOut.poleName, confirmOut.poleLocation,
                                               confirmOut.selectedParentId, kEpochSec + 20, err));
    fs.allowRenameToPrimary = false;
    const AtomicSaveStatus failPersist = saveAtomicWithBackup(fs, "/reg.json", "/reg.tmp", "/reg.bak", "{\"v\":4}", nullptr);
    TEST_ASSERT_NOT_EQUAL(static_cast<int>(AtomicSaveStatus::OK), static_cast<int>(failPersist));
    reg.loadRecords(std::move(rollbackSnapshot));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(PoleRegState::DELETED),
                            static_cast<uint8_t>(reg.find(kPole1Id)->state));
    TEST_ASSERT_EQUAL_STRING("OldName", reg.find(kPole1Id)->name.c_str());

    // 5. Successful Re-register -> Gateway saved ONLY (unresolved), relay commands blocked until ROUTE_ASSIGN_ACK!
    fs.allowRenameToPrimary = true;
    TEST_ASSERT_TRUE(reg.reregisterDeletedPole(confirmOut.targetPoleId, confirmOut.poleName, confirmOut.poleLocation,
                                               confirmOut.selectedParentId, kEpochSec + 30, err));
    const PoleRecord* savedRec = reg.find(kPole1Id);
    TEST_ASSERT_NOT_NULL(savedRec);
    TEST_ASSERT_EQUAL_UINT64(kPole1Id, savedRec->poleId);
    TEST_ASSERT_EQUAL_STRING("NewPoleName", savedRec->name.c_str());
    TEST_ASSERT_EQUAL_STRING("NewRoadLoc", savedRec->location.c_str());
    TEST_ASSERT_EQUAL_UINT64(kPole2Id, savedRec->parentId);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(PoleRegState::ACTIVE), static_cast<uint8_t>(savedRec->state));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(PoleRouteOrigin::REREGISTER), static_cast<uint8_t>(savedRec->routeAssignOrigin));
    TEST_ASSERT_TRUE(savedRec->pendingRouteAssignUnresolved);

    // Relay control MUST block while unresolved or timed out!
    std::string blockReason;
    TEST_ASSERT_FALSE(reg.canOperateRelay(kPole1Id, &blockReason));
    TEST_ASSERT_NOT_NULL(std::strstr(blockReason.c_str(), "ROUTE_ASSIGN_ACK"));

    TEST_ASSERT_TRUE(reg.updateRouteAssignLifecycle(kPole1Id, RouteAssignStatus::TIMED_OUT, 4, 7000, 2,
                                                    "DESTINATION_ROUTE_ASSIGN_ACK_TIMEOUT", true));
    TEST_ASSERT_FALSE(reg.canOperateRelay(kPole1Id, &blockReason));

    // Confirm ROUTE_ASSIGN_ACK -> operational + preserves new edited parent + tracker emits confirmation!
    TEST_ASSERT_TRUE(tracker.shouldEmitRouteState(kPole1Id, 4, RouteAssignStatus::TIMED_OUT,
                                                  static_cast<uint8_t>(PoleRegState::ACTIVE), kPole2Id, 2));
    TEST_ASSERT_TRUE(reg.confirmRouteAssign(kPole1Id, 4, 8000, 1, static_cast<uint8_t>(PoleRegState::ACTIVE),
                                            kPole2Id, {kPole2Id, kPole1Id}));
    TEST_ASSERT_TRUE(reg.canOperateRelay(kPole1Id, &blockReason));
    TEST_ASSERT_FALSE(reg.find(kPole1Id)->pendingRouteAssignUnresolved);
    TEST_ASSERT_EQUAL_UINT64(kPole2Id, reg.find(kPole1Id)->parentId);
    TEST_ASSERT_TRUE(tracker.shouldEmitRouteState(kPole1Id, 4, RouteAssignStatus::DESTINATION_CONFIRMED,
                                                  static_cast<uint8_t>(PoleRegState::ACTIVE), kPole2Id, 2));
}

// ============================================================================
// Phase 6 Tests — UNCONFIRMED Relay Reason & Live Telemetry / ACK Updates
// ============================================================================
void test_unconfirmed_relay_reasons_and_heartbeat_or_ack_updates() {
    PoleRegistry reg;
    mesh::DiscoveryReportPayload rpt{};
    rpt.poleId = kPole1Id;
    rpt.selectedParentId = mesh::kGatewayNodeId;
    rpt.hopCount = 1;
    rpt.parentLinkScore = 94;
    rpt.parentRssi = -52;
    rpt.parentSnrX4 = 36;
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(DiscoveryOutcome::NEW_PENDING),
                            static_cast<uint8_t>(reg.onDiscoveryReport(rpt, 1000)));

    // 1. Stray heartbeat for PENDING pole must NOT mutate relay state
    mesh::HeartbeatPayload strayHb{};
    strayHb.poleId     = kPole1Id;
    strayHb.parentId   = mesh::kGatewayNodeId;
    strayHb.hopCount   = 1;
    strayHb.relayState = 0;
    TEST_ASSERT_FALSE(reg.updateHeartbeatTelemetry(strayHb, 1050, kEpochSec));
    TEST_ASSERT_EQUAL_UINT8(2, reg.find(kPole1Id)->confirmedRelayState);

    // 2. Register ACTIVE (awaiting ROUTE_ASSIGN_ACK) -> Telegram shows Registration, Connection & UNCONFIRMED reason
    std::string err;
    TEST_ASSERT_TRUE(reg.registerPendingPole(kPole1Id, "North-01", "Highway", mesh::kGatewayNodeId, kEpochSec, err));
    TelegramRouter router;
    RouterInputContext ctx = makeBaseRouterCtx(reg, 1100);
    const RouterOutput beforeRa = router.handleIncoming("10001", "av:112233445566", true, ctx);
    TEST_ASSERT_NOT_NULL(std::strstr(beforeRa.replyText.c_str(), "Registration / Route: ACTIVE (Gateway Saved ONLY"));
    TEST_ASSERT_NOT_NULL(std::strstr(beforeRa.replyText.c_str(), "Relay Output: UNCONFIRMED"));
    TEST_ASSERT_NOT_NULL(std::strstr(beforeRa.replyText.c_str(), "ROUTE_ASSIGN_ACK"));

    // 3. Confirm ROUTE_ASSIGN_ACK -> reason updates accurately to awaiting Heartbeat / RELAY_ACK
    TEST_ASSERT_TRUE(reg.confirmRouteAssign(
        kPole1Id, 10, 1200, 1, static_cast<uint8_t>(PoleRegState::ACTIVE), mesh::kGatewayNodeId, {kPole1Id}));
    ctx = makeBaseRouterCtx(reg, 1250);
    const RouterOutput afterRa = router.handleIncoming("10001", "av:112233445566", true, ctx);
    TEST_ASSERT_NOT_NULL(std::strstr(afterRa.replyText.c_str(), "Route Confirmed via ROUTE_ASSIGN_ACK"));
    TEST_ASSERT_NOT_NULL(std::strstr(afterRa.replyText.c_str(), "Relay Output: UNCONFIRMED"));
    TEST_ASSERT_NOT_NULL(std::strstr(afterRa.replyText.c_str(), "awaiting first Heartbeat"));

    // 4. Real Heartbeat with relayState=OFF updates UNCONFIRMED -> OFF cleanly (without faking)
    OfflineMonitor monitor;
    HealthAlertEvent recEv{};
    mesh::HeartbeatPayload liveHb{};
    liveHb.poleId          = kPole1Id;
    liveHb.parentId        = mesh::kGatewayNodeId;
    liveHb.hopCount        = 1;
    liveHb.relayState      = static_cast<uint8_t>(security::RelayOutputState::OFF);
    liveHb.lastExecutedSeq = 0;
    liveHb.voltageStatus   = static_cast<uint8_t>(mesh::VoltageSensorStatus::UNCALIBRATED);
    TEST_ASSERT_TRUE(reg.updateHeartbeatTelemetry(liveHb, 2000, kEpochSec + 5));
    (void)monitor.onPoleCommunication(reg, kPole1Id, 2000, kEpochSec + 5, recEv);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::OFF),
                            reg.find(kPole1Id)->confirmedRelayState);
    ctx = makeBaseRouterCtx(reg, 2100);
    const RouterOutput afterHb = router.handleIncoming("10001", "av:112233445566", true, ctx);
    TEST_ASSERT_NOT_NULL(std::strstr(afterHb.replyText.c_str(), "Connection Status: Online"));
    TEST_ASSERT_NOT_NULL(std::strstr(afterHb.replyText.c_str(), "Relay Output: OFF"));
    TEST_ASSERT_NOT_NULL(std::strstr(afterHb.replyText.c_str(), "Heartbeat telemetry"));

    // 5. Confirmed RELAY_ACK (SEQ 5, ON) sets lastAckedRelaySeq=5; older queued Heartbeat (seq=0) cannot regress ON->OFF
    TEST_ASSERT_TRUE(reg.updateRelayFeedback(kPole1Id, 5, static_cast<uint8_t>(security::RelayOutputState::ON)));
    TEST_ASSERT_TRUE(reg.updateHeartbeatTelemetry(liveHb, 2200, kEpochSec + 6));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::ON),
                            reg.find(kPole1Id)->confirmedRelayState);

    // 6. Real failures (RELAY_UNCONFIGURED / CMD_TIMEOUT / HEARTBEAT_UNKNOWN) explain exact UNCONFIRMED cause
    TEST_ASSERT_TRUE(reg.recordRelayExecutionFailure(
        kPole1Id, 6, static_cast<uint8_t>(security::AckExecStatus::RELAY_UNCONFIGURED)));
    TEST_ASSERT_EQUAL_UINT8(2, reg.find(kPole1Id)->confirmedRelayState);
    ctx = makeBaseRouterCtx(reg, 2300);
    const RouterOutput uncfgView = router.handleIncoming("10001", "av:112233445566", true, ctx);
    TEST_ASSERT_NOT_NULL(std::strstr(uncfgView.replyText.c_str(), "Relay Output: UNCONFIRMED"));
    TEST_ASSERT_NOT_NULL(std::strstr(uncfgView.replyText.c_str(), "polarity UNCONFIRMED"));

    TEST_ASSERT_TRUE(reg.recordRelayCommandTimeout(kPole1Id, 7));
    ctx = makeBaseRouterCtx(reg, 2400);
    const RouterOutput toView = router.handleIncoming("10001", "av:112233445566", true, ctx);
    TEST_ASSERT_NOT_NULL(std::strstr(toView.replyText.c_str(), "timed out"));

    // 7. Re-activated Pole resets lastHeartbeatMs_ & sends prompt heartbeat after ROUTE_ASSIGN(ACTIVE)
    pole::PoleMeshConfig pCfg{};
    pCfg.heartbeatIntervalMs = 15000;
    pole::PoleMeshNode reactPole(kPole1Id, pCfg);
    reactPole.relay().setConfig(26, pole::RelayPolarity::ACTIVE_HIGH);
    TEST_ASSERT_TRUE(reactPole.relay().begin());
    mesh::MeshPacket gwB{};
    gwB.msgType     = mesh::MeshMsgType::GATEWAY_BEACON;
    gwB.originId    = mesh::kGatewayNodeId;
    gwB.finalDestId = mesh::kBroadcastNodeId;
    gwB.prevHopId   = mesh::kGatewayNodeId;
    gwB.nextHopId   = mesh::kBroadcastNodeId;
    gwB.packetId    = 1;
    gwB.maxHops     = 1;
    mesh::GatewayBeaconPayload gbp{1};
    TEST_ASSERT_TRUE(mesh::encodeGatewayBeacon(gbp, gwB.payload, sizeof(gwB.payload), gwB.payloadLen));
    reactPole.onReceivePacket(gwB, -50, 9.0f, 1000);
    reactPole.setPersistedRegState(mesh::RegStateWire::ACTIVE);
    reactPole.tick(1500);
    mesh::MeshPacket drain{};
    while (reactPole.popTxPacket(drain)) {}
    TEST_ASSERT_EQUAL_UINT32(1, reactPole.heartbeatQueuedCount());

    // Simulate delete -> ROUTE_ASSIGN(ACTIVE) re-activation at t=3000 -> must heartbeat before 15000ms elapses!
    reactPole.setPersistedRegState(mesh::RegStateWire::DELETED);
    mesh::RouteAssignPayload ra{};
    ra.regState         = static_cast<uint8_t>(mesh::RegStateWire::ACTIVE);
    ra.assignedParentId = mesh::kGatewayNodeId;
    ra.epoch            = 20;
    uint8_t inner[32];
    uint8_t innerLen = 0;
    TEST_ASSERT_TRUE(mesh::encodeRouteAssign(ra, inner, sizeof(inner), innerLen));
    mesh::MeshPacket raPkt{};
    raPkt.msgType     = mesh::MeshMsgType::ROUTE_ASSIGN;
    raPkt.originId    = mesh::kGatewayNodeId;
    raPkt.finalDestId = kPole1Id;
    raPkt.prevHopId   = mesh::kGatewayNodeId;
    raPkt.nextHopId   = kPole1Id;
    raPkt.packetId    = 99;
    raPkt.maxHops     = mesh::kMaxMeshHops;
    TEST_ASSERT_TRUE(mesh::wrapRouteEnvelope({kPole1Id}, inner, innerLen, raPkt.payload, sizeof(raPkt.payload), raPkt.payloadLen));
    reactPole.onReceivePacket(raPkt, -50, 9.0f, 3000);
    reactPole.tick(3100);
    TEST_ASSERT_EQUAL_UINT32(2, reactPole.heartbeatQueuedCount());
}

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    UNITY_BEGIN();
    RUN_TEST(test_relay_ack_active_high_matrix_and_security_guards);
    RUN_TEST(test_telegram_terminal_cmd_priority_concise_format_and_dedup);
    RUN_TEST(test_offline_detection_verified_ack_liveness_and_heartbeat_tx_tracking);
    RUN_TEST(test_delete_redetect_and_admin_reregister_lifecycle);
    RUN_TEST(test_unconfirmed_relay_reasons_and_heartbeat_or_ack_updates);
    return UNITY_END();
}
