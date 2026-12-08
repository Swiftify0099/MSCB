#include <unity.h>

#include <cstring>
#include <string>
#include <vector>

#include "command_manager.h"
#include "gateway_reliability.h"
#include "link_quality.h"
#include "mesh_protocol.h"
#include "pole_mesh_node.h"
#include "pole_registry.h"
#include "relay_driver.h"
#include "sx1278_rx_diag.h"
#include "telegram_paginator.h"
#include "telegram_router.h"

using namespace mscb;

void setUp() {}
void tearDown() {}

namespace {

class MockSx1278RxBus final : public lora::ISx1278RxBus {
public:
    uint8_t regs[256]{};
    std::vector<uint8_t> fifo;
    size_t fifoIdx           = 0;
    int    parsePacketSize   = 0;
    int    availOverride     = -1; // -1 = normal (fifo.size() - fifoIdx)
    int    forceNegAfterIdx  = -1;
    bool   autoClearIrqOnParse = true;

    uint32_t parsePacketCalls  = 0;
    uint32_t enterRxContCalls  = 0;
    std::vector<uint8_t> writeRegHistory;
    std::vector<uint8_t> writeValHistory;

    MockSx1278RxBus() {
        regs[lora::sx1278::kRegVersion] = lora::sx1278::kExpectedSiliconVersion; // 0x12
        regs[lora::sx1278::kRegOpMode]  = lora::sx1278::kExpectedRxMode;         // 0x85
        regs[lora::sx1278::kRegIrqFlags] = 0x00;
        regs[lora::sx1278::kRegRxNbBytes] = 0;
        regs[lora::sx1278::kRegFifoRxCurrentAddr] = 0x00;
        regs[lora::sx1278::kRegPktRssiValue] = 100; // -64 dBm at 433 MHz
        regs[lora::sx1278::kRegPktSnrValue]  = static_cast<uint8_t>(static_cast<int8_t>(36)); // +9.0 dB
    }

    uint8_t readRegister(uint8_t reg) override {
        return regs[reg];
    }

    void writeRegister(uint8_t reg, uint8_t value) override {
        writeRegHistory.push_back(reg);
        writeValHistory.push_back(value);
        if (reg == lora::sx1278::kRegIrqFlags) {
            regs[reg] = static_cast<uint8_t>(regs[reg] & ~value);
        } else {
            regs[reg] = value;
        }
    }

    int parsePacket() override {
        ++parsePacketCalls;
        fifoIdx = 0;
        if (autoClearIrqOnParse) {
            regs[lora::sx1278::kRegIrqFlags] = 0x00;
        }
        // Emulate sandeepmistry/LoRa 0.8.0 putting SX1278 in STDBY after parse
        regs[lora::sx1278::kRegOpMode] =
            lora::sx1278::kModeLongRange | lora::sx1278::kModeStdby;
        return parsePacketSize;
    }

    int available() override {
        if (availOverride >= 0) {
            return availOverride;
        }
        if (fifoIdx >= fifo.size()) {
            return 0;
        }
        return static_cast<int>(fifo.size() - fifoIdx);
    }

    int readByte() override {
        if (forceNegAfterIdx >= 0 && static_cast<int>(fifoIdx) >= forceNegAfterIdx) {
            return -1;
        }
        if (fifoIdx >= fifo.size()) {
            return -1;
        }
        return fifo[fifoIdx++];
    }

    int packetRssi() override {
        return static_cast<int>(regs[lora::sx1278::kRegPktRssiValue]) - 164;
    }

    float packetSnr() override {
        return static_cast<float>(static_cast<int8_t>(regs[lora::sx1278::kRegPktSnrValue])) * 0.25f;
    }

    void enterRxContinuous() override {
        ++enterRxContCalls;
        regs[lora::sx1278::kRegOpMode] = lora::sx1278::kExpectedRxMode; // 0x85
    }
};

std::vector<uint8_t> buildValidGatewayBeaconWire(uint32_t seq = 1, uint32_t pktId = 10) {
    mesh::MeshPacket pkt{};
    pkt.msgType     = mesh::MeshMsgType::GATEWAY_BEACON;
    pkt.originId    = mesh::kGatewayNodeId;
    pkt.finalDestId = mesh::kBroadcastNodeId;
    pkt.prevHopId   = mesh::kGatewayNodeId;
    pkt.nextHopId   = mesh::kBroadcastNodeId;
    pkt.packetId    = pktId;
    pkt.hopCount    = 0;
    pkt.maxHops     = 1;
    mesh::GatewayBeaconPayload bp{seq};
    TEST_ASSERT_TRUE(mesh::encodeGatewayBeacon(bp, pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
    uint8_t wire[mesh::kMaxPacketBytes]{};
    size_t wireLen = 0;
    TEST_ASSERT_TRUE(mesh::encodePacket(pkt, wire, sizeof(wire), wireLen));
    TEST_ASSERT_EQUAL_UINT32(49, static_cast<uint32_t>(wireLen));
    return std::vector<uint8_t>(wire, wire + wireLen);
}

} // namespace

// Phase 2: SX1278 RX polling, mode preservation, CRC IRQ capture, FIFO truncation, -164 dBm investigation & framing stages
void test_phase2_sx1278_rx_diag_and_framing_stages() {
    MockSx1278RxBus bus;
    lora::Sx1278RxDiagState diag{};
    uint8_t buf[255]{};
    size_t len = 0;

    // 1. Idle poll with no RX_DONE must NOT call parsePacket() and must preserve 0x85 RX_CONTINUOUS
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(lora::Sx1278PollOutcome::NO_RX_DONE),
                            static_cast<uint8_t>(lora::pollSx1278OneFrame(bus, buf, sizeof(buf), len, diag)));
    TEST_ASSERT_EQUAL_UINT32(0, bus.parsePacketCalls);
    TEST_ASSERT_EQUAL_UINT32(1, diag.noRxDoneCount);
    TEST_ASSERT_EQUAL_UINT8(0x85, bus.regs[lora::sx1278::kRegOpMode]);

    // 2. Mode drift from RX_CONTINUOUS (e.g. 0x86 RX_SINGLE) is automatically recovered
    bus.regs[lora::sx1278::kRegOpMode] = 0x86;
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(lora::Sx1278PollOutcome::NO_RX_DONE),
                            static_cast<uint8_t>(lora::pollSx1278OneFrame(bus, buf, sizeof(buf), len, diag)));
    TEST_ASSERT_EQUAL_UINT32(1, diag.modeDriftRecoveryCount);
    TEST_ASSERT_EQUAL_UINT8(0x85, bus.regs[lora::sx1278::kRegOpMode]);

