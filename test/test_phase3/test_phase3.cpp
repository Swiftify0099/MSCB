#include <unity.h>

#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "command_manager.h"
#include "mesh_protocol.h"
#include "pole_mesh_node.h"
#include "pole_registry.h"
#include "relay_driver.h"
#include "secure_mesh.h"
#include "telegram_router.h"

using namespace mscb;

void setUp() {}
void tearDown() {}

namespace {
constexpr char kTestAesKeyHex[] = "00112233445566778899AABBCCDDEEFF";
constexpr char kWrongAesKeyHex[] = "FFEEDDCCBBAA99887766554433221100";
} // namespace

void test_aes128_gcm_nist_test_vectors() {
    // NIST SP 800-38D Test Case 4 (Key=feffe992..., IV=cafebabefacedbaddecaf888, Plaintext 60B, AAD 20B)
    const uint8_t key[16] = {
        0xfe,0xff,0xe9,0x92,0x86,0x65,0x73,0x1c,0x6d,0x6a,0x8f,0x94,0x67,0x30,0x83,0x08
    };
    const uint8_t iv[12] = {
        0xca,0xfe,0xba,0xbe,0xfa,0xce,0xdb,0xad,0xde,0xca,0xf8,0x88
    };
    const uint8_t plain[60] = {
        0xd9,0x31,0x32,0x25,0xf8,0x84,0x06,0xe5,0xa5,0x59,0x09,0xc5,0xaf,0xf5,0x26,0x9a,
        0x86,0xa7,0xa9,0x53,0x15,0x34,0xf7,0xda,0x2e,0x4c,0x30,0x3d,0x8a,0x31,0x8a,0x72,
        0x1c,0x3c,0x0c,0x95,0x95,0x68,0x09,0x53,0x2f,0xcf,0x0e,0x24,0x49,0xa6,0xb5,0x25,
        0xb1,0x6a,0xed,0xf5,0xaa,0x0d,0xe6,0x57,0xba,0x63,0x7b,0x39
    };
    const uint8_t aad[20] = {
        0xfe,0xed,0xfa,0xce,0xde,0xad,0xbe,0xef,0xfe,0xed,0xfa,0xce,0xde,0xad,0xbe,0xef,
        0xab,0xad,0xda,0xd2
    };
    const uint8_t expectedCipher[60] = {
        0x42,0x83,0x1e,0xc2,0x21,0x77,0x74,0x24,0x4b,0x72,0x21,0xb7,0x84,0xd0,0xd4,0x9c,
        0xe3,0xaa,0x21,0x2f,0x2c,0x02,0xa4,0xe0,0x35,0xc1,0x7e,0x23,0x29,0xac,0xa1,0x2e,
        0x21,0xd5,0x14,0xb2,0x54,0x66,0x93,0x1c,0x7d,0x8f,0x6a,0x5a,0xac,0x84,0xaa,0x05,
        0x1b,0xa3,0x0b,0x39,0x6a,0x0a,0xac,0x97,0x3d,0x58,0xe0,0x91
    };
    const uint8_t expectedTag[16] = {
        0x5b,0xc9,0x4f,0xbc,0x32,0x21,0xa5,0xdb,0x94,0xfa,0xe9,0x5a,0xe7,0x12,0x1a,0x47
    };

    security::SecureMeshCodec codec;
    TEST_ASSERT_TRUE(codec.setKey(key));

    uint8_t cipher[60]{};
    uint8_t tag[16]{};
    TEST_ASSERT_TRUE(codec.encryptGcm(iv, aad, sizeof(aad), plain, sizeof(plain), cipher, tag));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expectedCipher, cipher, sizeof(expectedCipher));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expectedTag, tag, sizeof(expectedTag));

    uint8_t dec[60]{};
    TEST_ASSERT_TRUE(codec.decryptGcm(iv, aad, sizeof(aad), cipher, sizeof(cipher), tag, dec));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(plain, dec, sizeof(plain));

    // Bit-flip tamper must fail authentication
    uint8_t badTag[16];
    std::memcpy(badTag, tag, 16);
    badTag[0] ^= 0x01;
    TEST_ASSERT_FALSE(codec.decryptGcm(iv, aad, sizeof(aad), cipher, sizeof(cipher), badTag, dec));
}

