#include <unity.h>

#include <cstring>
#include <string>
#include <vector>

#include "command_manager.h"
#include "mesh_protocol.h"
#include "nonce_manager.h"
#include "pole_mesh_node.h"
#include "pole_pins.h"
#include "pole_registry.h"
#include "relay_driver.h"
#include "secure_mesh.h"

using namespace mscb;

void setUp() {}
void tearDown() {}

namespace {

constexpr char kSharedKeyHex[] = "00112233445566778899AABBCCDDEEFF";
constexpr char kWrongKeyHex[]  = "FFEEDDCCBBAA99887766554433221100";

constexpr uint64_t kPole1Id = 0x111111111111ULL;
constexpr uint64_t kPole2Id = 0x222222222222ULL;
constexpr uint64_t kOtherId = 0x333333333333ULL;

uint32_t gNextPktId = 1000;

void attachDirectToGateway(pole::PoleMeshNode& node, uint32_t nowMs) {
    mesh::MeshPacket gwB{};
    gwB.msgType     = mesh::MeshMsgType::GATEWAY_BEACON;
    gwB.originId    = mesh::kGatewayNodeId;
    gwB.finalDestId = mesh::kBroadcastNodeId;
    gwB.prevHopId   = mesh::kGatewayNodeId;
    gwB.nextHopId   = mesh::kBroadcastNodeId;
    gwB.packetId    = gNextPktId++;
    gwB.maxHops     = 1;
    mesh::GatewayBeaconPayload gbp{1};
    mesh::encodeGatewayBeacon(gbp, gwB.payload, sizeof(gwB.payload), gwB.payloadLen);
    node.onReceivePacket(gwB, -62, 9.5f, nowMs);
}

void attachIndirectViaParent(pole::PoleMeshNode& child, pole::PoleMeshNode& parent, uint32_t nowMs) {
    parent.tick(nowMs);
    mesh::MeshPacket tx;
    while (parent.popTxPacket(tx)) {
        if (tx.msgType == mesh::MeshMsgType::POLE_BEACON) {
            child.onReceivePacket(tx, -68, 8.0f, nowMs);
        }
    }
}

mesh::MeshPacket buildRelayCmdPacket(security::SecureMeshCodec& gwCodec,
                                     const std::vector<uint64_t>& route,
                                     uint64_t finalDestId,
                                     uint64_t payloadTargetPoleId,
                                     uint32_t cmdId,
                                     uint32_t seq,
                                     uint8_t action,
                                     uint64_t originId = mesh::kGatewayNodeId) {
    security::RelayCommandPlain plain{payloadTargetPoleId, cmdId, seq, action, 0};
    uint8_t sealed[64];
    uint8_t sealedLen = 0;
    TEST_ASSERT_TRUE(gwCodec.sealRelayCommand(plain, originId, finalDestId, sealed, sizeof(sealed), sealedLen));

    mesh::MeshPacket pkt;
    pkt.msgType     = mesh::MeshMsgType::RELAY_CMD;
    pkt.originId    = originId;
    pkt.finalDestId = finalDestId;
    pkt.prevHopId   = originId;
    pkt.nextHopId   = route[0];
    pkt.packetId    = gNextPktId++;
    pkt.hopCount    = 0;
    pkt.maxHops     = mesh::kMaxMeshHops;
    TEST_ASSERT_TRUE(mesh::wrapRouteEnvelope(route, sealed, sealedLen, pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
    return pkt;
}

bool popFirstMsgType(pole::PoleMeshNode& node, mesh::MeshMsgType type, mesh::MeshPacket& outPkt) {
    mesh::MeshPacket tmp;
    while (node.popTxPacket(tmp)) {
        if (tmp.msgType == type) {
            outPkt = tmp;
            return true;
        }
    }
    return false;
}

} // namespace

// Scenarios 1, 2, 6, 17, 21, 26:
// Identical AES key + SHA-256 fingerprint match, ON/OFF commands on GPIO26,
// verified state persistence, authenticated RELAY_ACK verification at Gateway.
void test_authenticated_on_off_and_fingerprint_match() {
    TEST_ASSERT_EQUAL_INT8(2, POLE_LORA_DIO0);
    TEST_ASSERT_EQUAL_INT8(26, POLE_RELAY_PIN);
    TEST_ASSERT_EQUAL_UINT8(MSCB_RELAY_POLARITY_UNCONFIRMED, POLE_RELAY_POLARITY);

    security::MemoryNonceStore gwNonce, p1Nonce;
    security::SecureMeshCodec gwCodec;
    gwCodec.setNonceStore(&gwNonce);
    TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kSharedKeyHex, mesh::kGatewayNodeId));

    pole::PoleMeshNode p1(kPole1Id);
    p1.setNonceStore(&p1Nonce);
    TEST_ASSERT_TRUE(p1.provisionNewMeshKeyHex(kSharedKeyHex, 1));
    TEST_ASSERT_TRUE(p1.isSecurityReady());

