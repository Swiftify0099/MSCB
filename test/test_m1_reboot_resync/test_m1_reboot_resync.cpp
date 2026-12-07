#include <unity.h>

#include <cstring>
#include <vector>

#include "command_manager.h"
#include "mesh_protocol.h"
#include "nonce_manager.h"
#include "pole_mesh_node.h"
#include "pole_pins.h"
#include "relay_driver.h"
#include "secure_mesh.h"

using namespace mscb;

void setUp() {}
void tearDown() {}

namespace {

constexpr char kSharedKeyHex[] = "00112233445566778899AABBCCDDEEFF";
constexpr uint64_t kPoleId     = 0xF8E8E5FE8CE0ULL;

void attachDirectToGateway(pole::PoleMeshNode& node, uint32_t packetId, uint32_t nowMs) {
    mesh::MeshPacket gwB{};
    gwB.msgType     = mesh::MeshMsgType::GATEWAY_BEACON;
    gwB.originId    = mesh::kGatewayNodeId;
    gwB.finalDestId = mesh::kBroadcastNodeId;
    gwB.prevHopId   = mesh::kGatewayNodeId;
    gwB.nextHopId   = mesh::kBroadcastNodeId;
    gwB.packetId    = packetId;
    gwB.maxHops     = 1;
    mesh::GatewayBeaconPayload gbp{1};
    mesh::encodeGatewayBeacon(gbp, gwB.payload, sizeof(gwB.payload), gwB.payloadLen);
    node.onReceivePacket(gwB, -60, 9.5f, nowMs);
}

mesh::MeshPacket buildRelayCmdPacket(security::SecureMeshCodec& gwCodec,
                                     uint64_t targetPoleId,
                                     uint32_t cmdId,
                                     uint32_t seq,
                                     uint8_t action,
                                     uint32_t outerPacketId) {
    security::RelayCommandPlain plain{targetPoleId, cmdId, seq, action, 0};
    uint8_t sealed[64];
    uint8_t sealedLen = 0;
    TEST_ASSERT_TRUE(gwCodec.sealRelayCommand(plain,
                                              mesh::kGatewayNodeId,
                                              targetPoleId,
                                              sealed,
                                              sizeof(sealed),
                                              sealedLen));

    mesh::MeshPacket pkt{};
    pkt.msgType     = mesh::MeshMsgType::RELAY_CMD;
    pkt.originId    = mesh::kGatewayNodeId;
    pkt.finalDestId = targetPoleId;
    pkt.prevHopId   = mesh::kGatewayNodeId;
    pkt.nextHopId   = targetPoleId;
    pkt.packetId    = outerPacketId;
    pkt.hopCount    = 0;
    pkt.maxHops     = mesh::kMaxMeshHops;
    TEST_ASSERT_TRUE(mesh::wrapRouteEnvelope({targetPoleId}, sealed, sealedLen, pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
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

// M1 B2: CommandManager persists nextCommandId as a reserved 64-ID watermark block
// without writing flash on every command, and never reuses command IDs across reboots.
void test_command_id_watermark_block_persistence_and_no_flash_wear() {
    MemoryCommandIdStore store;

    // Boot 1: allocate 64 commands (1..64) -> single watermark write (1 + 64 = 65)
    {
        CommandManager boot1;
        boot1.setCommandIdStore(&store);
        TEST_ASSERT_EQUAL_UINT32(0, store.saveCount);
        TEST_ASSERT_EQUAL_UINT32(1, boot1.nextCommandId());

        for (uint32_t i = 1; i <= CommandManager::kCommandIdBlockSize; ++i) {
            const EnqueueBatchResult res =
                boot1.enqueueTargets({{kPoleId, "PoleA"}}, 1, CommandScope::INDIVIDUAL, 1000 + i);
            TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(res.commandIds.size()));
            TEST_ASSERT_EQUAL_UINT32(i, res.commandIds[0]);
        }
        TEST_ASSERT_EQUAL_UINT32(1, store.saveCount);
        TEST_ASSERT_EQUAL_UINT32(65, store.storedWatermark);
        TEST_ASSERT_EQUAL_UINT32(65, boot1.reservedCommandIdWatermark());

        // 65th command crosses watermark -> writes next block (65 + 64 = 129)
        const EnqueueBatchResult res65 =
            boot1.enqueueTargets({{kPoleId, "PoleA"}}, 0, CommandScope::INDIVIDUAL, 2000);
        TEST_ASSERT_EQUAL_UINT32(65, res65.commandIds[0]);
        TEST_ASSERT_EQUAL_UINT32(2, store.saveCount);
        TEST_ASSERT_EQUAL_UINT32(129, store.storedWatermark);
    }

    // Boot 2: idle reboot without sending commands does NOT write flash again
    {
        CommandManager idleBoot;
        idleBoot.setCommandIdStore(&store);
        TEST_ASSERT_EQUAL_UINT32(129, idleBoot.nextCommandId());
        TEST_ASSERT_EQUAL_UINT32(129, idleBoot.reservedCommandIdWatermark());
        TEST_ASSERT_EQUAL_UINT32(2, store.saveCount);
    }

    // Boot 3: resumes from stored watermark 129, reserves 193 on first dispatch
    {
        CommandManager boot3;
        boot3.setCommandIdStore(&store);
        TEST_ASSERT_EQUAL_UINT32(129, boot3.nextCommandId());

        const EnqueueBatchResult res129 =
            boot3.enqueueTargets({{kPoleId, "PoleA"}}, 1, CommandScope::INDIVIDUAL, 3000);
        TEST_ASSERT_EQUAL_UINT32(129, res129.commandIds[0]);
        TEST_ASSERT_EQUAL_UINT32(3, store.saveCount);
        TEST_ASSERT_EQUAL_UINT32(193, store.storedWatermark);
        TEST_ASSERT_EQUAL_UINT32(193, boot3.reservedCommandIdWatermark());
    }
}

// M1 B2 + B3: Simulated Gateway reboot against a live Pole dedup cache AND reused commandId.
// 1) Pre-fix failure mode: stale bootEpoch packetIds are dropped silently by live Pole dedup cache;
//    reused commandId with same/conflicting cmdId is rejected with REJECTED_STALE_SEQ + lastExecSeq.
// 2) Fixed Gateway reboot: bootEpoch << 16 avoids dedup drop, watermark prevents cmdId reuse,
//    and REJECTED_STALE_SEQ lastExecSeq resyncs stale SEQ so subsequent command executes cleanly.
void test_gateway_reboot_packet_id_vs_live_pole_dedup_cache_and_reused_command_id() {
    security::MemoryNonceStore gwNonce, poleNonce;
    MemoryCommandIdStore cmdIdStore;

    security::SecureMeshCodec gwCodec;
    gwCodec.setNonceStore(&gwNonce);
    TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kSharedKeyHex, mesh::kGatewayNodeId));

    pole::PoleMeshNode livePole(kPoleId);
    livePole.setNonceStore(&poleNonce);
    TEST_ASSERT_TRUE(livePole.provisionNewMeshKeyHex(kSharedKeyHex, 1));
    livePole.relay().setConfig(26, pole::RelayPolarity::ACTIVE_HIGH);
    TEST_ASSERT_TRUE(livePole.relay().begin());

    // Boot 1 (Gateway epoch=1): seed packetId = seedPacketIdForBootEpoch(1)
    uint32_t gwNextPktId = mesh::seedPacketIdForBootEpoch(1);
    TEST_ASSERT_EQUAL_UINT32(0x00010001UL, gwNextPktId);

    attachDirectToGateway(livePole, gwNextPktId++, 100);
    mesh::MeshPacket drain;
    while (livePole.popTxPacket(drain)) {}

    CommandManager gwBoot1;
    gwBoot1.setCommandIdStore(&cmdIdStore);

    // Send cmd #1 (seq=1, ON) and cmd #2 (seq=2, ON) in Gateway Boot 1
    gwBoot1.enqueueTargets({{kPoleId, "PoleA"}}, 1, CommandScope::INDIVIDUAL, 200);
    PoleCommandRecord r1;
    TEST_ASSERT_TRUE(gwBoot1.popNextReadyToSend(r1));
    TEST_ASSERT_TRUE(gwBoot1.markSent(r1.commandId, 205));
    const uint32_t boot1Cmd1PktId = gwNextPktId++;
    livePole.onReceivePacket(
        buildRelayCmdPacket(gwCodec, kPoleId, r1.commandId, r1.seq, r1.action, boot1Cmd1PktId),
        -60, 9.0f, 210);
    TEST_ASSERT_TRUE(popFirstMsgType(livePole, mesh::MeshMsgType::RELAY_ACK, drain));
    security::RelayAckPlain ack1;
    TEST_ASSERT_TRUE(gwCodec.openRelayAck(drain.payload, drain.payloadLen, drain.originId, drain.finalDestId, ack1));
    PoleCommandRecord updated;
    TEST_ASSERT_TRUE(gwBoot1.onAckReceived(ack1, 220, updated));

    gwBoot1.enqueueTargets({{kPoleId, "PoleA"}}, 1, CommandScope::INDIVIDUAL, 300);
    PoleCommandRecord r2;
    TEST_ASSERT_TRUE(gwBoot1.popNextReadyToSend(r2));
    TEST_ASSERT_EQUAL_UINT32(2, r2.commandId);
    TEST_ASSERT_EQUAL_UINT32(2, r2.seq);
    TEST_ASSERT_TRUE(gwBoot1.markSent(r2.commandId, 305));
    const uint32_t boot1Cmd2PktId = gwNextPktId++;
    livePole.onReceivePacket(
        buildRelayCmdPacket(gwCodec, kPoleId, r2.commandId, r2.seq, r2.action, boot1Cmd2PktId),
        -60, 9.0f, 310);
    TEST_ASSERT_TRUE(popFirstMsgType(livePole, mesh::MeshMsgType::RELAY_ACK, drain));
    security::RelayAckPlain ack2;
    TEST_ASSERT_TRUE(gwCodec.openRelayAck(drain.payload, drain.payloadLen, drain.originId, drain.finalDestId, ack2));
    TEST_ASSERT_TRUE(gwBoot1.onAckReceived(ack2, 320, updated));
    TEST_ASSERT_EQUAL_UINT32(2, livePole.relayCmdRxCount());
    TEST_ASSERT_EQUAL_UINT32(2, livePole.highestProcessedSeq());

    // Simulate unseeded reboot reusing Boot-1 packetId against live Pole dedup cache -> silent drop
    const uint32_t rxBeforeDupPkt = livePole.relayCmdRxCount();
    livePole.onReceivePacket(
        buildRelayCmdPacket(gwCodec, kPoleId, 1, 1, 0, boot1Cmd1PktId),
        -60, 9.0f, 400);
    TEST_ASSERT_EQUAL_UINT32(rxBeforeDupPkt, livePole.relayCmdRxCount());

    // Simulate bumped bootEpoch=2 packetId (not in dedup cache) WITH a reused commandId=2
    // (and stale/conflicting seq=3): Pole rejects REJECTED_STALE_SEQ and echoes lastExecSeq=2.
    uint32_t boot2PktId = mesh::seedPacketIdForBootEpoch(2);
    TEST_ASSERT_EQUAL_UINT32(0x00020001UL, boot2PktId);
    livePole.onReceivePacket(
        buildRelayCmdPacket(gwCodec, kPoleId, 2 /* reused cmdId */, 3, 0, boot2PktId++),
        -60, 9.0f, 500);
    TEST_ASSERT_EQUAL_UINT32(rxBeforeDupPkt + 1, livePole.relayCmdRxCount());
    TEST_ASSERT_EQUAL_UINT32(1, livePole.staleSeqRejectCount());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::ON),
                            static_cast<uint8_t>(livePole.relay().currentState()));

    mesh::MeshPacket conflictAckPkt;
    TEST_ASSERT_TRUE(popFirstMsgType(livePole, mesh::MeshMsgType::RELAY_ACK, conflictAckPkt));
    security::RelayAckPlain conflictAck;
    TEST_ASSERT_TRUE(gwCodec.openRelayAck(conflictAckPkt.payload,
                                          conflictAckPkt.payloadLen,
                                          conflictAckPkt.originId,
                                          conflictAckPkt.finalDestId,
                                          conflictAck));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::AckExecStatus::REJECTED_STALE_SEQ),
                            conflictAck.execStatus);
    TEST_ASSERT_EQUAL_UINT32(2, conflictAck.lastExecSeq);

    // Fixed Boot 2 Gateway: CommandManager resumes at stored watermark (65 > 2) and bootEpoch=2 packetId.
    // Suppose its SEQ table started stale at 0 (sending seq=1); Pole returns lastExecSeq=2,
    // Gateway resyncs seqTable_ to 2, and the next command (cmdId=66, seq=3) succeeds cleanly.
    CommandManager gwBoot2;
    gwBoot2.setCommandIdStore(&cmdIdStore);
    TEST_ASSERT_EQUAL_UINT32(65, gwBoot2.nextCommandId());

    gwBoot2.enqueueTargets({{kPoleId, "PoleA"}}, 0, CommandScope::INDIVIDUAL, 600);
    PoleCommandRecord staleSeqRec;
    TEST_ASSERT_TRUE(gwBoot2.popNextReadyToSend(staleSeqRec));
    TEST_ASSERT_EQUAL_UINT32(65, staleSeqRec.commandId);
    TEST_ASSERT_EQUAL_UINT32(1, staleSeqRec.seq);
    TEST_ASSERT_TRUE(gwBoot2.markSent(staleSeqRec.commandId, 605));

    livePole.onReceivePacket(
        buildRelayCmdPacket(gwCodec, kPoleId, staleSeqRec.commandId, staleSeqRec.seq, staleSeqRec.action, boot2PktId++),
        -60, 9.0f, 610);
    mesh::MeshPacket nackPkt;
    TEST_ASSERT_TRUE(popFirstMsgType(livePole, mesh::MeshMsgType::RELAY_ACK, nackPkt));
    security::RelayAckPlain staleNack;
    TEST_ASSERT_TRUE(gwCodec.openRelayAck(nackPkt.payload, nackPkt.payloadLen, nackPkt.originId, nackPkt.finalDestId, staleNack));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::AckExecStatus::REJECTED_STALE_SEQ),
                            staleNack.execStatus);
    TEST_ASSERT_EQUAL_UINT32(2, staleNack.lastExecSeq);

    TEST_ASSERT_TRUE(gwBoot2.onAckReceived(staleNack, 620, updated));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::FAILED), static_cast<uint8_t>(updated.status));
    TEST_ASSERT_EQUAL_UINT32(2, gwBoot2.currentSeqForPole(kPoleId));

    // Next dispatch automatically uses cmdId=66 and seq=3 -> accepted by live Pole!
    gwBoot2.enqueueTargets({{kPoleId, "PoleA"}}, 0, CommandScope::INDIVIDUAL, 700);
    PoleCommandRecord resyncedRec;
    TEST_ASSERT_TRUE(gwBoot2.popNextReadyToSend(resyncedRec));
    TEST_ASSERT_EQUAL_UINT32(66, resyncedRec.commandId);
    TEST_ASSERT_EQUAL_UINT32(3, resyncedRec.seq);
    TEST_ASSERT_TRUE(gwBoot2.markSent(resyncedRec.commandId, 705));

    livePole.onReceivePacket(
        buildRelayCmdPacket(gwCodec, kPoleId, resyncedRec.commandId, resyncedRec.seq, resyncedRec.action, boot2PktId++),
        -60, 9.0f, 710);
    mesh::MeshPacket okAckPkt;
    TEST_ASSERT_TRUE(popFirstMsgType(livePole, mesh::MeshMsgType::RELAY_ACK, okAckPkt));
    security::RelayAckPlain okAck;
    TEST_ASSERT_TRUE(gwCodec.openRelayAck(okAckPkt.payload, okAckPkt.payloadLen, okAckPkt.originId, okAckPkt.finalDestId, okAck));
    TEST_ASSERT_TRUE(gwBoot2.onAckReceived(okAck, 720, updated));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::CONFIRMED_OFF), static_cast<uint8_t>(updated.status));
    TEST_ASSERT_EQUAL_UINT32(3, livePole.highestProcessedSeq());
    TEST_ASSERT_EQUAL_UINT32(3, livePole.lastExecutedSeq());
}