void test_relay_gpio_and_polarity_enforcement() {
    // GPIO 28 is invalid on ESP32 DevKit; GPIO 26 is valid
    TEST_ASSERT_TRUE(pole::RelayDriver::isValidEsp32OutputGpio(26));
    TEST_ASSERT_FALSE(pole::RelayDriver::isValidEsp32OutputGpio(28));

    // Unconfirmed polarity refuses to drive output
    pole::RelayDriver unconf(26, pole::RelayPolarity::UNCONFIRMED);
    TEST_ASSERT_FALSE(unconf.begin());
    const auto r0 = unconf.applyCommand(true);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::AckExecStatus::RELAY_UNCONFIGURED),
                            static_cast<uint8_t>(r0.execStatus));

    // Invalid GPIO 28 rejected
    pole::RelayDriver badPin(28, pole::RelayPolarity::ACTIVE_HIGH);
    TEST_ASSERT_FALSE(badPin.begin());
    const auto r1 = badPin.applyCommand(true);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::AckExecStatus::INVALID_GPIO),
                            static_cast<uint8_t>(r1.execStatus));

    // Active-High verified
    pole::RelayDriver activeHigh(26, pole::RelayPolarity::ACTIVE_HIGH);
    TEST_ASSERT_TRUE(activeHigh.begin());
    auto onRes = activeHigh.applyCommand(true);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::AckExecStatus::OK), static_cast<uint8_t>(onRes.execStatus));
    TEST_ASSERT_EQUAL_UINT8(1, onRes.gpioReadback);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::ON), static_cast<uint8_t>(onRes.relayState));

    // Active-Low verified (ON -> LOW, OFF -> HIGH)
    pole::RelayDriver activeLow(26, pole::RelayPolarity::ACTIVE_LOW);
    TEST_ASSERT_TRUE(activeLow.begin());
    auto onLow = activeLow.applyCommand(true);
    TEST_ASSERT_EQUAL_UINT8(0, onLow.gpioReadback);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::ON), static_cast<uint8_t>(onLow.relayState));
    auto offLow = activeLow.applyCommand(false);
    TEST_ASSERT_EQUAL_UINT8(1, offLow.gpioReadback);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::OFF), static_cast<uint8_t>(offLow.relayState));
}

