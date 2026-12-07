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
    TEST_ASSERT_TRUE(updated.detail.find("relay polarity unconfirmed; GPIO26 not activated") != std::string::npos);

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
    TEST_ASSERT_TRUE(updated.detail.find("GPIO26 output could not be verified") != std::string::npos);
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

// Phase B/F/G scenarios 2-7, 11-14, 33:
// Gateway bounded retry lifecycle, airtime-aware per-hop timeouts, fresh outer packetId & NonceManager IV,
// lost command / lost ACK recovery, supersession of RETRY_PENDING, late ACK completion,
// retry exhaustion timeout message, and dispatched SEQ persistence across reboot.
void test_gateway_bounded_retry_supersession_and_airtime_timeouts() {
    // Airtime-aware timeout grows with hop count
    const uint32_t t1 = CommandManager::calculateAttemptTimeoutMs(1);
    const uint32_t t3 = CommandManager::calculateAttemptTimeoutMs(3);
    TEST_ASSERT_TRUE(t1 >= 2000 && t1 <= 8000);
    TEST_ASSERT_TRUE(t3 > t1 && t3 <= 8000);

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

    PoleRegistry reg;
    mesh::DiscoveryReportPayload rpt{};
    rpt.poleId = kPole1Id; rpt.selectedParentId = mesh::kGatewayNodeId; rpt.hopCount = 1; rpt.parentLinkScore = 95;
    reg.onDiscoveryReport(rpt, 1000);
    std::string err;
    TEST_ASSERT_TRUE(reg.registerPendingPole(kPole1Id, "P1", "Main Rd", mesh::kGatewayNodeId, 10, err));

    CommandManager cmdMgr;
    const auto b1 = cmdMgr.enqueueTargets({{kPole1Id, "P1"}}, 1, CommandScope::INDIVIDUAL, 2000);
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(b1.queuedCount));

    // Attempt 1: Gateway sends initial packet (SEQ=1) -> simulate LOST command packet (not delivered to p1)
    PoleCommandRecord rec;
    TEST_ASSERT_TRUE(cmdMgr.popNextReadyToSend(rec, 2010));
    TEST_ASSERT_TRUE(reg.recordDispatchedCmdSeq(rec.targetPoleId, rec.seq));
    TEST_ASSERT_EQUAL_UINT32(1, reg.find(kPole1Id)->lastCmdSeq); // SEQ persisted even before ACK
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::UNKNOWN),
                            reg.find(kPole1Id)->confirmedRelayState);

    const uint64_t nonceBefore1 = gwCodec.nonceManager().nextCounter();
    const mesh::MeshPacket pkt1 = buildRelayCmdPacket(gwCodec, {kPole1Id}, kPole1Id, kPole1Id, rec.commandId, rec.seq, rec.action);
    TEST_ASSERT_EQUAL_UINT64(nonceBefore1 + 1, gwCodec.nonceManager().nextCounter());
    TEST_ASSERT_TRUE(cmdMgr.markSent(rec.commandId, 2010, 1, t1));

    // Before attemptTimeoutMs expires -> neither retry nor timeout!
    std::vector<PoleCommandRecord> retryScheduled, timedOut;
    cmdMgr.evaluateRetriesAndTimeouts(2010 + t1 - 10, retryScheduled, timedOut);
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(retryScheduled.size()));
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(timedOut.size()));

    // After attemptTimeoutMs -> retry #1 scheduled (not timeout yet!)
    const uint32_t tRetryCheck = 2010 + t1;
    cmdMgr.evaluateRetriesAndTimeouts(tRetryCheck, retryScheduled, timedOut);
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(retryScheduled.size()));
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(timedOut.size()));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::RETRY_PENDING),
                            static_cast<uint8_t>(cmdMgr.findByCommandId(rec.commandId)->status));

    // Before backoff expires, popNextReadyToSend returns false; once backoff expires, it returns same cmdId & SEQ
    PoleCommandRecord retryRec;
    TEST_ASSERT_FALSE(cmdMgr.popNextReadyToSend(retryRec, tRetryCheck + 10));
    const uint32_t tRetryPop = retryScheduled[0].nextRetryAtMs;
    TEST_ASSERT_TRUE(cmdMgr.popNextReadyToSend(retryRec, tRetryPop));
    TEST_ASSERT_EQUAL_UINT32(rec.commandId, retryRec.commandId);
    TEST_ASSERT_EQUAL_UINT32(rec.seq, retryRec.seq);
    TEST_ASSERT_EQUAL_UINT8(1, retryRec.attemptCount);

    // Attempt 2: fresh outer packetId & fresh NonceManager IV -> delivered to Pole, but first ACK is LOST!
    const mesh::MeshPacket pkt2 = buildRelayCmdPacket(gwCodec, {kPole1Id}, kPole1Id, kPole1Id, retryRec.commandId, retryRec.seq, retryRec.action);
    TEST_ASSERT_NOT_EQUAL(pkt1.packetId, pkt2.packetId);
    TEST_ASSERT_EQUAL_UINT64(nonceBefore1 + 2, gwCodec.nonceManager().nextCounter());
    TEST_ASSERT_TRUE(cmdMgr.markSent(retryRec.commandId, tRetryPop, 1, t1));

    p1.onReceivePacket(pkt2, -62, 9.0f, tRetryPop + 20);
    TEST_ASSERT_EQUAL_UINT32(1, p1.relayExecSuccessCount());
    TEST_ASSERT_EQUAL_UINT8(0, p1.relay().readbackLevel()); // ACTIVE_LOW ON -> LOW
    mesh::MeshPacket lostAck;
    TEST_ASSERT_TRUE(popFirstMsgType(p1, mesh::MeshMsgType::RELAY_ACK, lostAck)); // Drop this ACK!

    // Attempt 2 times out -> Attempt 3 (final retry) scheduled, delivered to Pole -> Pole recognizes duplicate,
    // does NOT toggle GPIO twice, resends authenticated ACK -> Gateway verifies & completes CONFIRMED_ON!
    const uint32_t tRetry2Check = tRetryPop + t1;
    cmdMgr.evaluateRetriesAndTimeouts(tRetry2Check, retryScheduled, timedOut);
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(retryScheduled.size()));
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(timedOut.size()));

    const uint32_t tRetry2Pop = retryScheduled[0].nextRetryAtMs;
    TEST_ASSERT_TRUE(cmdMgr.popNextReadyToSend(retryRec, tRetry2Pop));
    const mesh::MeshPacket pkt3 = buildRelayCmdPacket(gwCodec, {kPole1Id}, kPole1Id, kPole1Id, retryRec.commandId, retryRec.seq, retryRec.action);
    TEST_ASSERT_NOT_EQUAL(pkt2.packetId, pkt3.packetId);
    TEST_ASSERT_EQUAL_UINT64(nonceBefore1 + 3, gwCodec.nonceManager().nextCounter());
    TEST_ASSERT_TRUE(cmdMgr.markSent(retryRec.commandId, tRetry2Pop, 1, t1));

    p1.onReceivePacket(pkt3, -62, 9.0f, tRetry2Pop + 20);
    TEST_ASSERT_EQUAL_UINT32(1, p1.relayExecSuccessCount()); // Still 1: never executed twice!
    mesh::MeshPacket ack3;
    TEST_ASSERT_TRUE(popFirstMsgType(p1, mesh::MeshMsgType::RELAY_ACK, ack3));
    security::RelayAckPlain opened3;
    TEST_ASSERT_TRUE(gwCodec.openRelayAck(ack3.payload, ack3.payloadLen, ack3.originId, ack3.finalDestId, opened3));
    PoleCommandRecord updated;
    AckMatchOutcome outcome;
    TEST_ASSERT_TRUE(cmdMgr.onAckReceived(opened3, tRetry2Pop + 50, updated, outcome));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::CONFIRMED_ON), static_cast<uint8_t>(updated.status));
    TEST_ASSERT_TRUE(updated.detail.find("GPIO26 readback verified") != std::string::npos);

    // 11 & 12: New command supersedes RETRY_PENDING; superseded command is never retried!
    const auto bOld = cmdMgr.enqueueTargets({{kPole1Id, "P1"}}, 0, CommandScope::INDIVIDUAL, 20000);
    TEST_ASSERT_TRUE(cmdMgr.popNextReadyToSend(rec, 20010));
    TEST_ASSERT_TRUE(cmdMgr.markSent(rec.commandId, 20010, 1, t1));
    cmdMgr.evaluateRetriesAndTimeouts(20010 + t1, retryScheduled, timedOut);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::RETRY_PENDING),
                            static_cast<uint8_t>(cmdMgr.findByCommandId(bOld.commandIds[0])->status));
    const auto bNew = cmdMgr.enqueueTargets({{kPole1Id, "P1"}}, 1, CommandScope::INDIVIDUAL, 20020 + t1);
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(bNew.supersededCount));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::SUPERSEDED),
                            static_cast<uint8_t>(cmdMgr.findByCommandId(bOld.commandIds[0])->status));
    TEST_ASSERT_TRUE(cmdMgr.popNextReadyToSend(rec, 25000));
    TEST_ASSERT_EQUAL_UINT32(bNew.commandIds[0], rec.commandId); // Only new command pops

    // 14 & 33 & 13: Exhaust all 3 attempts -> final TIMEOUT reports "after 3 attempts" & UNKNOWN;
    // late valid ACK can still update a timed-out command when un-superseded.
    uint32_t simT = 25000;
    for (int att = 0; att < CommandManager::kDefaultMaxAttempts; ++att) {
        if (att > 0) {
            TEST_ASSERT_TRUE(cmdMgr.popNextReadyToSend(rec, simT));
        }
        TEST_ASSERT_TRUE(cmdMgr.markSent(rec.commandId, simT, 1, t1));
        simT += t1;
        cmdMgr.evaluateRetriesAndTimeouts(simT, retryScheduled, timedOut);
        if (att + 1 < CommandManager::kDefaultMaxAttempts) {
            TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(retryScheduled.size()));
            TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(timedOut.size()));
            simT = retryScheduled[0].nextRetryAtMs;
        } else {
            TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(retryScheduled.size()));
            TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(timedOut.size()));
            TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::TIMEOUT), static_cast<uint8_t>(timedOut[0].status));
            TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::UNKNOWN),
                                    static_cast<uint8_t>(timedOut[0].confirmedRelay));
            TEST_ASSERT_TRUE(timedOut[0].detail.find("after 3 attempts") != std::string::npos);
        }
    }

    // Late valid ACK arrives for timed-out command -> completes cleanly
    security::RelayAckPlain lateAck{kPole1Id, rec.commandId, rec.seq,
                                    static_cast<uint8_t>(security::AckExecStatus::OK),
                                    static_cast<uint8_t>(security::RelayOutputState::ON), 0, 1};
    TEST_ASSERT_TRUE(cmdMgr.onAckReceived(lateAck, simT + 100, updated, outcome));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::CONFIRMED_ON), static_cast<uint8_t>(updated.status));
}