    // 3. Hardware PAYLOAD_CRC_ERROR IRQ (0x60) is counted BEFORE parsePacket clears it
    bus.regs[lora::sx1278::kRegIrqFlags] = lora::sx1278::kIrqRxDone | lora::sx1278::kIrqPayloadCrcError;
    bus.regs[lora::sx1278::kRegRxNbBytes] = 49;
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(lora::Sx1278PollOutcome::CRC_ERROR_IRQ),
                            static_cast<uint8_t>(lora::pollSx1278OneFrame(bus, buf, sizeof(buf), len, diag)));
    TEST_ASSERT_EQUAL_UINT32(1, diag.crcErrorIrqCount);
    TEST_ASSERT_EQUAL_UINT32(0, bus.parsePacketCalls);
    TEST_ASSERT_EQUAL_UINT8(0x00, bus.regs[lora::sx1278::kRegIrqFlags]);

    // 4. SPI version mismatch (REG_VERSION != 0x12) rejected cleanly
    bus.regs[lora::sx1278::kRegVersion] = 0x00;
    bus.regs[lora::sx1278::kRegIrqFlags] = lora::sx1278::kIrqRxDone;
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(lora::Sx1278PollOutcome::SPI_VERSION_MISMATCH),
                            static_cast<uint8_t>(lora::pollSx1278OneFrame(bus, buf, sizeof(buf), len, diag)));
    TEST_ASSERT_EQUAL_UINT32(1, diag.spiVersionMismatchCount);
    TEST_ASSERT_TRUE(diag.spiVersionMismatch);
    bus.regs[lora::sx1278::kRegVersion] = 0x12;

    // 5. Actual zero-byte RX packet counted separately and restores RX_CONTINUOUS
    bus.regs[lora::sx1278::kRegIrqFlags] = lora::sx1278::kIrqRxDone;
    bus.regs[lora::sx1278::kRegRxNbBytes] = 0;
    bus.parsePacketSize = 0;
    bus.fifo.clear();
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(lora::Sx1278PollOutcome::ZERO_BYTE_PACKET),
                            static_cast<uint8_t>(lora::pollSx1278OneFrame(bus, buf, sizeof(buf), len, diag)));
    TEST_ASSERT_EQUAL_UINT32(1, diag.zeroBytePacketCount);
    TEST_ASSERT_EQUAL_UINT8(0x85, bus.regs[lora::sx1278::kRegOpMode]);

    // 6. Truncated SPI/FIFO read (parsePacket=49, only 9 bytes read -> negative read) + RSSI raw=0 (-164 dBm)
    bus.regs[lora::sx1278::kRegIrqFlags] = lora::sx1278::kIrqRxDone;
    bus.regs[lora::sx1278::kRegRxNbBytes] = 49;
    bus.regs[lora::sx1278::kRegPktRssiValue] = 0;
    bus.regs[lora::sx1278::kRegPktSnrValue]  = 0;
    bus.parsePacketSize = 49;
    bus.fifo.assign(49, 0xAA);
    bus.forceNegAfterIdx = 9;
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(lora::Sx1278PollOutcome::TRUNCATED_FIFO_READ),
                            static_cast<uint8_t>(lora::pollSx1278OneFrame(bus, buf, sizeof(buf), len, diag)));
    TEST_ASSERT_EQUAL_UINT32(1, diag.truncatedSpiFifoReadCount);
    TEST_ASSERT_EQUAL_UINT16(49, diag.boundedExpectedBytes);
    TEST_ASSERT_EQUAL_UINT16(9, diag.bytesActuallyRead);
    TEST_ASSERT_TRUE(diag.negativeReadCount >= 1);
    TEST_ASSERT_EQUAL_INT16(-164, diag.calculatedRssi);
    TEST_ASSERT_TRUE(diag.suspiciousRssiZero);
    TEST_ASSERT_EQUAL_UINT8(0x85, bus.regs[lora::sx1278::kRegOpMode]);

    // 7. Valid 49-byte Gateway Beacon read + ingested cleanly
    const auto gwWire = buildValidGatewayBeaconWire(7, 42);
    bus.forceNegAfterIdx = -1;
    bus.regs[lora::sx1278::kRegIrqFlags] = lora::sx1278::kIrqRxDone;
    bus.regs[lora::sx1278::kRegRxNbBytes] = 49;
    bus.regs[lora::sx1278::kRegPktRssiValue] = 98;
    bus.regs[lora::sx1278::kRegPktSnrValue]  = static_cast<uint8_t>(static_cast<int8_t>(32));
    bus.parsePacketSize = 49;
    bus.fifo = gwWire;
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(lora::Sx1278PollOutcome::FRAME_READ_OK),
                            static_cast<uint8_t>(lora::pollSx1278OneFrame(bus, buf, sizeof(buf), len, diag)));
    TEST_ASSERT_EQUAL_UINT32(49, static_cast<uint32_t>(len));
    TEST_ASSERT_FALSE(diag.suspiciousRssiZero);

    pole::PoleMeshNode pole(0x1001ULL);
    TEST_ASSERT_TRUE(pole.ingestRawFrame(buf, len, diag.calculatedRssi, diag.calculatedSnr, 1000));
    TEST_ASSERT_EQUAL_UINT32(1, pole.gatewayBeaconValidCount());

    // 8. Outer framing stage failure classification in PoleMeshNode::ingestRawFrame
    uint8_t badShort[9]{};
    TEST_ASSERT_FALSE(pole.ingestRawFrame(badShort, sizeof(badShort), -80, 5.0f, 1100));
    TEST_ASSERT_EQUAL_UINT32(1, pole.decodeTooShortCount());

    std::vector<uint8_t> badMagic = gwWire;
    badMagic[0] = 0x00;
    TEST_ASSERT_FALSE(pole.ingestRawFrame(badMagic.data(), badMagic.size(), -80, 5.0f, 1200));
    TEST_ASSERT_EQUAL_UINT32(1, pole.decodeInvalidMagicCount());

    std::vector<uint8_t> badVer = gwWire;
    badVer[2] = 99;
    TEST_ASSERT_FALSE(pole.ingestRawFrame(badVer.data(), badVer.size(), -80, 5.0f, 1300));
    TEST_ASSERT_EQUAL_UINT32(1, pole.wrongProtocolVersionCount());
    TEST_ASSERT_EQUAL_UINT8(99, pole.lastDecodeObservedVersion());

    std::vector<uint8_t> badLen = gwWire;
    badLen[42] = 20; // mismatch against 49-byte frame
    TEST_ASSERT_FALSE(pole.ingestRawFrame(badLen.data(), badLen.size(), -80, 5.0f, 1400));
    TEST_ASSERT_EQUAL_UINT32(1, pole.decodeWrongPayloadLenCount());

    std::vector<uint8_t> badCrc = gwWire;
    badCrc.back() ^= 0xFF;
    TEST_ASSERT_FALSE(pole.ingestRawFrame(badCrc.data(), badCrc.size(), -80, 5.0f, 1500));
    TEST_ASSERT_EQUAL_UINT32(1, pole.decodeCrc16FailCount());

    pole::PoleLoraDiagContext pCtx{};
    pCtx.sx1278 = diag;
    const std::string line = pole::formatPoleLoraDiagLine(pole, pCtx);
    TEST_ASSERT_TRUE(line.find("wrong_protocol_version_count=1") != std::string::npos);
    TEST_ASSERT_TRUE(line.find("packet_size_from_parsePacket=49") != std::string::npos);
    TEST_ASSERT_TRUE(line.find("REG_VERSION=0x12") != std::string::npos);
    TEST_ASSERT_TRUE(mesh::formatProtocolCompatSummary().find("gw_beacon=49B") != std::string::npos);
}