    // Safe SHA-256 key fingerprint matches across Gateway and Pole without exposing raw key
    const std::string gwFp = gwCodec.keyFingerprint();
    const std::string p1Fp = p1.securityCodec().keyFingerprint();
    TEST_ASSERT_EQUAL_UINT32(16, static_cast<uint32_t>(gwFp.size()));
    TEST_ASSERT_EQUAL_STRING(gwFp.c_str(), p1Fp.c_str());
    TEST_ASSERT_TRUE(gwFp.find("00112233") == std::string::npos);

    p1.relay().setConfig(26, pole::RelayPolarity::ACTIVE_HIGH);
    TEST_ASSERT_TRUE(p1.relay().begin());
    attachDirectToGateway(p1, 1000);

    CommandManager cmdMgr;
    cmdMgr.enqueueTargets({{kPole1Id, "P1"}}, 1, CommandScope::INDIVIDUAL, 1100);
    PoleCommandRecord recOn;
    TEST_ASSERT_TRUE(cmdMgr.popNextReadyToSend(recOn));
    TEST_ASSERT_TRUE(cmdMgr.markSent(recOn.commandId, 1105));

    const mesh::MeshPacket pktOn = buildRelayCmdPacket(gwCodec, {kPole1Id}, kPole1Id, kPole1Id, recOn.commandId, recOn.seq, 1);
    p1.onReceivePacket(pktOn, -60, 9.0f, 1110);

    TEST_ASSERT_EQUAL_UINT32(1, p1.relayCmdRxCount());
    TEST_ASSERT_EQUAL_UINT32(1, p1.relayExecSuccessCount());
    TEST_ASSERT_EQUAL_UINT32(0, p1.relayExecFailCount());
    TEST_ASSERT_EQUAL_INT8(1, p1.desiredRelayOn());
    TEST_ASSERT_EQUAL_UINT32(recOn.seq, p1.lastExecutedSeq());
    TEST_ASSERT_EQUAL_UINT32(recOn.commandId, p1.lastRelayCommandId());
    TEST_ASSERT_EQUAL_UINT8(1, p1.relay().readbackLevel());

    mesh::MeshPacket ackPktOn;
    TEST_ASSERT_TRUE(popFirstMsgType(p1, mesh::MeshMsgType::RELAY_ACK, ackPktOn));
    p1.reportTxPacketCompleted(ackPktOn, true, 1120);
    TEST_ASSERT_EQUAL_UINT32(1, p1.relayAckTxCompleteCount());

    security::RelayAckPlain openedOn;
    TEST_ASSERT_TRUE(gwCodec.openRelayAck(ackPktOn.payload, ackPktOn.payloadLen, ackPktOn.originId, ackPktOn.finalDestId, openedOn));
    TEST_ASSERT_EQUAL_UINT32(recOn.commandId, openedOn.commandId);
    TEST_ASSERT_EQUAL_UINT32(recOn.seq, openedOn.seq);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::AckExecStatus::OK), openedOn.execStatus);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::ON), openedOn.actualRelayState);
    TEST_ASSERT_EQUAL_UINT8(1, openedOn.gpioReadback);

    PoleCommandRecord updated;
    AckMatchOutcome outcome;
    TEST_ASSERT_TRUE(cmdMgr.onAckReceived(openedOn, 1130, updated, outcome));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(AckMatchOutcome::MATCHED), static_cast<uint8_t>(outcome));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::CONFIRMED_ON), static_cast<uint8_t>(updated.status));

    // Now OFF command
    cmdMgr.enqueueTargets({{kPole1Id, "P1"}}, 0, CommandScope::INDIVIDUAL, 1200);
    PoleCommandRecord recOff;
    TEST_ASSERT_TRUE(cmdMgr.popNextReadyToSend(recOff));
    TEST_ASSERT_TRUE(cmdMgr.markSent(recOff.commandId, 1205));
    const mesh::MeshPacket pktOff = buildRelayCmdPacket(gwCodec, {kPole1Id}, kPole1Id, kPole1Id, recOff.commandId, recOff.seq, 0);
    p1.onReceivePacket(pktOff, -60, 9.0f, 1210);

    TEST_ASSERT_EQUAL_UINT32(2, p1.relayExecSuccessCount());
    TEST_ASSERT_EQUAL_INT8(0, p1.desiredRelayOn());
    TEST_ASSERT_EQUAL_UINT8(0, p1.relay().readbackLevel());

    mesh::MeshPacket ackPktOff;
    TEST_ASSERT_TRUE(popFirstMsgType(p1, mesh::MeshMsgType::RELAY_ACK, ackPktOff));
    security::RelayAckPlain openedOff;
    TEST_ASSERT_TRUE(gwCodec.openRelayAck(ackPktOff.payload, ackPktOff.payloadLen, ackPktOff.originId, ackPktOff.finalDestId, openedOff));
    TEST_ASSERT_TRUE(cmdMgr.onAckReceived(openedOff, 1230, updated, outcome));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::CONFIRMED_OFF), static_cast<uint8_t>(updated.status));
}