void test_telegram_directory_and_nested_pole_control() {
    PoleRegistry reg;
    std::string err;

    auto addActive = [&](uint64_t id, const std::string& name, const std::string& loc, uint64_t parent) {
        mesh::DiscoveryReportPayload rpt{};
        rpt.poleId = id;
        rpt.selectedParentId = parent;
        rpt.hopCount = (parent == mesh::kGatewayNodeId) ? 1 : 2;
        rpt.parentLinkScore = 88;
        reg.onDiscoveryReport(rpt, 1000);
        TEST_ASSERT_TRUE(reg.registerPendingPole(id, name, loc, parent, 10, err));
    };

    const uint64_t pA = 0xAAAA00000001ULL;
    const uint64_t pC = 0xCCCC00000002ULL;
    const uint64_t pE = 0xEEEE00000003ULL;
    const uint64_t pB = 0xBBBB00000004ULL;
    const uint64_t pPending = 0x999900000005ULL;
    const uint64_t pDeleted = 0x888800000006ULL;

    addActive(pA, "Pole-A", "Gate 1", mesh::kGatewayNodeId);
    addActive(pC, "Pole-C", "Lane 1", pA);
    addActive(pE, "Pole-E", "Lane 2", pA);
    addActive(pB, "Pole-B", "Gate 2", mesh::kGatewayNodeId);

    // Pending and Deleted Poles MUST NOT appear in Active Directory
    mesh::DiscoveryReportPayload rP{};
    rP.poleId = pPending;
    rP.selectedParentId = mesh::kGatewayNodeId;
    rP.hopCount = 1;
    reg.onDiscoveryReport(rP, 1000);

    addActive(pDeleted, "Pole-Del", "Old", mesh::kGatewayNodeId);
    TEST_ASSERT_TRUE(reg.deletePole(pDeleted, 20, err));

    TelegramRouter router;
    RouterInputContext ctx;
    ctx.authorizedAdminChatId = "10001";
    ctx.poles = reg.all();

    const auto dir = router.handleIncoming("10001", "cmd:poles:0", true, ctx);
    TEST_ASSERT_TRUE(dir.inlineKeyboardJson.find("Pole-A") != std::string::npos);
    TEST_ASSERT_TRUE(dir.inlineKeyboardJson.find("Pole-B") != std::string::npos);
    TEST_ASSERT_TRUE(dir.inlineKeyboardJson.find("Pole-C") != std::string::npos);
    TEST_ASSERT_TRUE(dir.inlineKeyboardJson.find("Pole-E") != std::string::npos);
    TEST_ASSERT_TRUE(dir.inlineKeyboardJson.find("Pole-Del") == std::string::npos);
    TEST_ASSERT_TRUE(dir.inlineKeyboardJson.find("999900000005") == std::string::npos);

    // Open Pole A management menu -> shows Pole A ON/OFF, Pole C, Pole E, and All Under Pole A ON/OFF
    const auto menuA = router.handleIncoming("10001", "av:AAAA00000001", true, ctx);
    TEST_ASSERT_TRUE(menuA.inlineKeyboardJson.find("ao:AAAA00000001") != std::string::npos);
    TEST_ASSERT_TRUE(menuA.inlineKeyboardJson.find("af:AAAA00000001") != std::string::npos);
    TEST_ASSERT_TRUE(menuA.inlineKeyboardJson.find("bo:AAAA00000001") != std::string::npos);
    TEST_ASSERT_TRUE(menuA.inlineKeyboardJson.find("bf:AAAA00000001") != std::string::npos);
    TEST_ASSERT_TRUE(menuA.inlineKeyboardJson.find("Pole-C") != std::string::npos);
    TEST_ASSERT_TRUE(menuA.inlineKeyboardJson.find("Pole-E") != std::string::npos);
    TEST_ASSERT_TRUE(menuA.inlineKeyboardJson.find("Pole-B") == std::string::npos);

    // Clicking Branch ON emits BRANCH_ON for Pole A
    const auto branchOn = router.handleIncoming("10001", "bo:AAAA00000001", true, ctx);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(RouterActionType::BRANCH_ON),
                            static_cast<uint8_t>(branchOn.action));
    TEST_ASSERT_EQUAL_UINT64(pA, branchOn.targetPoleId);

    // Descendants check
    const auto descA = reg.getDescendantsOf(pA, true);
    TEST_ASSERT_EQUAL_UINT32(2, static_cast<uint32_t>(descA.size()));
}