// Phase 3: Active-only parent/forwarding, cycle protection, backup failover & parent restoration
void test_phase3_active_only_parent_eligibility_forwarding_and_cycles() {
    const uint64_t pAId = 0xAAAA00000001ULL;
    const uint64_t pBId = 0xBBBB00000002ULL;
    const uint64_t pCId = 0xCCCC00000003ULL;
    const uint64_t pDId = 0xDDDD00000004ULL;
    const uint64_t pPendingId = 0xEEEE00000005ULL;
    const uint64_t pDeletedId = 0xFFFF00000006ULL;

    pole::PoleMeshNode pA(pAId), pB(pBId), pC(pCId), pD(pDId), pPend(pPendingId), pDel(pDeletedId);
    pA.setPersistedRegState(mesh::RegStateWire::ACTIVE);
    pB.setPersistedRegState(mesh::RegStateWire::ACTIVE);
    pC.setPersistedRegState(mesh::RegStateWire::ACTIVE);
    pD.setPersistedRegState(mesh::RegStateWire::ACTIVE);
    pPend.setPersistedRegState(mesh::RegStateWire::UNREGISTERED_OR_PENDING);
    pDel.setPersistedRegState(mesh::RegStateWire::DELETED);

    // Attach A, B, Pending, Deleted to Gateway directly
    mesh::MeshPacket gwB{};
    gwB.msgType = mesh::MeshMsgType::GATEWAY_BEACON;
    gwB.originId = mesh::kGatewayNodeId;
    gwB.finalDestId = mesh::kBroadcastNodeId;
    gwB.prevHopId = mesh::kGatewayNodeId;
    gwB.nextHopId = mesh::kBroadcastNodeId;
    gwB.packetId = 1;
    gwB.maxHops = 1;
    mesh::GatewayBeaconPayload gbp{1};
    TEST_ASSERT_TRUE(mesh::encodeGatewayBeacon(gbp, gwB.payload, sizeof(gwB.payload), gwB.payloadLen));

    pA.onReceivePacket(gwB, -65, 9.0f, 1000);
    pB.onReceivePacket(gwB, -76, 5.0f, 1000);
    pPend.onReceivePacket(gwB, -55, 10.0f, 1000);
    pDel.onReceivePacket(gwB, -55, 10.0f, 1000);

    // PENDING Pole still receives Gateway beacon & queues its own DISCOVERY_REPORT,
    // but MUST NOT emit POLE_BEACON!
    pPend.tick(1000);
    bool pendSentDisc = false;
    bool pendSentBeacon = false;
    mesh::MeshPacket tx{};
    while (pPend.popTxPacket(tx)) {
        if (tx.msgType == mesh::MeshMsgType::DISCOVERY_REPORT) pendSentDisc = true;
        if (tx.msgType == mesh::MeshMsgType::POLE_BEACON) pendSentBeacon = true;
    }
    TEST_ASSERT_TRUE(pendSentDisc);
    TEST_ASSERT_FALSE(pendSentBeacon);

    // DELETED Pole MUST NOT emit POLE_BEACON
    pDel.tick(1000);
    while (pDel.popTxPacket(tx)) {
        TEST_ASSERT_NOT_EQUAL(static_cast<uint8_t>(mesh::MeshMsgType::POLE_BEACON),
                              static_cast<uint8_t>(tx.msgType));
    }

    // PENDING and DELETED Poles MUST NOT forward upstream or downstream packets
    mesh::MeshPacket fwdTest{};
    fwdTest.msgType     = mesh::MeshMsgType::DISCOVERY_REPORT;
    fwdTest.originId    = pCId;
    fwdTest.finalDestId = mesh::kGatewayNodeId;
    fwdTest.prevHopId   = pCId;
    fwdTest.nextHopId   = pPendingId;
    fwdTest.packetId    = 50;
    fwdTest.maxHops     = mesh::kMaxMeshHops;
    fwdTest.payloadLen  = 4;
    pPend.onReceivePacket(fwdTest, -60, 8.0f, 1100);
    TEST_ASSERT_EQUAL_UINT32(0, pPend.forwardedCount());
    TEST_ASSERT_EQUAL_UINT32(1, pPend.forwardedBlockedNonActiveCount());

    fwdTest.nextHopId = pDeletedId;
    fwdTest.packetId  = 51;
    pDel.onReceivePacket(fwdTest, -60, 8.0f, 1100);
    TEST_ASSERT_EQUAL_UINT32(0, pDel.forwardedCount());
    TEST_ASSERT_EQUAL_UINT32(1, pDel.forwardedBlockedNonActiveCount());

    // Forced POLE_BEACON with regState=PENDING or DELETED is rejected by C,
    // even if RSSI is stronger than ACTIVE A or B
    mesh::MeshPacket fakeBeacon{};
    fakeBeacon.msgType     = mesh::MeshMsgType::POLE_BEACON;
    fakeBeacon.originId    = pPendingId;
    fakeBeacon.finalDestId = mesh::kBroadcastNodeId;
    fakeBeacon.prevHopId   = pPendingId;
    fakeBeacon.nextHopId   = mesh::kBroadcastNodeId;
    fakeBeacon.packetId    = 60;
    fakeBeacon.maxHops     = 1;
    mesh::PoleBeaconPayload badBp{mesh::kGatewayNodeId, 1, 99, static_cast<uint8_t>(mesh::RegStateWire::UNREGISTERED_OR_PENDING)};
    TEST_ASSERT_TRUE(mesh::encodePoleBeacon(badBp, fakeBeacon.payload, sizeof(fakeBeacon.payload), fakeBeacon.payloadLen));
    pC.onReceivePacket(fakeBeacon, -45, 11.0f, 1200);
    TEST_ASSERT_FALSE(pC.hasParent());
    TEST_ASSERT_EQUAL_UINT32(1, pC.ineligibleParentRejectCount());

    fakeBeacon.originId = pDeletedId;
    fakeBeacon.prevHopId = pDeletedId;
    badBp.regState = static_cast<uint8_t>(mesh::RegStateWire::DELETED);
    TEST_ASSERT_TRUE(mesh::encodePoleBeacon(badBp, fakeBeacon.payload, sizeof(fakeBeacon.payload), fakeBeacon.payloadLen));
    pC.onReceivePacket(fakeBeacon, -45, 11.0f, 1250);
    TEST_ASSERT_FALSE(pC.hasParent());
    TEST_ASSERT_EQUAL_UINT32(2, pC.ineligibleParentRejectCount());

    // ACTIVE A & B beacon -> C attaches to A (backup B), D attaches to B
    pA.tick(1500);
    pB.tick(1500);
    while (pA.popTxPacket(tx)) {
        if (tx.msgType == mesh::MeshMsgType::POLE_BEACON) pC.onReceivePacket(tx, -64, 8.5f, 1500);
    }
    while (pB.popTxPacket(tx)) {
        if (tx.msgType == mesh::MeshMsgType::POLE_BEACON) {
            pC.onReceivePacket(tx, -78, 5.0f, 1500);
            pD.onReceivePacket(tx, -66, 8.0f, 1500);
        }
    }
    TEST_ASSERT_EQUAL_UINT64(pAId, pC.primaryParentId());
    TEST_ASSERT_EQUAL_UINT64(pBId, pC.backupParentId());
    TEST_ASSERT_EQUAL_UINT64(pBId, pD.primaryParentId());

    // If A is later deleted via beacon state update -> C drops A and fails over to B
    fakeBeacon.originId = pAId;
    fakeBeacon.prevHopId = pAId;
    badBp.regState = static_cast<uint8_t>(mesh::RegStateWire::DELETED);
    TEST_ASSERT_TRUE(mesh::encodePoleBeacon(badBp, fakeBeacon.payload, sizeof(fakeBeacon.payload), fakeBeacon.payloadLen));
    pC.onReceivePacket(fakeBeacon, -64, 8.5f, 2000);
    TEST_ASSERT_EQUAL_UINT64(pBId, pC.primaryParentId());

    // Cycle protection in NeighborTable: reject 3-node loop X -> Y -> Z -> X
    mesh::NeighborTable nt;
    TEST_ASSERT_TRUE(nt.observeBeacon(pAId, pBId, mesh::kGatewayNodeId, 1, 90, -65, 8.0f, 1000));
    TEST_ASSERT_TRUE(nt.observeBeacon(pAId, pCId, pBId, 2, 80, -68, 7.0f, 1000));
    TEST_ASSERT_FALSE(nt.observeBeacon(pAId, pDId, pAId, 1, 90, -60, 9.0f, 1000)); // direct loop

    // Gateway PoleRegistry::computeRouteTo refuses routing through PENDING or DELETED intermediates
    PoleRegistry reg;
    mesh::DiscoveryReportPayload r1{};
    r1.poleId = pAId; r1.selectedParentId = mesh::kGatewayNodeId; r1.hopCount = 1; r1.parentLinkScore = 90;
    reg.onDiscoveryReport(r1, 100);
    mesh::DiscoveryReportPayload r2{};
    r2.poleId = pCId; r2.selectedParentId = pAId; r2.hopCount = 2; r2.parentLinkScore = 85;
    reg.onDiscoveryReport(r2, 100);
    std::vector<uint64_t> routeOut;
    TEST_ASSERT_FALSE(reg.computeRouteTo(pCId, routeOut)); // P-A is PENDING!

    std::string regErr;
    TEST_ASSERT_TRUE(reg.registerPendingPole(pAId, "PA", "LocA", mesh::kGatewayNodeId, 10, regErr));
    TEST_ASSERT_TRUE(reg.registerPendingPole(pCId, "PC", "LocC", pAId, 11, regErr));
    TEST_ASSERT_TRUE(reg.computeRouteTo(pCId, routeOut));
    TEST_ASSERT_EQUAL_UINT32(2, static_cast<uint32_t>(routeOut.size()));
    PoleRecord* pAMut = reg.findMutable(pAId);
    TEST_ASSERT_NOT_NULL(pAMut);
    pAMut->state = PoleRegState::DELETED;
    TEST_ASSERT_FALSE(reg.computeRouteTo(pCId, routeOut)); // Cannot route through DELETED intermediate!
}