// Scenarios 3, 4, 5, 7, 8, 9:
// Missing key, mismatched key, missing NonceManager, wrong target, wrong origin, invalid route envelope.
void test_security_and_envelope_rejections() {
    security::MemoryNonceStore gwNonce, wrongNonce, p1Nonce;
    security::SecureMeshCodec gwCodec, wrongCodec, uninitCodec;
    gwCodec.setNonceStore(&gwNonce);
    wrongCodec.setNonceStore(&wrongNonce);
    TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kSharedKeyHex, mesh::kGatewayNodeId));
    TEST_ASSERT_TRUE(wrongCodec.provisionNewKeyHex(kWrongKeyHex, mesh::kGatewayNodeId));

    // 5. Missing NonceManager prevents unsafe encryption
    TEST_ASSERT_FALSE(uninitCodec.provisionNewKeyHex(kSharedKeyHex, mesh::kGatewayNodeId));
    TEST_ASSERT_FALSE(uninitCodec.isKeyConfigured());
    uint8_t dummyBuf[64];
    uint8_t dummyLen = 0;
    TEST_ASSERT_FALSE(uninitCodec.sealRelayCommand({kPole1Id, 1, 1, 1, 0}, mesh::kGatewayNodeId, kPole1Id, dummyBuf, sizeof(dummyBuf), dummyLen));

    // 3. Missing Pole AES key rejects command safely (no GPIO change, no unauthenticated ACK)
    pole::PoleMeshNode noKeyPole(kPole1Id);
    noKeyPole.relay().setConfig(26, pole::RelayPolarity::ACTIVE_HIGH);
    TEST_ASSERT_TRUE(noKeyPole.relay().begin());
    attachDirectToGateway(noKeyPole, 1000);
    mesh::MeshPacket discard;
    while (noKeyPole.popTxPacket(discard)) {}

    const mesh::MeshPacket cmd1 = buildRelayCmdPacket(gwCodec, {kPole1Id}, kPole1Id, kPole1Id, 1, 1, 1);
    noKeyPole.onReceivePacket(cmd1, -65, 9.0f, 1100);
    TEST_ASSERT_EQUAL_UINT32(1, noKeyPole.securityRejectCount());
    TEST_ASSERT_EQUAL_UINT32(1, noKeyPole.relayCmdAuthFailCount());
    TEST_ASSERT_EQUAL_UINT32(0, noKeyPole.ackSentCount());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::OFF),
                            static_cast<uint8_t>(noKeyPole.relay().currentState()));
    TEST_ASSERT_EQUAL_STRING("KEY_MISSING", noKeyPole.lastSecurityRejectReason());

    // 4. Mismatched AES key rejects command safely
    pole::PoleMeshNode p1(kPole1Id);
    p1.setNonceStore(&p1Nonce);
    TEST_ASSERT_TRUE(p1.provisionNewMeshKeyHex(kSharedKeyHex, 1));
    p1.relay().setConfig(26, pole::RelayPolarity::ACTIVE_HIGH);
    TEST_ASSERT_TRUE(p1.relay().begin());
    attachDirectToGateway(p1, 1000);
    while (p1.popTxPacket(discard)) {}
    const mesh::MeshPacket wrongKeyCmd = buildRelayCmdPacket(wrongCodec, {kPole1Id}, kPole1Id, kPole1Id, 2, 2, 1);
    p1.onReceivePacket(wrongKeyCmd, -65, 9.0f, 1200);
    TEST_ASSERT_EQUAL_UINT32(1, p1.securityRejectCount());
    TEST_ASSERT_EQUAL_UINT32(1, p1.relayCmdAuthFailCount());
    TEST_ASSERT_EQUAL_UINT32(0, p1.ackSentCount());
    TEST_ASSERT_EQUAL_STRING("AES_GCM_AUTH_FAILED", p1.lastSecurityRejectReason());

    // 7. Wrong target Pole inside authenticated payload rejects command
    const mesh::MeshPacket wrongTargetInner = buildRelayCmdPacket(gwCodec, {kPole1Id}, kPole1Id, kOtherId, 3, 3, 1);
    p1.onReceivePacket(wrongTargetInner, -65, 9.0f, 1300);
    TEST_ASSERT_EQUAL_UINT32(2, p1.securityRejectCount());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::OFF),
                            static_cast<uint8_t>(p1.relay().currentState()));
    mesh::MeshPacket rejAckPkt;
    TEST_ASSERT_TRUE(popFirstMsgType(p1, mesh::MeshMsgType::RELAY_ACK, rejAckPkt));
    security::RelayAckPlain rejAck;
    TEST_ASSERT_TRUE(gwCodec.openRelayAck(rejAckPkt.payload, rejAckPkt.payloadLen, rejAckPkt.originId, rejAckPkt.finalDestId, rejAck));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::AckExecStatus::REJECTED_TARGET), rejAck.execStatus);

    // 8. Wrong origin (non-Gateway originId) rejects command
    security::MemoryNonceStore rogueNonce;
    security::SecureMeshCodec rogueCodec;
    rogueCodec.setNonceStore(&rogueNonce);
    TEST_ASSERT_TRUE(rogueCodec.provisionNewKeyHex(kSharedKeyHex, kOtherId));
    const mesh::MeshPacket wrongOriginCmd = buildRelayCmdPacket(rogueCodec, {kPole1Id}, kPole1Id, kPole1Id, 4, 4, 1, kOtherId);
    p1.onReceivePacket(wrongOriginCmd, -65, 9.0f, 1400);
    TEST_ASSERT_EQUAL_UINT32(3, p1.securityRejectCount());
    TEST_ASSERT_EQUAL_STRING("INVALID_ORIGIN", p1.lastSecurityRejectReason());

    // 9. Invalid route envelope (truncated / wrong hop / cursor not at final hop) rejects command
    mesh::MeshPacket badEnvCmd = buildRelayCmdPacket(gwCodec, {kPole1Id, kPole2Id}, kPole1Id, kPole1Id, 5, 5, 1);
    // routeCursor is 0 while routeLen is 2 (not final hop)
    p1.onReceivePacket(badEnvCmd, -65, 9.0f, 1500);
    TEST_ASSERT_EQUAL_UINT32(4, p1.securityRejectCount());
    TEST_ASSERT_EQUAL_STRING("INVALID_ROUTE_ENVELOPE", p1.lastSecurityRejectReason());

    // Malformed envelope bytes
    badEnvCmd.packetId = gNextPktId++;
    badEnvCmd.payload[0] = 0; // routeLen = 0 (invalid)
    p1.onReceivePacket(badEnvCmd, -65, 9.0f, 1600);
    TEST_ASSERT_EQUAL_UINT32(5, p1.securityRejectCount());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::OFF),
                            static_cast<uint8_t>(p1.relay().currentState()));
}