// Phase C & D scenarios 16, 17, 18, 21:
// Pole local RF TX failure retains exact ACK and retries on backup parent with fresh outer packetId;
// Intermediate Pole queue-full retains upstream RELAY_ACK and forwards 3-hop ACK unmodified.
void test_pole_tx_fail_backup_parent_and_intermediate_queue_full_3hop() {
    constexpr uint64_t kP1bId = 0x1B1B1B1B1B1BULL;
    constexpr uint64_t kP3Id  = 0x333333333333ULL;

    security::MemoryNonceStore gwNonce, p1Nonce, p1bNonce, p2Nonce, p3Nonce;
    security::SecureMeshCodec gwCodec;
    gwCodec.setNonceStore(&gwNonce);
    TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kSharedKeyHex, mesh::kGatewayNodeId));

    pole::PoleMeshNode p1(kPole1Id);
    pole::PoleMeshNode p1b(kP1bId);
    pole::PoleMeshNode p2(kPole2Id);
    pole::PoleMeshNode p3(kP3Id);
    p1.setNonceStore(&p1Nonce);
    p1b.setNonceStore(&p1bNonce);
    p2.setNonceStore(&p2Nonce);
    p3.setNonceStore(&p3Nonce);
    TEST_ASSERT_TRUE(p1.provisionNewMeshKeyHex(kSharedKeyHex, 1));
    TEST_ASSERT_TRUE(p1b.provisionNewMeshKeyHex(kSharedKeyHex, 1));
    TEST_ASSERT_TRUE(p2.provisionNewMeshKeyHex(kSharedKeyHex, 1));
    TEST_ASSERT_TRUE(p3.provisionNewMeshKeyHex(kSharedKeyHex, 1));
    p3.relay().setConfig(26, pole::RelayPolarity::ACTIVE_HIGH);
    TEST_ASSERT_TRUE(p3.relay().begin());

    // Attach P1 (stronger) & P1B (backup) -> GW; P2 -> P1 (backup P1B); P3 -> P2 (3 hops!)
    mesh::MeshPacket gwB{};
    gwB.msgType = mesh::MeshMsgType::GATEWAY_BEACON;
    gwB.originId = mesh::kGatewayNodeId; gwB.prevHopId = mesh::kGatewayNodeId; gwB.packetId = gNextPktId++; gwB.maxHops = 1;
    mesh::GatewayBeaconPayload gbp{1};
    mesh::encodeGatewayBeacon(gbp, gwB.payload, sizeof(gwB.payload), gwB.payloadLen);
    p1.onReceivePacket(gwB, -60, 9.0f, 1000);
    p1b.onReceivePacket(gwB, -78, 5.0f, 1000);
    p1.tick(1000);
    p1b.tick(1000);

    mesh::MeshPacket tx;
    while (p1.popTxPacket(tx)) {
        if (tx.msgType == mesh::MeshMsgType::POLE_BEACON) p2.onReceivePacket(tx, -62, 8.5f, 1000);
    }
    while (p1b.popTxPacket(tx)) {
        if (tx.msgType == mesh::MeshMsgType::POLE_BEACON) p2.onReceivePacket(tx, -80, 4.0f, 1000);
    }
    p2.tick(1000);
    while (p2.popTxPacket(tx)) {
        if (tx.msgType == mesh::MeshMsgType::POLE_BEACON) p3.onReceivePacket(tx, -64, 8.0f, 1000);
    }
    p3.tick(1000);
    while (p3.popTxPacket(tx)) {}

    TEST_ASSERT_EQUAL_UINT64(kPole1Id, p2.primaryParentId());
    TEST_ASSERT_EQUAL_UINT64(kP1bId, p2.backupParentId());
    TEST_ASSERT_EQUAL_UINT64(kPole2Id, p3.primaryParentId());
    TEST_ASSERT_EQUAL_UINT8(3, p3.hopCount());

    // Send 3-hop command GW -> P1 -> P2 -> P3
    const mesh::MeshPacket cmd3 = buildRelayCmdPacket(gwCodec, {kPole1Id, kPole2Id, kP3Id}, kP3Id, kP3Id, 77, 1, 1);
    p1.onReceivePacket(cmd3, -60, 9.0f, 2000);
    mesh::MeshPacket hop1, hop2;
    TEST_ASSERT_TRUE(popFirstMsgType(p1, mesh::MeshMsgType::RELAY_CMD, hop1));
    p2.onReceivePacket(hop1, -62, 8.5f, 2010);
    TEST_ASSERT_TRUE(popFirstMsgType(p2, mesh::MeshMsgType::RELAY_CMD, hop2));
    p3.onReceivePacket(hop2, -64, 8.0f, 2020);

    TEST_ASSERT_EQUAL_UINT32(1, p3.relayExecSuccessCount());
    mesh::MeshPacket p3Ack;
    TEST_ASSERT_TRUE(popFirstMsgType(p3, mesh::MeshMsgType::RELAY_ACK, p3Ack));

    // 16: Simulate local radio TX failure on P3 -> P3 retains exact ciphertext and retries with fresh outer packetId!
    const uint32_t origAckPktId = p3Ack.packetId;
    const uint64_t p3NonceBefore = p3.securityCodec().nonceManager().nextCounter();
    p3.reportTxPacketCompleted(p3Ack, false, 2030);
    TEST_ASSERT_EQUAL_UINT32(1, p3.relayAckTxFailCount());
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(p3.pendingRelayAckCount()));

    p3.tick(2040);
    TEST_ASSERT_EQUAL_UINT64(p3NonceBefore, p3.securityCodec().nonceManager().nextCounter()); // Did NOT re-encrypt!
    TEST_ASSERT_EQUAL_UINT32(1, p3.relayAckRetryCount());
    mesh::MeshPacket p3AckRetry;
    TEST_ASSERT_TRUE(popFirstMsgType(p3, mesh::MeshMsgType::RELAY_ACK, p3AckRetry));
    TEST_ASSERT_NOT_EQUAL(origAckPktId, p3AckRetry.packetId);
    TEST_ASSERT_EQUAL_UINT8(p3Ack.payloadLen, p3AckRetry.payloadLen);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(p3Ack.payload, p3AckRetry.payload, p3Ack.payloadLen);

    // 17: Saturate intermediate P2's TX queue BEFORE P3's ACK arrives -> P2 retains upstream ACK!
    for (uint32_t i = 0; i < pole::PoleMeshNode::kMaxTxQueueSize; ++i) {
        mesh::MeshPacket filler{};
        filler.msgType     = mesh::MeshMsgType::RELAY_ACK;
        filler.originId    = kOtherId;
        filler.finalDestId = mesh::kGatewayNodeId;
        filler.prevHopId   = kOtherId;
        filler.nextHopId   = kPole2Id;
        filler.packetId    = 9000 + i;
        filler.maxHops     = mesh::kMaxMeshHops;
        filler.payloadLen  = 4;
        p2.onReceivePacket(filler, -65, 8.0f, 2050);
    }
    p2.onReceivePacket(p3AckRetry, -64, 8.0f, 2060);
    TEST_ASSERT_EQUAL_UINT32(1, p2.relayAckForwardQueueFullCount());
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(p2.pendingRelayAckCount()));

    // 18: Also fail P2's primary parent P1 so P2 fails over to Backup Parent P1B!
    p2.reportParentTxFailure(2070);
    p2.reportParentTxFailure(2080);
    p2.reportParentTxFailure(2090);
    TEST_ASSERT_EQUAL_UINT64(kP1bId, p2.primaryParentId());

    // Drain 1 filler from P2, tick -> P2 retries forwarded P3 ACK via new parent P1B -> P1B forwards -> GW verifies!
    TEST_ASSERT_TRUE(p2.popTxPacket(tx));
    p2.tick(2100);
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(p2.pendingRelayAckCount()));
    TEST_ASSERT_EQUAL_UINT32(1, p2.relayAckRetryCount());

    mesh::MeshPacket p2FwdAck;
    bool foundP3Ack = false;
    while (p2.popTxPacket(tx)) {
        if (tx.msgType == mesh::MeshMsgType::RELAY_ACK && tx.originId == kP3Id) {
            p2FwdAck = tx;
            foundP3Ack = true;
        }
    }
    TEST_ASSERT_TRUE(foundP3Ack);
    TEST_ASSERT_EQUAL_UINT64(kP1bId, p2FwdAck.nextHopId);

    p1b.onReceivePacket(p2FwdAck, -80, 4.0f, 2110);
    mesh::MeshPacket gwAck;
    TEST_ASSERT_TRUE(popFirstMsgType(p1b, mesh::MeshMsgType::RELAY_ACK, gwAck));
    TEST_ASSERT_EQUAL_UINT64(mesh::kGatewayNodeId, gwAck.nextHopId);
    TEST_ASSERT_EQUAL_UINT64(kP3Id, gwAck.originId);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(p3Ack.payload, gwAck.payload, p3Ack.payloadLen);

    security::RelayAckPlain opened;
    TEST_ASSERT_TRUE(gwCodec.openRelayAck(gwAck.payload, gwAck.payloadLen, gwAck.originId, gwAck.finalDestId, opened));
    TEST_ASSERT_EQUAL_UINT64(kP3Id, opened.poleId);
    TEST_ASSERT_EQUAL_UINT32(77, opened.commandId);
    TEST_ASSERT_EQUAL_UINT32(1, opened.seq);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::AckExecStatus::OK), opened.execStatus);
    TEST_ASSERT_EQUAL_UINT8(1, opened.gpioReadback);
}

int main(int argc, char** argv) {
    UNITY_BEGIN();
    RUN_TEST(test_authenticated_on_off_and_fingerprint_match);
    RUN_TEST(test_security_and_envelope_rejections);
    RUN_TEST(test_relay_polarity_gpio26_safety_and_readback_mismatch);
    RUN_TEST(test_duplicate_conflicting_and_stale_command_handling);
    RUN_TEST(test_ack_queue_full_retention_and_parent_unavailable);
    RUN_TEST(test_multihop_ack_forwarding_and_gateway_validation);
    RUN_TEST(test_gateway_bounded_retry_supersession_and_airtime_timeouts);
    RUN_TEST(test_pole_tx_fail_backup_parent_and_intermediate_queue_full_3hop);
    return UNITY_END();
}