// Phase 4: End-to-end ROUTE_ASSIGN ACK and PendingRouteAssignQueue hardening
void test_phase4_route_assign_ack_and_pending_queue_hardening() {
    // 1. Pole receives ROUTE_ASSIGN(ACTIVE) and emits destination ROUTE_ASSIGN_ACK
    pole::PoleMeshNode pole(0x123400000001ULL);
    mesh::MeshPacket gwB{};
    gwB.msgType = mesh::MeshMsgType::GATEWAY_BEACON;
    gwB.originId = mesh::kGatewayNodeId;
    gwB.finalDestId = mesh::kBroadcastNodeId;
    gwB.prevHopId = mesh::kGatewayNodeId;
    gwB.nextHopId = mesh::kBroadcastNodeId;
    gwB.packetId = 1;
    gwB.maxHops = 1;
    mesh::GatewayBeaconPayload gbp{1};
    TEST_ASSERT_TRUE(mesh::encodeGatewayBeacon(gbp, gwB.payload, sizeof(gwB.payload), gwB.payloadLen));
    pole.onReceivePacket(gwB, -62, 9.0f, 1000);
    mesh::MeshPacket discard{};
    while (pole.popTxPacket(discard)) {}

    mesh::RouteAssignPayload ra{};
    ra.regState = static_cast<uint8_t>(mesh::RegStateWire::ACTIVE);
    ra.assignedParentId = mesh::kGatewayNodeId;
    ra.epoch = 777;
    uint8_t inner[32]{};
    uint8_t innerLen = 0;
    TEST_ASSERT_TRUE(mesh::encodeRouteAssign(ra, inner, sizeof(inner), innerLen));

    mesh::MeshPacket raPkt{};
    raPkt.msgType = mesh::MeshMsgType::ROUTE_ASSIGN;
    raPkt.originId = mesh::kGatewayNodeId;
    raPkt.finalDestId = pole.selfId();
    raPkt.prevHopId = mesh::kGatewayNodeId;
    raPkt.nextHopId = pole.selfId();
    raPkt.packetId = 200;
    raPkt.maxHops = mesh::kMaxMeshHops;
    TEST_ASSERT_TRUE(mesh::wrapRouteEnvelope({pole.selfId()}, inner, innerLen, raPkt.payload, sizeof(raPkt.payload), raPkt.payloadLen));

    pole.onReceivePacket(raPkt, -62, 9.0f, 1200);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::RegStateWire::ACTIVE), static_cast<uint8_t>(pole.regState()));
    TEST_ASSERT_EQUAL_UINT32(1, pole.routeAssignRxCount());
    TEST_ASSERT_EQUAL_UINT32(1, pole.routeAssignAckEnqueuedCount());
    TEST_ASSERT_EQUAL_UINT32(0, pole.routeAssignAckTxStartedCount());
    TEST_ASSERT_EQUAL_UINT32(0, pole.routeAssignAckSentCount());

    mesh::MeshPacket ackPkt{};
    TEST_ASSERT_TRUE(pole.popTxPacket(ackPkt));
    pole.reportTxPacketStarted(ackPkt, 1210);
    TEST_ASSERT_EQUAL_UINT32(1, pole.routeAssignAckTxStartedCount());
    TEST_ASSERT_EQUAL_UINT32(0, pole.routeAssignAckSentCount());
    pole.reportTxPacketCompleted(ackPkt, true, 1220);
    TEST_ASSERT_EQUAL_UINT32(1, pole.routeAssignAckTxOkCount());
    TEST_ASSERT_EQUAL_UINT32(1, pole.routeAssignAckSentCount());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::MeshMsgType::ROUTE_ASSIGN_ACK), static_cast<uint8_t>(ackPkt.msgType));
    mesh::RouteAssignAckPayload ackPayload{};
    TEST_ASSERT_TRUE(mesh::decodeRouteAssignAck(ackPkt.payload, ackPkt.payloadLen, ackPayload));
    TEST_ASSERT_EQUAL_UINT64(pole.selfId(), ackPayload.poleId);
    TEST_ASSERT_EQUAL_UINT32(777, ackPayload.routeEpoch);
    TEST_ASSERT_EQUAL_UINT8(1, ackPayload.routeApplyOk);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::RegStateWire::ACTIVE), ackPayload.appliedRegState);

    // 2. PendingRouteAssignQueue capacity, build failure retention, ACK confirmation & timeouts
    PendingRouteAssignQueue rq;
    for (uint64_t i = 1; i <= PendingRouteAssignQueue::kMaxEntries; ++i) {
        TEST_ASSERT_TRUE(rq.enqueue(0x5000ULL + i, 1000, static_cast<uint32_t>(i)));
    }
    TEST_ASSERT_FALSE(rq.enqueue(0x9999ULL, 1000, 99)); // Queue full!
    TEST_ASSERT_EQUAL_UINT32(1, rq.totalDroppedCapacity());

    DeferredRouteAssignEntry ent{};
    TEST_ASSERT_TRUE(rq.popNextReady(1000, ent));
    rq.reportBuildFailure(ent, 1050, true); // Must retain & retry, not silently drop!
    TEST_ASSERT_EQUAL_UINT32(1, rq.totalBuildFailures());
    TEST_ASSERT_EQUAL_UINT32(PendingRouteAssignQueue::kMaxEntries, static_cast<uint32_t>(rq.size()));

    rq.clear();
    TEST_ASSERT_TRUE(rq.enqueue(0x5001ULL, 2000, 50));
    TEST_ASSERT_TRUE(rq.popNextReady(2000, ent));
    rq.reportOutcome(ent, true, 2010);
    rq.trackAwaitingAck(ent.poleId, ent.routeEpoch, 2010, ent.ackTimeouts, 1000);
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(rq.awaitingAckCount()));

    // Wrong older epoch rejected
    TEST_ASSERT_FALSE(rq.confirmAck(0x5001ULL, 10));
    // First ACK timeout -> automatically re-queued for retry
    std::vector<DeferredRouteAssignEntry> requeued, timedOut;
    rq.pollAckTimeouts(3100, requeued, timedOut);
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(requeued.size()));
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(timedOut.size()));

    // Pop re-queued, TX again, wait second timeout -> exhausted timeout
    TEST_ASSERT_TRUE(rq.popNextReady(3100, ent));
    rq.reportOutcome(ent, true, 3110);
    rq.trackAwaitingAck(ent.poleId, ent.routeEpoch, 3110, ent.ackTimeouts, 1000);
    rq.pollAckTimeouts(4200, requeued, timedOut);
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(requeued.size()));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(timedOut.size()));
    TEST_ASSERT_EQUAL_UINT32(2, rq.totalAckTimeouts());
}