// Scenarios 10, 11, 12, 13, 14, 15, 16, 30:
// Unconfirmed polarity safety + RELAY_UNCONFIGURED ACK + Telegram failure (not timeout),
// ACTIVE_LOW & ACTIVE_HIGH GPIO26, invalid GPIO, readback mismatch, failed exec does not persist desired state.
void test_relay_polarity_gpio26_safety_and_readback_mismatch() {
    security::MemoryNonceStore gwNonce, p1Nonce;
    security::SecureMeshCodec gwCodec;
    gwCodec.setNonceStore(&gwNonce);
    TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kSharedKeyHex, mesh::kGatewayNodeId));

    // 10 & 11 & 30: Default UNCONFIRMED polarity never drives GPIO26, sends authenticated RELAY_UNCONFIGURED ACK
    pole::PoleMeshNode p1(kPole1Id);
    p1.setNonceStore(&p1Nonce);
    TEST_ASSERT_TRUE(p1.provisionNewMeshKeyHex(kSharedKeyHex, 1));
    TEST_ASSERT_FALSE(p1.relay().begin());
    TEST_ASSERT_FALSE(p1.relay().isInitialized());
    TEST_ASSERT_EQUAL_UINT8(0xFF, p1.relay().readbackLevel());
    attachDirectToGateway(p1, 1000);

    CommandManager cmdMgr;
    cmdMgr.enqueueTargets({{kPole1Id, "P1"}}, 1, CommandScope::INDIVIDUAL, 1100);
    PoleCommandRecord rec;
    TEST_ASSERT_TRUE(cmdMgr.popNextReadyToSend(rec));
    TEST_ASSERT_TRUE(cmdMgr.markSent(rec.commandId, 1105));

    const mesh::MeshPacket cmdUnconf = buildRelayCmdPacket(gwCodec, {kPole1Id}, kPole1Id, kPole1Id, rec.commandId, rec.seq, 1);
    p1.onReceivePacket(cmdUnconf, -65, 9.0f, 1110);

    // Scenario 16: failed execution must NOT update desiredRelayOn_ or lastExecutedSeq_
    TEST_ASSERT_EQUAL_INT8(-1, p1.desiredRelayOn());
    TEST_ASSERT_EQUAL_UINT32(0, p1.lastExecutedSeq());
    TEST_ASSERT_EQUAL_UINT32(1, p1.relayExecFailCount());
    TEST_ASSERT_EQUAL_UINT8(0xFF, p1.relay().readbackLevel());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::UNKNOWN),
                            static_cast<uint8_t>(p1.relay().currentState()));

    mesh::MeshPacket ackUnconf;
    TEST_ASSERT_TRUE(popFirstMsgType(p1, mesh::MeshMsgType::RELAY_ACK, ackUnconf));
    security::RelayAckPlain opened;
    TEST_ASSERT_TRUE(gwCodec.openRelayAck(ackUnconf.payload, ackUnconf.payloadLen, ackUnconf.originId, ackUnconf.finalDestId, opened));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::AckExecStatus::RELAY_UNCONFIGURED), opened.execStatus);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::UNKNOWN), opened.actualRelayState);
    TEST_ASSERT_EQUAL_UINT8(0xFF, opened.gpioReadback);

    PoleCommandRecord updated;
    AckMatchOutcome outcome;
    TEST_ASSERT_TRUE(cmdMgr.onAckReceived(opened, 1150, updated, outcome));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::FAILED), static_cast<uint8_t>(updated.status));
    TEST_ASSERT_NOT_EQUAL(static_cast<uint8_t>(CommandStatus::TIMEOUT), static_cast<uint8_t>(updated.status));
    TEST_ASSERT_TRUE(updated.detail.find("unconfirmed") != std::string::npos);

    // 12 & 13: ACTIVE_LOW and ACTIVE_HIGH GPIO26 mock operation
    pole::RelayDriver lowDrv(26, pole::RelayPolarity::ACTIVE_LOW);
    TEST_ASSERT_TRUE(lowDrv.begin());
    TEST_ASSERT_EQUAL_UINT8(1, lowDrv.readbackLevel()); // Safe OFF = HIGH for ACTIVE_LOW
    const auto lowOn = lowDrv.applyCommand(true);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::AckExecStatus::OK), static_cast<uint8_t>(lowOn.execStatus));
    TEST_ASSERT_EQUAL_UINT8(0, lowOn.gpioReadback);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::ON), static_cast<uint8_t>(lowOn.relayState));
    const auto lowOff = lowDrv.applyCommand(false);
    TEST_ASSERT_EQUAL_UINT8(1, lowOff.gpioReadback);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::OFF), static_cast<uint8_t>(lowOff.relayState));

    pole::RelayDriver highDrv(26, pole::RelayPolarity::ACTIVE_HIGH);
    TEST_ASSERT_TRUE(highDrv.begin());
    TEST_ASSERT_EQUAL_UINT8(0, highDrv.readbackLevel()); // Safe OFF = LOW for ACTIVE_HIGH
    const auto highOn = highDrv.applyCommand(true);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::AckExecStatus::OK), static_cast<uint8_t>(highOn.execStatus));
    TEST_ASSERT_EQUAL_UINT8(1, highOn.gpioReadback);

    // 14: Invalid relay GPIO rejected (GPIO 28 and input-only GPIO 34)
    pole::RelayDriver badPin28(28, pole::RelayPolarity::ACTIVE_HIGH);
    TEST_ASSERT_FALSE(badPin28.begin());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::AckExecStatus::INVALID_GPIO),
                            static_cast<uint8_t>(badPin28.applyCommand(true).execStatus));
    pole::RelayDriver badPin34(34, pole::RelayPolarity::ACTIVE_LOW);
    TEST_ASSERT_FALSE(badPin34.begin());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::AckExecStatus::INVALID_GPIO),
                            static_cast<uint8_t>(badPin34.applyCommand(true).execStatus));

    // 15 & 16: GPIO readback mismatch does not report success and does not persist desired ON state
    p1.relay().setConfig(26, pole::RelayPolarity::ACTIVE_HIGH);
    TEST_ASSERT_TRUE(p1.relay().begin());
    p1.relay().setSimulatedReadbackOverride(true, 0); // Pin stuck LOW while commanding ON
    cmdMgr.enqueueTargets({{kPole1Id, "P1"}}, 1, CommandScope::INDIVIDUAL, 2000);
    TEST_ASSERT_TRUE(cmdMgr.popNextReadyToSend(rec));
    TEST_ASSERT_TRUE(cmdMgr.markSent(rec.commandId, 2005));

    const mesh::MeshPacket cmdMismatch = buildRelayCmdPacket(gwCodec, {kPole1Id}, kPole1Id, kPole1Id, rec.commandId, rec.seq, 1);
    p1.onReceivePacket(cmdMismatch, -65, 9.0f, 2010);

    TEST_ASSERT_EQUAL_INT8(-1, p1.desiredRelayOn());
    TEST_ASSERT_EQUAL_UINT32(0, p1.lastExecutedSeq());
    TEST_ASSERT_EQUAL_UINT32(2, p1.relayExecFailCount());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::UNKNOWN),
                            static_cast<uint8_t>(p1.relay().currentState()));

    mesh::MeshPacket ackMismatch;
    TEST_ASSERT_TRUE(popFirstMsgType(p1, mesh::MeshMsgType::RELAY_ACK, ackMismatch));
    TEST_ASSERT_TRUE(gwCodec.openRelayAck(ackMismatch.payload, ackMismatch.payloadLen, ackMismatch.originId, ackMismatch.finalDestId, opened));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::AckExecStatus::GPIO_READBACK_MISMATCH), opened.execStatus);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::UNKNOWN), opened.actualRelayState);
    TEST_ASSERT_EQUAL_UINT8(0, opened.gpioReadback);

    TEST_ASSERT_TRUE(cmdMgr.onAckReceived(opened, 2020, updated, outcome));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::FAILED), static_cast<uint8_t>(updated.status));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::UNKNOWN),
                            static_cast<uint8_t>(updated.confirmedRelay));
}