void test_latest_command_supersession_replay_rejection_and_end_to_end_ack() {
    // Build 2-hop topology: Gateway -> Parent (P1) -> Indirect Child (P2)
    const uint64_t p1Id = 0x111111111111ULL;
    const uint64_t p2Id = 0x222222222222ULL;

    PoleRegistry reg;
    std::string err;
    mesh::DiscoveryReportPayload r1{};
    r1.poleId = p1Id; r1.selectedParentId = mesh::kGatewayNodeId; r1.hopCount = 1; r1.parentLinkScore = 90;
    reg.onDiscoveryReport(r1, 100);
    TEST_ASSERT_TRUE(reg.registerPendingPole(p1Id, "P1", "Rd 1", mesh::kGatewayNodeId, 10, err));

    mesh::DiscoveryReportPayload r2{};
    r2.poleId = p2Id; r2.selectedParentId = p1Id; r2.hopCount = 2; r2.parentLinkScore = 88;
    reg.onDiscoveryReport(r2, 100);
    TEST_ASSERT_TRUE(reg.registerPendingPole(p2Id, "P2", "Rd 2", p1Id, 10, err));

    security::MemoryNonceStore p1Nonce, p2Nonce, gwNonce, atkNonce;
    pole::PoleMeshNode p1(p1Id);
    pole::PoleMeshNode p2(p2Id);
    p1.setNonceStore(&p1Nonce);
    p2.setNonceStore(&p2Nonce);
    p1.setPersistedRegState(mesh::RegStateWire::ACTIVE);
    p2.setPersistedRegState(mesh::RegStateWire::ACTIVE);
    TEST_ASSERT_TRUE(p1.provisionNewMeshKeyHex(kTestAesKeyHex, 1));
    TEST_ASSERT_TRUE(p2.provisionNewMeshKeyHex(kTestAesKeyHex, 1));
    p1.relay().setConfig(26, pole::RelayPolarity::ACTIVE_HIGH);
    p2.relay().setConfig(26, pole::RelayPolarity::ACTIVE_HIGH);
    TEST_ASSERT_TRUE(p1.relay().begin());
    TEST_ASSERT_TRUE(p2.relay().begin());

    // Attach P1 to Gateway, P2 to P1
    mesh::MeshPacket gwB{};
    gwB.msgType = mesh::MeshMsgType::GATEWAY_BEACON;
    gwB.originId = mesh::kGatewayNodeId; gwB.prevHopId = mesh::kGatewayNodeId; gwB.packetId = 1;
    mesh::GatewayBeaconPayload gbp{1};
    mesh::encodeGatewayBeacon(gbp, gwB.payload, sizeof(gwB.payload), gwB.payloadLen);
    p1.onReceivePacket(gwB, -65, 9.0f, 1000);
    p1.tick(1000);
    mesh::MeshPacket tx;
    while (p1.popTxPacket(tx)) {
        if (tx.msgType == mesh::MeshMsgType::POLE_BEACON) {
            p2.onReceivePacket(tx, -66, 8.5f, 1000);
        }
    }
    p2.tick(1000);
    while (p2.popTxPacket(tx)) {}

    security::SecureMeshCodec gwCodec;
    gwCodec.setNonceStore(&gwNonce);
    TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kTestAesKeyHex, mesh::kGatewayNodeId));

    CommandManager cmdMgr;

    // --- 1. Latest Command Supersession BEFORE transmission ---
    // Enqueue ON then immediately supersede with OFF before popping TX
    const auto b1 = cmdMgr.enqueueTargets({{p2Id, "P2"}}, 1, CommandScope::INDIVIDUAL, 2000);
    const auto b2 = cmdMgr.enqueueTargets({{p2Id, "P2"}}, 0, CommandScope::INDIVIDUAL, 2050);
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(b2.supersededCount));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::SUPERSEDED),
                            static_cast<uint8_t>(cmdMgr.findByCommandId(b1.commandIds[0])->status));

    // Only the latest command (OFF, SEQ=2) is popped for TX; superseded ON (SEQ=1) is NEVER sent
    PoleCommandRecord toSend;
    TEST_ASSERT_TRUE(cmdMgr.popNextReadyToSend(toSend));
    TEST_ASSERT_EQUAL_UINT32(b2.commandIds[0], toSend.commandId);
    TEST_ASSERT_EQUAL_UINT32(2, toSend.seq);
    TEST_ASSERT_EQUAL_UINT8(0, toSend.action);
    TEST_ASSERT_TRUE(cmdMgr.markSent(toSend.commandId, 2100));

    PoleCommandRecord extra;
    TEST_ASSERT_FALSE(cmdMgr.popNextReadyToSend(extra));

    // --- 2. Multi-hop Encrypted TX: Gateway -> P1 (forwards) -> P2 (executes & ACKs) -> P1 -> Gateway ---
    std::vector<uint64_t> route;
    TEST_ASSERT_TRUE(reg.computeRouteTo(p2Id, route));
    TEST_ASSERT_EQUAL_UINT32(2, static_cast<uint32_t>(route.size()));

    auto sendEncryptedCmd = [&](uint32_t cmdId, uint32_t seq, uint8_t action, uint32_t pktId) {
        security::RelayCommandPlain plain{p2Id, cmdId, seq, action, 0};
        uint8_t sealed[64];
        uint8_t sealedLen = 0;
        TEST_ASSERT_TRUE(gwCodec.sealRelayCommand(plain, mesh::kGatewayNodeId, p2Id, sealed, sizeof(sealed), sealedLen));
        mesh::MeshPacket pkt;
        pkt.msgType = mesh::MeshMsgType::RELAY_CMD;
        pkt.originId = mesh::kGatewayNodeId;
        pkt.finalDestId = p2Id;
        pkt.prevHopId = mesh::kGatewayNodeId;
        pkt.nextHopId = route[0];
        pkt.packetId = pktId;
        pkt.hopCount = 0;
        pkt.maxHops = mesh::kMaxMeshHops;
        TEST_ASSERT_TRUE(mesh::wrapRouteEnvelope(route, sealed, sealedLen, pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
        return pkt;
    };

    const mesh::MeshPacket cmdPkt = sendEncryptedCmd(toSend.commandId, toSend.seq, toSend.action, 500);
    p1.onReceivePacket(cmdPkt, -65, 9.0f, 2200);
    // Intermediate P1 must NOT execute P2's command or send an ACK on P2's behalf
    TEST_ASSERT_EQUAL_UINT32(0, p1.ackSentCount());
    TEST_ASSERT_EQUAL_UINT32(1, p1.forwardedCount());
    TEST_ASSERT_TRUE(p1.popTxPacket(tx));
    TEST_ASSERT_EQUAL_UINT64(p2Id, tx.nextHopId);

    // Deliver forwarded packet to P2
    p2.onReceivePacket(tx, -66, 8.5f, 2250);
    TEST_ASSERT_EQUAL_UINT32(1, p2.ackSentCount());
    TEST_ASSERT_EQUAL_UINT32(2, p2.lastExecutedSeq());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::OFF),
                            static_cast<uint8_t>(p2.relay().currentState()));

    // P2 sends ACK upstream -> P1 forwards -> Gateway decrypts & verifies
    mesh::MeshPacket ackUp;
    TEST_ASSERT_TRUE(p2.popTxPacket(ackUp));
    p1.onReceivePacket(ackUp, -66, 8.5f, 2300);
    mesh::MeshPacket ackToGw;
    TEST_ASSERT_TRUE(p1.popTxPacket(ackToGw));
    TEST_ASSERT_EQUAL_UINT64(mesh::kGatewayNodeId, ackToGw.nextHopId);

    security::RelayAckPlain openedAck;
    TEST_ASSERT_TRUE(gwCodec.openRelayAck(ackToGw.payload, ackToGw.payloadLen,
                                          ackToGw.originId, ackToGw.finalDestId, openedAck));
    PoleCommandRecord updated;
    TEST_ASSERT_TRUE(cmdMgr.onAckReceived(openedAck, 2350, updated));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::CONFIRMED_OFF),
                            static_cast<uint8_t>(updated.status));

    // --- 3. Stale/Superseded SEQ & Replay Rejection at Target Pole ---
    // Even with valid encryption, stale SEQ=1 must NOT flip P2's relay ON!
    const mesh::MeshPacket stalePkt = sendEncryptedCmd(b1.commandIds[0], 1, 1, 501);
    p1.onReceivePacket(stalePkt, -65, 9.0f, 3000);
    TEST_ASSERT_TRUE(p1.popTxPacket(tx));
    p2.onReceivePacket(tx, -66, 8.5f, 3050);
    TEST_ASSERT_EQUAL_UINT32(1, p2.staleSeqRejectCount());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::OFF),
                            static_cast<uint8_t>(p2.relay().currentState()));

    // --- 4. Tampered / Wrong-Key Security Rejection ---
    security::SecureMeshCodec attackerCodec;
    attackerCodec.setNonceStore(&atkNonce);
    TEST_ASSERT_TRUE(attackerCodec.provisionNewKeyHex(kWrongAesKeyHex, mesh::kGatewayNodeId));
    uint8_t badSealed[64];
    uint8_t badLen = 0;
    security::RelayCommandPlain atkPlain{p2Id, 999, 99, 1, 0};
    TEST_ASSERT_TRUE(attackerCodec.sealRelayCommand(atkPlain, mesh::kGatewayNodeId, p2Id, badSealed, sizeof(badSealed), badLen));
    mesh::MeshPacket atkPkt;
    atkPkt.msgType = mesh::MeshMsgType::RELAY_CMD;
    atkPkt.originId = mesh::kGatewayNodeId;
    atkPkt.finalDestId = p2Id;
    atkPkt.prevHopId = p1Id;
    atkPkt.nextHopId = p2Id;
    atkPkt.packetId = 999;
    atkPkt.hopCount = 1;
    atkPkt.maxHops = mesh::kMaxMeshHops;
    TEST_ASSERT_TRUE(mesh::wrapRouteEnvelope(route, badSealed, badLen, atkPkt.payload, sizeof(atkPkt.payload), atkPkt.payloadLen));
    atkPkt.payload[1] = 1; // already at P2
    p2.onReceivePacket(atkPkt, -66, 8.5f, 3500);
    TEST_ASSERT_EQUAL_UINT32(1, p2.securityRejectCount());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::OFF),
                            static_cast<uint8_t>(p2.relay().currentState()));

    // --- 5. Lost ACK -> Command Timeout (NEVER fake success!) ---
    const auto bAll = cmdMgr.enqueueTargets({{p1Id, "P1"}, {p2Id, "P2"}}, 1, CommandScope::ALL, 4000);
    TEST_ASSERT_EQUAL_UINT32(2, static_cast<uint32_t>(bAll.queuedCount));
    while (cmdMgr.popNextReadyToSend(toSend)) {
        cmdMgr.markSent(toSend.commandId, 4100);
    }
    // Only P1 replies with ACK; P2's ACK is lost -> P1 CONFIRMED_ON, P2 TIMEOUT!
    security::RelayAckPlain p1Ack{p1Id, bAll.commandIds[0], 1, 0, 1, 1, 1};
    TEST_ASSERT_TRUE(cmdMgr.onAckReceived(p1Ack, 4200, updated));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::CONFIRMED_ON),
                            static_cast<uint8_t>(updated.status));
    const auto timedOut = cmdMgr.checkTimeouts(13000, 8000);
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(timedOut.size()));
    TEST_ASSERT_EQUAL_UINT64(p2Id, timedOut[0].targetPoleId);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::TIMEOUT),
                            static_cast<uint8_t>(timedOut[0].status));
}

int main(int argc, char** argv) {
    UNITY_BEGIN();
    RUN_TEST(test_aes128_gcm_nist_test_vectors);
    RUN_TEST(test_relay_gpio_and_polarity_enforcement);
    RUN_TEST(test_telegram_directory_and_nested_pole_control);
    RUN_TEST(test_latest_command_supersession_replay_rejection_and_end_to_end_ack);
    return UNITY_END();
}