// Phase 5: Telegram Pending discovery notice state separation (queued vs attempted vs delivered)
void test_phase5_pending_notice_delivery_state_separation() {
    PoleRegistry reg;
    const uint64_t p1 = 0xAA01ULL;
    mesh::DiscoveryReportPayload rpt{};
    rpt.poleId = p1;
    rpt.selectedParentId = mesh::kGatewayNodeId;
    rpt.hopCount = 1;
    rpt.parentLinkScore = 90;

    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(DiscoveryOutcome::NEW_PENDING),
                            static_cast<uint8_t>(reg.onDiscoveryReport(rpt, 1000)));
    const PoleRecord* r = reg.find(p1);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(r->pendingNoticeQueued);
    TEST_ASSERT_FALSE(r->pendingNoticeDeliveryAttempted);
    TEST_ASSERT_FALSE(r->pendingNoticeDelivered);
    TEST_ASSERT_FALSE(r->pendingNotified);

    // Queueing fails first -> lastFailure recorded, retry allowed
    TEST_ASSERT_TRUE(reg.markPendingNoticeQueued(p1, false, "NOTICE_QUEUE_FULL"));
    TEST_ASSERT_EQUAL_STRING("NOTICE_QUEUE_FULL", r->pendingNoticeLastFailure.c_str());

    // Enqueue succeeds -> queued=true, STILL delivered=false (never confuse enqueue with Telegram send!)
    TEST_ASSERT_TRUE(reg.markPendingNoticeQueued(p1, true));
    TEST_ASSERT_TRUE(r->pendingNoticeQueued);
    TEST_ASSERT_FALSE(r->pendingNoticeDelivered);
    TEST_ASSERT_FALSE(r->pendingNotified);

    // Attempt fails (Wi-Fi down) -> retryCount=1, queued cleared, failure stored
    TEST_ASSERT_TRUE(reg.recordPendingNoticeResult(p1, false, "WIFI_DOWN"));
    TEST_ASSERT_FALSE(r->pendingNoticeQueued);
    TEST_ASSERT_TRUE(r->pendingNoticeDeliveryAttempted);
    TEST_ASSERT_FALSE(r->pendingNoticeDelivered);
    TEST_ASSERT_FALSE(r->pendingNotified);
    TEST_ASSERT_EQUAL_UINT32(1, r->pendingNoticeRetryCount);
    TEST_ASSERT_EQUAL_STRING("WIFI_DOWN", r->pendingNoticeLastFailure.c_str());

    // Recovery TX succeeds -> delivered=true and pendingNotified=true
    TEST_ASSERT_TRUE(reg.recordPendingNoticeResult(p1, true, ""));
    TEST_ASSERT_TRUE(r->pendingNoticeDelivered);
    TEST_ASSERT_TRUE(r->pendingNotified);
    TEST_ASSERT_EQUAL_STRING("NONE", r->pendingNoticeLastFailure.c_str());

    // Subsequent Discovery Report must NOT reset delivered flag (prevents duplicate spam)
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(DiscoveryOutcome::UPDATED_PENDING),
                            static_cast<uint8_t>(reg.onDiscoveryReport(rpt, 5000)));
    TEST_ASSERT_TRUE(reg.find(p1)->pendingNoticeDelivered);
}