// Scenarios 18, 19, 20:
// Duplicate identical command resends stored ACK without toggling twice;
// conflicting duplicate and stale SEQ rejected.
void test_duplicate_conflicting_and_stale_command_handling() {
    security::MemoryNonceStore gwNonce, p1Nonce;
    security::SecureMeshCodec gwCodec;
    gwCodec.setNonceStore(&gwNonce);
    TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kSharedKeyHex, mesh::kGatewayNodeId));

    pole::PoleMeshNode p1(kPole1Id);
    p1.setNonceStore(&p1Nonce);
    TEST_ASSERT_TRUE(p1.provisionNewMeshKeyHex(kSharedKeyHex, 1));
    p1.relay().setConfig(26, pole::RelayPolarity::ACTIVE_LOW);
    TEST_ASSERT_TRUE(p1.relay().begin());
    attachDirectToGateway(p1, 1000);
    mesh::MeshPacket discard;
    while (p1.popTxPacket(discard)) {}

    // Execute commandId=10, seq=2, action=ON -> succeeds
    const mesh::MeshPacket cmd1 = buildRelayCmdPacket(gwCodec, {kPole1Id}, kPole1Id, kPole1Id, 10, 2, 1);
    p1.onReceivePacket(cmd1, -65, 9.0f, 1100);
    TEST_ASSERT_EQUAL_UINT32(1, p1.relayExecSuccessCount());
    TEST_ASSERT_EQUAL_UINT8(0, p1.relay().readbackLevel());
    mesh::MeshPacket ack1;
    TEST_ASSERT_TRUE(popFirstMsgType(p1, mesh::MeshMsgType::RELAY_ACK, ack1));

    // 18. Retransmit identical command (cmdId=10, seq=2, action=ON, new packetId) ->
    // resends stored OK/ON ACK WITHOUT re-executing relay!
    const mesh::MeshPacket dupCmd = buildRelayCmdPacket(gwCodec, {kPole1Id}, kPole1Id, kPole1Id, 10, 2, 1);
    p1.onReceivePacket(dupCmd, -65, 9.0f, 1200);
    TEST_ASSERT_EQUAL_UINT32(1, p1.relayExecSuccessCount()); // Did NOT execute twice
    TEST_ASSERT_EQUAL_UINT32(2, p1.ackSentCount());          // Resent ACK
    mesh::MeshPacket ackDup;
    TEST_ASSERT_TRUE(popFirstMsgType(p1, mesh::MeshMsgType::RELAY_ACK, ackDup));
    security::RelayAckPlain openedDup;
    TEST_ASSERT_TRUE(gwCodec.openRelayAck(ackDup.payload, ackDup.payloadLen, ackDup.originId, ackDup.finalDestId, openedDup));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::AckExecStatus::OK), openedDup.execStatus);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::ON), openedDup.actualRelayState);

    // 19. Conflicting duplicate (same cmdId=10, seq=2, different action=OFF) -> REJECTED_STALE_SEQ
    const mesh::MeshPacket conflictCmd = buildRelayCmdPacket(gwCodec, {kPole1Id}, kPole1Id, kPole1Id, 10, 2, 0);
    p1.onReceivePacket(conflictCmd, -65, 9.0f, 1300);
    TEST_ASSERT_EQUAL_UINT32(1, p1.staleSeqRejectCount());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::ON),
                            static_cast<uint8_t>(p1.relay().currentState()));
    mesh::MeshPacket ackConflict;
    TEST_ASSERT_TRUE(popFirstMsgType(p1, mesh::MeshMsgType::RELAY_ACK, ackConflict));
    security::RelayAckPlain openedConflict;
    TEST_ASSERT_TRUE(gwCodec.openRelayAck(ackConflict.payload, ackConflict.payloadLen, ackConflict.originId, ackConflict.finalDestId, openedConflict));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::AckExecStatus::REJECTED_STALE_SEQ), openedConflict.execStatus);

    // 20. Stale SEQ=1 (< 2) -> rejected
    const mesh::MeshPacket staleCmd = buildRelayCmdPacket(gwCodec, {kPole1Id}, kPole1Id, kPole1Id, 11, 1, 0);
    p1.onReceivePacket(staleCmd, -65, 9.0f, 1400);
    TEST_ASSERT_EQUAL_UINT32(2, p1.staleSeqRejectCount());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::ON),
                            static_cast<uint8_t>(p1.relay().currentState()));
}