// M1 B3: Pole retains REJECTED_STALE_SEQ NACK when NO_PARENT, flushes when parent attaches,
// and carries persisted highestProcessedSeq even when relay polarity was UNCONFIRMED.
void test_stale_seq_nack_retained_during_no_parent_and_resyncs_gateway_seq() {
    security::MemoryNonceStore gwNonce, poleNonce;
    security::SecureMeshCodec gwCodec;
    gwCodec.setNonceStore(&gwNonce);
    TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kSharedKeyHex, mesh::kGatewayNodeId));

    // Simulate Pole rebooted after previously rejecting an UNCONFIRMED command at SEQ 9
    // (lastExecutedSeq=0, highestProcessedSeq=9 persisted across Pole reboot).
    pole::PoleMeshNode pole(kPoleId);
    pole.setNonceStore(&poleNonce);
    TEST_ASSERT_TRUE(pole.provisionNewMeshKeyHex(kSharedKeyHex, 2));
    pole.relay().setConfig(26, pole::RelayPolarity::UNCONFIRMED);
    TEST_ASSERT_FALSE(pole.relay().begin());
    PoleSchedule sched{};
    pole.restorePersistedState(mesh::RegStateWire::ACTIVE, 0 /* lastExecutedSeq */, -1, sched, 9 /* highestProcessedSeq */);
    TEST_ASSERT_EQUAL_UINT32(0, pole.lastExecutedSeq());
    TEST_ASSERT_EQUAL_UINT32(9, pole.highestProcessedSeq());
    TEST_ASSERT_FALSE(pole.hasParent());

    CommandManager cmdMgr;
    cmdMgr.enqueueTargets({{kPoleId, "PoleA"}}, 1, CommandScope::INDIVIDUAL, 100);
    PoleCommandRecord rec1;
    TEST_ASSERT_TRUE(cmdMgr.popNextReadyToSend(rec1));
    TEST_ASSERT_EQUAL_UINT32(1, rec1.seq);
    TEST_ASSERT_TRUE(cmdMgr.markSent(rec1.commandId, 105));

    // Pole currently has NO_PARENT when stale SEQ=1 arrives -> NACK must be retained, not dropped!
    pole.onReceivePacket(
        buildRelayCmdPacket(gwCodec, kPoleId, rec1.commandId, rec1.seq, rec1.action, mesh::seedPacketIdForBootEpoch(3)),
        -62, 9.0f, 110);
    TEST_ASSERT_EQUAL_UINT32(1, pole.staleSeqRejectCount());
    TEST_ASSERT_EQUAL_UINT32(1, pole.relayParentUnavailableCount());
    TEST_ASSERT_EQUAL_UINT32(0, pole.ackSentCount());
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(pole.txQueueSize()));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(pole.pendingRelayAckCount()));

    // Parent returns -> tick flushes retained NACK with primaryParentId as nextHopId
    attachDirectToGateway(pole, mesh::seedPacketIdForBootEpoch(3) + 1, 500);
    pole.tick(510);
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(pole.pendingRelayAckCount()));
    TEST_ASSERT_EQUAL_UINT32(1, pole.ackSentCount());

    mesh::MeshPacket flushedNack;
    TEST_ASSERT_TRUE(popFirstMsgType(pole, mesh::MeshMsgType::RELAY_ACK, flushedNack));
    TEST_ASSERT_EQUAL_UINT64(mesh::kGatewayNodeId, flushedNack.nextHopId);

    security::RelayAckPlain opened;
    TEST_ASSERT_TRUE(gwCodec.openRelayAck(flushedNack.payload,
                                          flushedNack.payloadLen,
                                          flushedNack.originId,
                                          flushedNack.finalDestId,
                                          opened));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::AckExecStatus::REJECTED_STALE_SEQ),
                            opened.execStatus);
    TEST_ASSERT_EQUAL_UINT32(rec1.commandId, opened.commandId);
    TEST_ASSERT_EQUAL_UINT32(1, opened.seq);
    TEST_ASSERT_EQUAL_UINT32(9, opened.lastExecSeq);

    PoleCommandRecord updated;
    TEST_ASSERT_TRUE(cmdMgr.onAckReceived(opened, 520, updated));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::FAILED), static_cast<uint8_t>(updated.status));
    TEST_ASSERT_EQUAL_UINT32(9, cmdMgr.currentSeqForPole(kPoleId));

    // Next dispatched command receives SEQ=10
    cmdMgr.enqueueTargets({{kPoleId, "PoleA"}}, 1, CommandScope::INDIVIDUAL, 600);
    PoleCommandRecord rec2;
    TEST_ASSERT_TRUE(cmdMgr.popNextReadyToSend(rec2));
    TEST_ASSERT_EQUAL_UINT32(10, rec2.seq);
}

int main(int argc, char** argv) {
    UNITY_BEGIN();
    RUN_TEST(test_command_id_watermark_block_persistence_and_no_flash_wear);
    RUN_TEST(test_gateway_reboot_packet_id_vs_live_pole_dedup_cache_and_reused_command_id);
    RUN_TEST(test_stale_seq_nack_retained_during_no_parent_and_resyncs_gateway_seq);
    return UNITY_END();
}