// Phase 6: CommandManager active queue vs completed history separation (no silent active eviction > 64)
void test_phase6_command_manager_active_queue_and_history_separation() {
    CommandManager mgr;
    std::vector<CommandTargetSpec> batch;
    for (uint64_t i = 1; i <= 70; ++i) {
        batch.push_back({0x10000ULL + i, "P" + std::to_string(i)});
    }
    const auto res = mgr.enqueueTargets(batch, 1, CommandScope::ALL, 1000);
    TEST_ASSERT_EQUAL_UINT32(CommandManager::kMaxActiveCommands, static_cast<uint32_t>(res.queuedCount));
    TEST_ASSERT_EQUAL_UINT32(6, static_cast<uint32_t>(res.rejectedQueueFullCount));
    TEST_ASSERT_EQUAL_UINT32(64, static_cast<uint32_t>(mgr.activeCount()));
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(mgr.historyCount()));

    // Rejected target did NOT bump SEQ or evict first queued target
    TEST_ASSERT_EQUAL_UINT32(0, mgr.currentSeqForPole(0x10000ULL + 65));
    TEST_ASSERT_NOT_NULL(mgr.findByCommandId(res.commandIds.front()));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::QUEUED),
                            static_cast<uint8_t>(mgr.findByCommandId(res.commandIds.front())->status));

    // Superseding an ALREADY active Pole succeeds even at 64/64 capacity
    const auto supRes = mgr.enqueueTargets({{0x10001ULL, "P1"}}, 0, CommandScope::INDIVIDUAL, 1100);
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(supRes.queuedCount));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(supRes.supersededCount));
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(supRes.rejectedQueueFullCount));
    TEST_ASSERT_EQUAL_UINT32(64, static_cast<uint32_t>(mgr.activeCount()));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(mgr.historyCount()));

    // Confirm one existing active command (P2) -> frees an active slot cleanly
    PoleCommandRecord rec2 = *mgr.findByCommandId(res.commandIds[1]);
    TEST_ASSERT_TRUE(mgr.markSent(rec2.commandId, 1150));
    security::RelayAckPlain ack2{rec2.targetPoleId, rec2.commandId, rec2.seq, 0, 1, 1, 1, rec2.seq};
    PoleCommandRecord updated2{};
    TEST_ASSERT_TRUE(mgr.onAckReceived(ack2, 1160, updated2));
    TEST_ASSERT_EQUAL_UINT32(63, static_cast<uint32_t>(mgr.activeCount()));

    // Supersede another pole 70 times (> kMaxHistoryEntries=64) and confirm all 63 active entries survive!
    const uint64_t pChurn = 0x20001ULL;
    for (int k = 0; k < 70; ++k) {
        const auto s = mgr.enqueueTargets({{pChurn, "ChurnPole"}}, 1, CommandScope::INDIVIDUAL, 1200 + k);
        TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(s.queuedCount));
    }
    TEST_ASSERT_EQUAL_UINT32(CommandManager::kMaxHistoryEntries, static_cast<uint32_t>(mgr.historyCount()));
    TEST_ASSERT_EQUAL_UINT32(64, static_cast<uint32_t>(mgr.activeCount()));
    // Verify earlier active entry (res.commandIds[2]) was NEVER evicted by >64 history trims
    TEST_ASSERT_NOT_NULL(mgr.findByCommandId(res.commandIds[2]));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::QUEUED),
                            static_cast<uint8_t>(mgr.findByCommandId(res.commandIds[2])->status));
}