// Scenarios 22, 23:
// TX queue-full retains the exact original encrypted RELAY_ACK packet (no re-encryption/nonce reuse),
// and parent unavailable does not fabricate an ACK.
void test_ack_queue_full_retention_and_parent_unavailable() {
    security::MemoryNonceStore gwNonce, p1Nonce, p2Nonce;
    security::SecureMeshCodec gwCodec;
    gwCodec.setNonceStore(&gwNonce);
    TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kSharedKeyHex, mesh::kGatewayNodeId));

    pole::PoleMeshNode p1(kPole1Id);
    pole::PoleMeshNode p2(kPole2Id);
    p1.setNonceStore(&p1Nonce);
    p2.setNonceStore(&p2Nonce);
    TEST_ASSERT_TRUE(p1.provisionNewMeshKeyHex(kSharedKeyHex, 1));
    TEST_ASSERT_TRUE(p2.provisionNewMeshKeyHex(kSharedKeyHex, 1));
    p2.relay().setConfig(26, pole::RelayPolarity::ACTIVE_HIGH);
    TEST_ASSERT_TRUE(p2.relay().begin());

    // 23. Parent unavailable: P2 receives command directly without any selected parent
    const mesh::MeshPacket noParentCmd = buildRelayCmdPacket(gwCodec, {kPole2Id}, kPole2Id, kPole2Id, 1, 1, 1);
    p2.onReceivePacket(noParentCmd, -65, 9.0f, 500);
    TEST_ASSERT_EQUAL_UINT32(1, p2.relayParentUnavailableCount());
    TEST_ASSERT_EQUAL_UINT32(0, p2.ackSentCount());
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(p2.txQueueSize()));

    // Attach P1->GW, P2->P1
    attachDirectToGateway(p1, 1000);
    attachIndirectViaParent(p2, p1, 1000);
    mesh::MeshPacket discard;
    while (p2.popTxPacket(discard)) {}

    // 22. Saturate P2's TX queue (kMaxTxQueueSize = 32) using high-priority packets via neighbor forwarding
    for (uint32_t i = 0; i < pole::PoleMeshNode::kMaxTxQueueSize; ++i) {
        mesh::MeshPacket filler{};
        filler.msgType     = mesh::MeshMsgType::RELAY_ACK;
        filler.originId    = kOtherId;
        filler.finalDestId = mesh::kGatewayNodeId;
        filler.prevHopId   = kOtherId;
        filler.nextHopId   = kPole2Id;
        filler.packetId    = 7000 + i;
        filler.hopCount    = 0;
        filler.maxHops     = mesh::kMaxMeshHops;
        filler.payloadLen  = 4;
        p2.onReceivePacket(filler, -65, 9.0f, 1100);
    }
    TEST_ASSERT_EQUAL_UINT32(pole::PoleMeshNode::kMaxTxQueueSize, static_cast<uint32_t>(p2.txQueueSize()));

    const uint64_t nonceBefore = p2.securityCodec().nonceManager().nextCounter();
    const mesh::MeshPacket fullCmd = buildRelayCmdPacket(gwCodec, {kPole2Id}, kPole2Id, kPole2Id, 2, 2, 1);
    p2.onReceivePacket(fullCmd, -65, 9.0f, 1200);

    // Nonce allocated once for sealing ACK; queue was full -> retained in pendingRelayAcks_
    TEST_ASSERT_EQUAL_UINT64(nonceBefore + 1, p2.securityCodec().nonceManager().nextCounter());
    TEST_ASSERT_EQUAL_UINT32(1, p2.relayAckQueueFullCount());
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(p2.pendingRelayAckCount()));
    TEST_ASSERT_EQUAL_UINT32(0, p2.ackSentCount());

    // Drain 1 filler packet from txQueue_, then tick() -> retries exact same encrypted packet WITHOUT consuming another nonce!
    mesh::MeshPacket drained;
    TEST_ASSERT_TRUE(p2.popTxPacket(drained));
    p2.tick(1300);

    TEST_ASSERT_EQUAL_UINT64(nonceBefore + 1, p2.securityCodec().nonceManager().nextCounter());
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(p2.pendingRelayAckCount()));
    TEST_ASSERT_EQUAL_UINT32(1, p2.ackSentCount());
    TEST_ASSERT_EQUAL_UINT32(1, p2.relayAckQueueSuccessCount());

    // Drain remaining fillers and inspect our retained ACK packet
    mesh::MeshPacket retainedAck;
    bool foundAck = false;
    while (p2.popTxPacket(drained)) {
        if (drained.msgType == mesh::MeshMsgType::RELAY_ACK && drained.originId == kPole2Id) {
            retainedAck = drained;
            foundAck = true;
        }
    }
    TEST_ASSERT_TRUE(foundAck);
    security::RelayAckPlain openedAck;
    TEST_ASSERT_TRUE(gwCodec.openRelayAck(retainedAck.payload, retainedAck.payloadLen,
                                          retainedAck.originId, retainedAck.finalDestId, openedAck));
    TEST_ASSERT_EQUAL_UINT32(2, openedAck.commandId);
    TEST_ASSERT_EQUAL_UINT32(2, openedAck.seq);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::AckExecStatus::OK), openedAck.execStatus);
}