// Phase 9: Reboot relay restoration failure leaves relay UNKNOWN and surfaces failure reason
void test_phase9_boot_relay_restore_failure_keeps_unknown() {
    pole::PoleMeshNode poleFail(0x7777ULL);
    poleFail.relay().setConfig(26, pole::RelayPolarity::ACTIVE_HIGH);
    TEST_ASSERT_TRUE(poleFail.relay().begin());
    poleFail.relay().setSimulatedReadbackOverride(true, 0); // Force readback LOW when commanded HIGH

    PoleSchedule sched{};
    poleFail.restorePersistedState(mesh::RegStateWire::ACTIVE, 5, 1, sched, 5);
    TEST_ASSERT_TRUE(poleFail.bootRelayRestoreAttempted());
    TEST_ASSERT_TRUE(poleFail.bootRelayRestoreFailed());
    TEST_ASSERT_EQUAL_STRING("GPIO_READBACK_MISMATCH", poleFail.bootRelayRestoreReason());
    TEST_ASSERT_EQUAL_INT8(-1, poleFail.desiredRelayOn());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::UNKNOWN),
                            static_cast<uint8_t>(poleFail.relay().currentState()));

    // Healthy readback restores cleanly
    pole::PoleMeshNode poleOk(0x7778ULL);
    poleOk.relay().setConfig(26, pole::RelayPolarity::ACTIVE_HIGH);
    TEST_ASSERT_TRUE(poleOk.relay().begin());
    poleOk.restorePersistedState(mesh::RegStateWire::ACTIVE, 5, 1, sched, 5);
    TEST_ASSERT_TRUE(poleOk.bootRelayRestoreAttempted());
    TEST_ASSERT_FALSE(poleOk.bootRelayRestoreFailed());
    TEST_ASSERT_EQUAL_INT8(1, poleOk.desiredRelayOn());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::ON),
                            static_cast<uint8_t>(poleOk.relay().currentState()));
}

// Phase 10: UTF-8 Marathi safe text splitting, truncation, and directory button rendering
void test_phase10_utf8_marathi_splitting_and_registry_limits() {
    const std::string marathiName = "\xE0\xA4\xAE\xE0\xA5\x81\xE0\xA4\x96\xE0\xA5\x8D\xE0\xA4\xAF \xE0\xA4\x9A\xE0\xA5\x8C\xE0\xA4\x95 \xE0\xA4\x96\xE0\xA4\xBE\xE0\xA4\x82\xE0\xA4\xAC \xE0\xA5\xA7"; // मुख्य चौक खांब १
    const std::string marathiLoc  = "\xE0\xA4\xAA\xE0\xA5\x81\xE0\xA4\xA3\xE0\xA5\x87 \xE0\xA4\xB0\xE0\xA5\x8B\xE0\xA4\xA1";                                                   // पुणे रोड
    TEST_ASSERT_TRUE(telegram::TelegramPaginator::isValidUtf8(marathiName));
    TEST_ASSERT_TRUE(marathiName.size() > 32); // Exceeds ASCII 32 bytes, fits <= 32 UTF-8 chars!
    TEST_ASSERT_TRUE(telegram::TelegramPaginator::utf8CharCount(marathiName) <= 32);

    // Truncation at byte limits never cuts mid-UTF-8 codepoint
    for (size_t cap = 4; cap <= marathiName.size(); ++cap) {
        const std::string cut = telegram::TelegramPaginator::truncateUtf8Bytes(marathiName, cap);
        TEST_ASSERT_TRUE(cut.size() <= cap);
        TEST_ASSERT_TRUE(telegram::TelegramPaginator::isValidUtf8(cut));
    }

    // Splitting continuous Marathi UTF-8 stream without newlines never produces broken codepoints
    std::string stream;
    for (int i = 0; i < 60; ++i) {
        stream += marathiName;
    }
    const auto chunks = telegram::TelegramPaginator::splitMessageText(stream, 50);
    TEST_ASSERT_TRUE(chunks.size() > 2);
    std::string rebuilt;
    for (const auto& c : chunks) {
        TEST_ASSERT_TRUE(telegram::TelegramPaginator::isValidUtf8(c));
        TEST_ASSERT_TRUE(telegram::TelegramPaginator::utf8CharCount(c) <= 50);
        rebuilt += c;
    }
    TEST_ASSERT_EQUAL_STRING(stream.c_str(), rebuilt.c_str());

    // PoleRegistry & TelegramRouter accept Marathi name cleanly and render complete JSON labels
    PoleRegistry reg;
    const uint64_t p1 = 0xAA11ULL;
    mesh::DiscoveryReportPayload rpt{};
    rpt.poleId = p1; rpt.selectedParentId = mesh::kGatewayNodeId; rpt.hopCount = 1; rpt.parentLinkScore = 90;
    reg.onDiscoveryReport(rpt, 100);
    std::string err;
    TEST_ASSERT_TRUE(reg.registerPendingPole(p1, marathiName, marathiLoc, mesh::kGatewayNodeId, 100, err));

    TelegramRouter router;
    RouterInputContext ctx{};
    ctx.authorizedAdminChatId = "999";
    ctx.poles = reg.all();
    const auto out = router.handleIncoming("999", "cmd:poles:0", true, ctx);
    TEST_ASSERT_TRUE(out.shouldReply);
    TEST_ASSERT_TRUE(telegram::TelegramPaginator::isValidUtf8(out.inlineKeyboardJson));
    TEST_ASSERT_TRUE(out.inlineKeyboardJson.find(marathiName) != std::string::npos);
}

int main(int argc, char** argv) {
    UNITY_BEGIN();
    RUN_TEST(test_phase2_sx1278_rx_diag_and_framing_stages);
    RUN_TEST(test_phase3_active_only_parent_eligibility_forwarding_and_cycles);
    RUN_TEST(test_phase4_route_assign_ack_and_pending_queue_hardening);
    RUN_TEST(test_phase5_pending_notice_delivery_state_separation);
    RUN_TEST(test_phase6_command_manager_active_queue_and_history_separation);
    RUN_TEST(test_phase9_boot_relay_restore_failure_keeps_unknown);
    RUN_TEST(test_phase10_utf8_marathi_splitting_and_registry_limits);
    return UNITY_END();
}