// Scenarios 24, 25, 27, 28, 29, 31:
// Multi-hop ACK via intermediate Pole (unmodified payload), Gateway ACK validation,
// wrong ACK Pole ID / wrong command ID / wrong SEQ rejections, and missing ACK timeout reporting.
void test_multihop_ack_forwarding_and_gateway_validation() {
    security::MemoryNonceStore gwNonce, p1Nonce, p2Nonce;
    security::SecureMeshCodec gwCodec;
    gwCodec.setNonceStore(&gwNonce);
    TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kSharedKeyHex, mesh::kGatewayNodeId));

    pole::PoleMeshNode p1(kPole1Id);
    pole::PoleMeshNode p2(kPole2Id);
    p1.setNonceStore(&p1Nonce);
    p2.setNonceStore(&p2Nonce);
    TEST_ASSERT_TRUE(p1.provisionNewMeshKeyHex(kSharedKeyHex, 1));
    TEST_ASSERT_TRUE(p2.provisionNewMeshKeyHex(kSharedKeyHex, 1));
    p2.relay().setConfig(26, pole::RelayPolarity::ACTIVE_HIGH);
    TEST_ASSERT_TRUE(p2.relay().begin());

    attachDirectToGateway(p1, 1000);
    attachIndirectViaParent(p2, p1, 1000);
    mesh::MeshPacket discard;
    while (p1.popTxPacket(discard)) {}
    while (p2.popTxPacket(discard)) {}

    CommandManager cmdMgr;
    cmdMgr.enqueueTargets({{kPole2Id, "P2"}}, 1, CommandScope::INDIVIDUAL, 1500);
    PoleCommandRecord rec;
    TEST_ASSERT_TRUE(cmdMgr.popNextReadyToSend(rec));
    TEST_ASSERT_TRUE(cmdMgr.markSent(rec.commandId, 1505));

    // Send via P1 -> P2
    const mesh::MeshPacket cmdPkt = buildRelayCmdPacket(gwCodec, {kPole1Id, kPole2Id}, kPole2Id, kPole2Id, rec.commandId, rec.seq, 1);
    p1.onReceivePacket(cmdPkt, -62, 9.5f, 1510);
    mesh::MeshPacket downHop;
    TEST_ASSERT_TRUE(popFirstMsgType(p1, mesh::MeshMsgType::RELAY_CMD, downHop));
    p2.onReceivePacket(downHop, -68, 8.0f, 1520);

    // P2 emits ACK -> P1 forwards upstream without altering authenticated payload
    mesh::MeshPacket p2Ack;
    TEST_ASSERT_TRUE(popFirstMsgType(p2, mesh::MeshMsgType::RELAY_ACK, p2Ack));
    p1.onReceivePacket(p2Ack, -68, 8.0f, 1530);
    mesh::MeshPacket gwAck;
    TEST_ASSERT_TRUE(popFirstMsgType(p1, mesh::MeshMsgType::RELAY_ACK, gwAck));

    TEST_ASSERT_EQUAL_UINT64(kPole2Id, gwAck.originId);
    TEST_ASSERT_EQUAL_UINT64(mesh::kGatewayNodeId, gwAck.finalDestId);
    TEST_ASSERT_EQUAL_UINT64(kPole1Id, gwAck.prevHopId);
    TEST_ASSERT_EQUAL_UINT64(mesh::kGatewayNodeId, gwAck.nextHopId);
    TEST_ASSERT_EQUAL_UINT8(p2Ack.payloadLen, gwAck.payloadLen);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(p2Ack.payload, gwAck.payload, p2Ack.payloadLen);

    security::RelayAckPlain opened;
    TEST_ASSERT_TRUE(gwCodec.openRelayAck(gwAck.payload, gwAck.payloadLen, gwAck.originId, gwAck.finalDestId, opened));

    // 27. Wrong ACK Pole ID rejected
    security::RelayAckPlain badPole = opened;
    badPole.poleId = kOtherId;
    PoleCommandRecord updated;
    AckMatchOutcome outcome;
    TEST_ASSERT_FALSE(cmdMgr.onAckReceived(badPole, 1540, updated, outcome));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(AckMatchOutcome::POLE_ID_MISMATCH), static_cast<uint8_t>(outcome));

    // 28. Wrong command ID rejected
    security::RelayAckPlain badCmd = opened;
    badCmd.commandId = 9999;
    TEST_ASSERT_FALSE(cmdMgr.onAckReceived(badCmd, 1540, updated, outcome));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(AckMatchOutcome::UNKNOWN_COMMAND_ID), static_cast<uint8_t>(outcome));

    // 29. Wrong SEQ rejected
    security::RelayAckPlain badSeq = opened;
    badSeq.seq = 999;
    TEST_ASSERT_FALSE(cmdMgr.onAckReceived(badSeq, 1540, updated, outcome));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(AckMatchOutcome::SEQ_MISMATCH), static_cast<uint8_t>(outcome));

    // Genuine ACK matches and completes
    TEST_ASSERT_TRUE(cmdMgr.onAckReceived(opened, 1550, updated, outcome));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(AckMatchOutcome::MATCHED), static_cast<uint8_t>(outcome));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::CONFIRMED_ON), static_cast<uint8_t>(updated.status));

    // 31. Missing ACK remains clearly identified as physical state unknown on timeout
    cmdMgr.enqueueTargets({{kPole2Id, "P2"}}, 0, CommandScope::INDIVIDUAL, 2000);
    PoleCommandRecord recTo;
    TEST_ASSERT_TRUE(cmdMgr.popNextReadyToSend(recTo));
    TEST_ASSERT_TRUE(cmdMgr.markSent(recTo.commandId, 2005));
    const auto timeouts = cmdMgr.checkTimeouts(10100, 8000);
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(timeouts.size()));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::TIMEOUT), static_cast<uint8_t>(timeouts[0].status));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::UNKNOWN),
                            static_cast<uint8_t>(timeouts[0].confirmedRelay));
    TEST_ASSERT_EQUAL_UINT8(0xFF, timeouts[0].gpioReadback);
    TEST_ASSERT_TRUE(timeouts[0].detail.find("physical relay state unknown") != std::string::npos);
}

int main(int argc, char** argv) {
    UNITY_BEGIN();
    RUN_TEST(test_authenticated_on_off_and_fingerprint_match);
    RUN_TEST(test_security_and_envelope_rejections);
    RUN_TEST(test_relay_polarity_gpio26_safety_and_readback_mismatch);
    RUN_TEST(test_duplicate_conflicting_and_stale_command_handling);
    RUN_TEST(test_ack_queue_full_retention_and_parent_unavailable);
    RUN_TEST(test_multihop_ack_forwarding_and_gateway_validation);
    return UNITY_END();
}
