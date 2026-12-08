#include <unity.h>

#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "gateway_pins.h"
#include "gateway_reliability.h"
#include "link_quality.h"
#include "lora_radio_config.h"
#include "mesh_protocol.h"
#include "ota_boot_validator.h"
#include "pole_mesh_node.h"
#include "pole_pins.h"
#include "pole_registry.h"
#include "telegram_router.h"

using namespace mscb;

void setUp() {}
void tearDown() {}

namespace {

struct SimGatewayNotice {
    bool isNewPending = false;
    bool isRedetected = false;
    uint64_t poleId = 0;
    uint64_t parentId = 0;
    uint8_t hopCount = 0;
    int16_t rssi = -127;
    int8_t snrX4 = 0;
    uint8_t linkScore = 0;
};

// Mirrors GatewayMesh::handleIncomingPacket discovery, dedup, notice, and ROUTE_ASSIGN logic
class DiscoveryGatewayHarness {
public:
    PoleRegistry registry;
    mesh::PacketDeduplicator dedup;
    std::vector<SimGatewayNotice> notices;
    uint32_t nextPacketId = 1;
    uint32_t beaconSeq = 0;
    uint32_t discoveryRxCount = 0;
    uint32_t discoveryDecodeFailCount = 0;
    uint32_t wrongDestDropCount = 0;
    uint32_t crcRejectCount = 0;

    mesh::MeshPacket buildBeacon() {
        mesh::MeshPacket pkt{};
        pkt.msgType     = mesh::MeshMsgType::GATEWAY_BEACON;
        pkt.originId    = mesh::kGatewayNodeId;
        pkt.finalDestId = mesh::kBroadcastNodeId;
        pkt.prevHopId   = mesh::kGatewayNodeId;
        pkt.nextHopId   = mesh::kBroadcastNodeId;
        pkt.packetId    = nextPacketId++;
        pkt.hopCount    = 0;
        pkt.maxHops     = 1;
        mesh::GatewayBeaconPayload bp{++beaconSeq};
        TEST_ASSERT_TRUE(mesh::encodeGatewayBeacon(bp, pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
        return pkt;
    }

    bool ingestRawWire(const uint8_t* wire,
                       size_t wireLen,
                       int16_t rxRssi,
                       float rxSnr,
                       uint32_t nowMs,
                       mesh::MeshPacket* outRouteAssign = nullptr) {
        mesh::MeshPacket pkt;
        if (!mesh::decodePacket(wire, wireLen, pkt)) {
            ++crcRejectCount;
            return false;
        }
        return ingestPacket(pkt, rxRssi, rxSnr, nowMs, outRouteAssign);
    }

    bool ingestPacket(const mesh::MeshPacket& pkt,
                      int16_t rxRssi,
                      float rxSnr,
                      uint32_t nowMs,
                      mesh::MeshPacket* outRouteAssign = nullptr) {
        if (pkt.msgType == mesh::MeshMsgType::GATEWAY_BEACON ||
            pkt.msgType == mesh::MeshMsgType::POLE_BEACON) {
            return false;
        }
        if (pkt.nextHopId != mesh::kGatewayNodeId && pkt.nextHopId != mesh::kBroadcastNodeId) {
            return false;
        }
        if (dedup.seenAndRecord(pkt.originId, pkt.packetId)) {
            return false;
        }
        if (pkt.msgType != mesh::MeshMsgType::DISCOVERY_REPORT) {
            return false;
        }
        if (pkt.finalDestId != mesh::kGatewayNodeId) {
            ++wrongDestDropCount;
            return false;
        }
        mesh::DiscoveryReportPayload rpt;
        if (!mesh::decodeDiscoveryReport(pkt.payload, pkt.payloadLen, rpt)) {
            ++discoveryDecodeFailCount;
            return false;
        }
        if (rpt.poleId != pkt.originId || rpt.poleId <= mesh::kGatewayNodeId) {
            ++discoveryDecodeFailCount;
            return false;
        }
        ++discoveryRxCount;
        if (rpt.hopCount == 1 && rpt.selectedParentId == mesh::kGatewayNodeId) {
            rpt.parentRssi  = rxRssi;
            rpt.parentSnrX4 = static_cast<int8_t>(rxSnr * 4.0f);
        }

        const DiscoveryOutcome outcome = registry.onDiscoveryReport(rpt, nowMs);
        PoleRecord rec;
        if (const PoleRecord* found = registry.find(rpt.poleId)) {
            rec = *found;
            if (outcome == DiscoveryOutcome::NEW_PENDING && !rec.pendingNotified) {
                registry.markPendingNotified(rpt.poleId);
                notices.push_back({true, false, rpt.poleId, rec.recommendedParentId,
                                   rec.hopCount, rec.rssi, rec.snrX4, rec.linkScore});
            } else if (outcome == DiscoveryOutcome::REDETECTED_DELETED && !rec.redetectNotified) {
                registry.markRedetectNotified(rpt.poleId);
                notices.push_back({false, true, rpt.poleId, rec.recommendedParentId,
                                   rec.hopCount, rec.rssi, rec.snrX4, rec.linkScore});
            }
        }

        if (outRouteAssign) {
            *outRouteAssign = buildRouteAssign(rpt.poleId, nowMs);
        }
        return true;
    }

    mesh::MeshPacket buildRouteAssign(uint64_t poleId, uint32_t nowMs) {
        const PoleRecord* rec = registry.find(poleId);
        TEST_ASSERT_NOT_NULL(rec);

        std::vector<uint64_t> route;
        if (!registry.computeRouteTo(poleId, route) || route.empty()) {
            route.clear();
            route.push_back(poleId);
        }

        mesh::RouteAssignPayload assign{};
        assign.regState = static_cast<uint8_t>(
            rec->state == PoleRegState::ACTIVE
                ? mesh::RegStateWire::ACTIVE
                : (rec->state == PoleRegState::DELETED
                       ? mesh::RegStateWire::DELETED
                       : mesh::RegStateWire::UNREGISTERED_OR_PENDING));
        assign.assignedParentId = rec->parentId;
        assign.epoch            = nowMs / 1000UL;

        uint8_t inner[32];
        uint8_t innerLen = 0;
        TEST_ASSERT_TRUE(mesh::encodeRouteAssign(assign, inner, sizeof(inner), innerLen));

        mesh::MeshPacket pkt{};
        pkt.msgType     = mesh::MeshMsgType::ROUTE_ASSIGN;
        pkt.originId    = mesh::kGatewayNodeId;
        pkt.finalDestId = poleId;
        pkt.prevHopId   = mesh::kGatewayNodeId;
        pkt.nextHopId   = route[0];
        pkt.packetId    = nextPacketId++;
        pkt.hopCount    = 0;
        pkt.maxHops     = mesh::kMaxMeshHops;
        TEST_ASSERT_TRUE(mesh::wrapRouteEnvelope(route, inner, innerLen,
                                                 pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
        return pkt;
    }
};

class MockGatewayBootPlatform final : public ota::IOtaBootPlatform {
public:
    ota::OtaPartitionImageState partState = ota::OtaPartitionImageState::PENDING_VERIFY;
    uint32_t markValidCalls = 0;
    uint32_t rollbackCalls = 0;

    bool getRunningPartitionInfo(ota::OtaRunningPartitionInfo& outInfo) const override {
        outInfo = {true, 0x150000UL, 0x11, "app1", true, "5.0.0-phase5"};
        return true;
    }
    ota::OtaPartitionImageState getRunningPartitionState() const override { return partState; }
    uint32_t getLastInvalidPartitionAddress() const override { return 0; }
    bool isRollbackPossible() const override { return true; }
    bool markAppValidCancelRollback(int32_t& outErrCode) override {
        ++markValidCalls;
        partState = ota::OtaPartitionImageState::VALID;
        outErrCode = 0;
        return true;
    }
    bool markAppInvalidRollbackAndReboot(int32_t& outErrCode) override {
        ++rollbackCalls;
        outErrCode = 0;
        return true;
    }
};

} // namespace

// Tests 1 & 2: Gateway candidate FSPI pin map passes; legacy GPIO19/GPIO23 rejected.
void test_gateway_candidate_pins_valid_and_legacy_rejected() {
    const auto& gw = hardware::kGatewayLoraPins;
    TEST_ASSERT_EQUAL_INT8(10, gw.nss);
    TEST_ASSERT_EQUAL_INT8(14, gw.rst);
    TEST_ASSERT_EQUAL_INT8(2, gw.dio0);
    TEST_ASSERT_EQUAL_INT8(12, gw.sck);
    TEST_ASSERT_EQUAL_INT8(13, gw.miso);
    TEST_ASSERT_EQUAL_INT8(11, gw.mosi);

    const auto okReport = hardware::validateGatewayLoraPins(gw, true);
    TEST_ASSERT_TRUE(okReport.validForBoard);
    TEST_ASSERT_FALSE(okReport.hasWarnings);
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(okReport.issueCount));

    const auto& legacy = hardware::kSuppliedGatewayLoraPins;
    const auto badReport = hardware::validateGatewayLoraPins(legacy, true);
    TEST_ASSERT_FALSE(badReport.validForBoard);
    bool rejected19 = false;
    bool rejected23 = false;
    for (size_t i = 0; i < badReport.issueCount; ++i) {
        if (badReport.issues[i].gpio == 19 && badReport.issues[i].fatal) rejected19 = true;
        if (badReport.issues[i].gpio == 23 && badReport.issues[i].fatal) rejected23 = true;
    }
    TEST_ASSERT_TRUE(rejected19);
    TEST_ASSERT_TRUE(rejected23);
}

// Tests 3 & 4: Pole GPIO mapping matches owner-locked wiring (DIO0=2, Relay=26) and catches DIO0=33 mismatch.
void test_pole_easyeda_pin_mapping_and_dio0_regression() {
    const auto& polePins = pole::kConfigurablePoleLoraPins;
    TEST_ASSERT_EQUAL_INT8(5, polePins.nss);
    TEST_ASSERT_EQUAL_INT8(14, polePins.rst);
    TEST_ASSERT_EQUAL_INT8(2, polePins.dio0);
    TEST_ASSERT_EQUAL_INT8(18, polePins.sck);
    TEST_ASSERT_EQUAL_INT8(19, polePins.miso);
    TEST_ASSERT_EQUAL_INT8(23, polePins.mosi);
    TEST_ASSERT_EQUAL_INT8(26, POLE_RELAY_PIN);

    TEST_ASSERT_TRUE(pole::validatePoleLoraPins(polePins));
    TEST_ASSERT_TRUE(pole::matchesEasyEdaPoleLoraPins(polePins));

    // Catch DIO0=33 mismatch against owner-locked DIO0=2
    const pole::PoleLoraPins wrongDio33{5, 14, 33, 18, 19, 23};
    TEST_ASSERT_FALSE(pole::matchesEasyEdaPoleLoraPins(wrongDio33));
    TEST_ASSERT_EQUAL_INT(2, POLE_LORA_DIO0);
}

// Tests 5, 6, 7, 8, 9, 10, 16, 17, 18:
// Gateway Beacon encode/decode -> Pole RX -> Direct parent -> Discovery report ->
// Gateway single Pending record -> Single Telegram notice -> Duplicate update -> Deleted Pole protection.
void test_direct_pole_discovery_registration_and_telegram_notice() {
    DiscoveryGatewayHarness gw;
    const uint64_t poleId = mesh::normalizePoleIdFromMac(0x246F28AABBCCULL);
    TEST_ASSERT_TRUE(poleId > mesh::kGatewayNodeId);

    pole::PoleMeshNode poleNode(poleId);

    // 5. Gateway Beacon encode/decode
    const mesh::MeshPacket beacon = gw.buildBeacon();
    uint8_t beaconWire[mesh::kMaxPacketBytes];
    size_t beaconWireLen = 0;
    TEST_ASSERT_TRUE(mesh::encodePacket(beacon, beaconWire, sizeof(beaconWire), beaconWireLen));
    mesh::MeshPacket rxBeacon;
    TEST_ASSERT_TRUE(mesh::decodePacket(beaconWire, beaconWireLen, rxBeacon));
    TEST_ASSERT_EQUAL_UINT64(mesh::kGatewayNodeId, rxBeacon.originId);
    TEST_ASSERT_EQUAL_UINT64(mesh::kBroadcastNodeId, rxBeacon.finalDestId);
    TEST_ASSERT_EQUAL_UINT64(mesh::kBroadcastNodeId, rxBeacon.nextHopId);
    mesh::GatewayBeaconPayload bp;
    TEST_ASSERT_TRUE(mesh::decodeGatewayBeacon(rxBeacon.payload, rxBeacon.payloadLen, bp));
    TEST_ASSERT_EQUAL_UINT32(1, bp.gatewaySeq);

    // 6 & 7. Pole receives Beacon and selects Gateway as direct parent
    poleNode.onReceivePacket(rxBeacon, -64, 9.5f, 1000);
    TEST_ASSERT_EQUAL_UINT32(1, poleNode.gatewayBeaconRxCount());
    TEST_ASSERT_TRUE(poleNode.hasParent());
    TEST_ASSERT_EQUAL_UINT64(mesh::kGatewayNodeId, poleNode.primaryParentId());
    TEST_ASSERT_EQUAL_UINT8(1, poleNode.hopCount());

    // 8. Pole queues DISCOVERY_REPORT (unencrypted, no AES key required)
    poleNode.tick(1000);
    TEST_ASSERT_FALSE(poleNode.isSecurityReady());
    TEST_ASSERT_TRUE(poleNode.discoveryQueuedCount() >= 1);

    mesh::MeshPacket txPkt;
    bool foundReport = false;
    uint8_t rptWire[mesh::kMaxPacketBytes];
    size_t rptWireLen = 0;
    while (poleNode.popTxPacket(txPkt)) {
        if (txPkt.msgType == mesh::MeshMsgType::DISCOVERY_REPORT) {
            TEST_ASSERT_EQUAL_UINT64(poleId, txPkt.originId);
            TEST_ASSERT_EQUAL_UINT64(mesh::kGatewayNodeId, txPkt.finalDestId);
            TEST_ASSERT_EQUAL_UINT64(mesh::kGatewayNodeId, txPkt.nextHopId);
            TEST_ASSERT_TRUE(mesh::encodePacket(txPkt, rptWire, sizeof(rptWire), rptWireLen));
            foundReport = true;
        }
    }
    TEST_ASSERT_TRUE(foundReport);

    // 9, 10, 18. Gateway receives report, creates 1 Pending Pole, emits 1 Telegram notice
    mesh::MeshPacket routeAssignPkt{};
    TEST_ASSERT_TRUE(gw.ingestRawWire(rptWire, rptWireLen, -63, 9.0f, 1100, &routeAssignPkt));
    TEST_ASSERT_EQUAL_UINT32(1, gw.discoveryRxCount);
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(gw.registry.count()));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(gw.registry.listByState(PoleRegState::PENDING).size()));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(gw.notices.size()));
    TEST_ASSERT_TRUE(gw.notices[0].isNewPending);
    TEST_ASSERT_EQUAL_UINT64(poleId, gw.notices[0].poleId);
    TEST_ASSERT_EQUAL_UINT64(mesh::kGatewayNodeId, gw.notices[0].parentId);
    TEST_ASSERT_EQUAL_UINT8(1, gw.notices[0].hopCount);

    // Pole receives ROUTE_ASSIGN from Gateway
    poleNode.onReceivePacket(routeAssignPkt, -63, 9.0f, 1200);
    TEST_ASSERT_EQUAL_UINT32(1, poleNode.routeAssignRxCount());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::RegStateWire::UNREGISTERED_OR_PENDING),
                            static_cast<uint8_t>(poleNode.regState()));

    // Verify Pole is visible in Telegram Pending Registration list
    TelegramRouter router;
    RouterInputContext ctx;
    ctx.authorizedAdminChatId = "10001";
    ctx.poles = gw.registry.all();
    const auto pndReply = router.handleIncoming("10001", "cmd:pending:0", true, ctx);
    TEST_ASSERT_TRUE(pndReply.replyText.find("Pending Poles (1)") != std::string::npos);
    TEST_ASSERT_TRUE(pndReply.inlineKeyboardJson.find("pv:" + mesh::formatNodeId(poleId)) != std::string::npos);

    // 16. Duplicate/periodic fresh discovery report updates metrics without duplicate records or repeated notices
    poleNode.onReceivePacket(gw.buildBeacon(), -64, 9.0f, 12000);
    poleNode.tick(12000);
    while (poleNode.popTxPacket(txPkt)) {
        if (txPkt.msgType == mesh::MeshMsgType::DISCOVERY_REPORT) {
            TEST_ASSERT_TRUE(mesh::encodePacket(txPkt, rptWire, sizeof(rptWire), rptWireLen));
            TEST_ASSERT_TRUE(gw.ingestRawWire(rptWire, rptWireLen, -68, 7.5f, 12100));
        }
    }
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(gw.registry.count()));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(gw.notices.size()));
    TEST_ASSERT_EQUAL_INT16(-68, gw.registry.find(poleId)->rssi);

    // 17. Register -> Delete -> Re-detection must NOT auto-activate and keeps DELETED state
    std::string err;
    TEST_ASSERT_TRUE(gw.registry.registerPendingPole(poleId, "Pole-A", "Main St", mesh::kGatewayNodeId, 200, err));
    TEST_ASSERT_TRUE(gw.registry.deletePole(poleId, 210, err));

    poleNode.onReceivePacket(gw.buildBeacon(), -64, 9.0f, 23000);
    poleNode.tick(23000);
    bool sawRedetectRpt = false;
    while (poleNode.popTxPacket(txPkt)) {
        if (txPkt.msgType == mesh::MeshMsgType::DISCOVERY_REPORT) {
            TEST_ASSERT_TRUE(mesh::encodePacket(txPkt, rptWire, sizeof(rptWire), rptWireLen));
            mesh::MeshPacket delRoute{};
            TEST_ASSERT_TRUE(gw.ingestRawWire(rptWire, rptWireLen, -65, 8.0f, 23100, &delRoute));
            poleNode.onReceivePacket(delRoute, -65, 8.0f, 23200);
            sawRedetectRpt = true;
        }
    }
    TEST_ASSERT_TRUE(sawRedetectRpt);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(PoleRegState::DELETED),
                            static_cast<uint8_t>(gw.registry.find(poleId)->state));
    TEST_ASSERT_TRUE(gw.registry.find(poleId)->redetectedAfterDelete);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::RegStateWire::DELETED),
                            static_cast<uint8_t>(poleNode.regState()));
}

// Tests 11, 12, 13: Indirect discovery through 1 intermediate Pole and 3-hop chain,
// preserving originId and finalDestId.
void test_indirect_2hop_and_3hop_discovery_preserving_origin_and_dest() {
    DiscoveryGatewayHarness gw;
    const uint64_t p1Id = 0x100000000001ULL;
    const uint64_t p2Id = 0x200000000002ULL;
    const uint64_t p3Id = 0x300000000003ULL;

    pole::PoleMeshNode p1(p1Id);
    pole::PoleMeshNode p2(p2Id);
    pole::PoleMeshNode p3(p3Id);

    auto relayStep = [&](uint32_t nowMs) {
        p1.tick(nowMs);
        p2.tick(nowMs);
        p3.tick(nowMs);

        for (int round = 0; round < 6; ++round) {
            bool any = false;
            mesh::MeshPacket tx;
            while (p1.popTxPacket(tx)) {
                any = true;
                uint8_t wire[mesh::kMaxPacketBytes];
                size_t wireLen = 0;
                TEST_ASSERT_TRUE(mesh::encodePacket(tx, wire, sizeof(wire), wireLen));
                // P1 can reach Gateway and P2
                if (tx.nextHopId == mesh::kGatewayNodeId || tx.nextHopId == mesh::kBroadcastNodeId) {
                    if (tx.msgType == mesh::MeshMsgType::DISCOVERY_REPORT) {
                        // Verify P2/P3 forwarded discovery preserves original originId and Gateway finalDestId
                        if (tx.originId == p2Id || tx.originId == p3Id) {
                            TEST_ASSERT_EQUAL_UINT64(mesh::kGatewayNodeId, tx.finalDestId);
                            TEST_ASSERT_EQUAL_UINT64(p1Id, tx.prevHopId);
                            TEST_ASSERT_EQUAL_UINT64(mesh::kGatewayNodeId, tx.nextHopId);
                        }
                    }
                    gw.ingestRawWire(wire, wireLen, -65, 9.0f, nowMs);
                }
                p2.onReceivePacket(tx, -66, 8.5f, nowMs);
            }
            while (p2.popTxPacket(tx)) {
                any = true;
                // P2 can reach P1 and P3 (cannot reach Gateway directly!)
                p1.onReceivePacket(tx, -66, 8.5f, nowMs);
                p3.onReceivePacket(tx, -67, 8.0f, nowMs);
            }
            while (p3.popTxPacket(tx)) {
                any = true;
                // P3 can only reach P2
                p2.onReceivePacket(tx, -67, 8.0f, nowMs);
            }
            if (!any) break;
        }
    };

    for (uint32_t t = 1000; t <= 4000; t += 3000) {
        p1.onReceivePacket(gw.buildBeacon(), -65, 9.0f, t);
        relayStep(t);
    }

    // Updated for Phase 3 Active-only parent rule:
    // PENDING P1 cannot advertise itself as a parent or forward for P2 yet.
    TEST_ASSERT_EQUAL_UINT8(1, p1.hopCount());
    TEST_ASSERT_FALSE(p2.hasParent());

    // Admin registers P1 -> Gateway sends ROUTE_ASSIGN(ACTIVE) -> P1 can now parent P2
    std::string err;
    TEST_ASSERT_TRUE(gw.registry.registerPendingPole(p1Id, "P1", "Rd 1", mesh::kGatewayNodeId, 10, err));
    p1.onReceivePacket(gw.buildRouteAssign(p1Id, 5000), -65, 9.0f, 5000);
    p1.tick(6000);
    for (uint32_t t = 6000; t <= 11000; t += 5000) {
        p1.onReceivePacket(gw.buildBeacon(), -65, 9.0f, t);
        relayStep(t);
    }

    TEST_ASSERT_EQUAL_UINT8(2, p2.hopCount());
    TEST_ASSERT_EQUAL_UINT64(p1Id, p2.primaryParentId());
    TEST_ASSERT_FALSE(p3.hasParent()); // PENDING P2 cannot parent P3 yet

    // Admin registers P2 -> P1 forwards ROUTE_ASSIGN(ACTIVE) to P2 -> P2 can now parent P3
    TEST_ASSERT_TRUE(gw.registry.registerPendingPole(p2Id, "P2", "Rd 2", p1Id, 11, err));
    p1.onReceivePacket(gw.buildRouteAssign(p2Id, 12000), -65, 9.0f, 12000);
    relayStep(12000);
    for (uint32_t t = 13000; t <= 18000; t += 5000) {
        p1.onReceivePacket(gw.buildBeacon(), -65, 9.0f, t);
        relayStep(t);
    }
    relayStep(18100); // Flush P3's DISCOVERY_REPORT via ACTIVE P2 -> ACTIVE P1 -> Gateway

    TEST_ASSERT_EQUAL_UINT8(1, p1.hopCount());
    TEST_ASSERT_EQUAL_UINT8(2, p2.hopCount());
    TEST_ASSERT_EQUAL_UINT8(3, p3.hopCount());
    TEST_ASSERT_EQUAL_UINT64(p1Id, p2.primaryParentId());
    TEST_ASSERT_EQUAL_UINT64(p2Id, p3.primaryParentId());

    const PoleRecord* rec2 = gw.registry.find(p2Id);
    const PoleRecord* rec3 = gw.registry.find(p3Id);
    TEST_ASSERT_NOT_NULL(rec2);
    TEST_ASSERT_NOT_NULL(rec3);
    TEST_ASSERT_EQUAL_UINT8(2, rec2->hopCount);
    TEST_ASSERT_EQUAL_UINT64(p1Id, rec2->recommendedParentId);
    TEST_ASSERT_EQUAL_UINT8(3, rec3->hopCount);
    TEST_ASSERT_EQUAL_UINT64(p2Id, rec3->recommendedParentId);
    TEST_ASSERT_EQUAL_UINT32(3, static_cast<uint32_t>(gw.notices.size()));
}

// Tests 14 & 15: Parent loss triggers discovery retry; queue-full does not suppress discovery.
void test_parent_loss_and_queue_saturation_retry_discovery() {
    const uint64_t poleId = 0x444400000001ULL;
    pole::PoleMeshNode node(poleId);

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

    node.onReceivePacket(gwB, -65, 9.0f, 1000);
    node.tick(1000);
    mesh::MeshPacket drain;
    while (node.popTxPacket(drain)) {}
    const uint32_t initialDisc = node.discoveryQueuedCount();
    TEST_ASSERT_EQUAL_UINT32(1, initialDisc);

    // 14. Lose parent after neighborTimeoutMs (15000 ms)
    node.tick(17000);
    TEST_ASSERT_FALSE(node.hasParent());
    TEST_ASSERT_EQUAL_UINT32(1, node.parentLossCount());

    // Parent returns -> new discovery report triggered immediately!
    gwB.packetId = 2;
    gbp.gatewaySeq = 2;
    TEST_ASSERT_TRUE(mesh::encodeGatewayBeacon(gbp, gwB.payload, sizeof(gwB.payload), gwB.payloadLen));
    node.onReceivePacket(gwB, -65, 9.0f, 18000);
    TEST_ASSERT_TRUE(node.hasParent());

    // 15. Saturate txQueue_ to full capacity (32) with MESH_PING replies before tick() runs
    for (uint32_t i = 0; i < pole::PoleMeshNode::kMaxTxQueueSize; ++i) {
        mesh::MeshPacket ping{};
        ping.msgType     = mesh::MeshMsgType::MESH_PING;
        ping.originId    = mesh::kGatewayNodeId;
        ping.finalDestId = poleId;
        ping.prevHopId   = mesh::kGatewayNodeId;
        ping.nextHopId   = poleId;
        ping.packetId    = 100 + i;
        ping.maxHops     = mesh::kMaxMeshHops;
        mesh::MeshPingPayload pp{i + 1, 18000};
        TEST_ASSERT_TRUE(mesh::encodeMeshPing(pp, ping.payload, sizeof(ping.payload), ping.payloadLen));
        node.onReceivePacket(ping, -65, 9.0f, 18000);
    }
    TEST_ASSERT_EQUAL_UINT32(pole::PoleMeshNode::kMaxTxQueueSize,
                             static_cast<uint32_t>(node.txQueueSize()));

    // Queue is saturated -> discovery fails enqueue cleanly without clearing discoveryPending_
    node.tick(18100);
    TEST_ASSERT_EQUAL_UINT32(initialDisc, node.discoveryQueuedCount());

    // Drain saturated queue -> next tick retries and succeeds!
    while (node.popTxPacket(drain)) {}
    node.tick(18200);
    TEST_ASSERT_EQUAL_UINT32(initialDisc + 1, node.discoveryQueuedCount());
    TEST_ASSERT_TRUE(node.discoveryRetryCount() >= 1);

    bool sawRetryDiscovery = false;
    while (node.popTxPacket(drain)) {
        if (drain.msgType == mesh::MeshMsgType::DISCOVERY_REPORT) {
            sawRetryDiscovery = true;
        }
    }
    TEST_ASSERT_TRUE(sawRetryDiscovery);
}

// Tests 19, 20, 21 & Phase C Gateway radio health check:
// Invalid CRC, wrong final destination, invalid/mismatched discovery payload rejected,
// and Gateway boot health rejects blocked LoRa radio.
void test_invalid_packets_rejected_and_gateway_radio_health_required() {
    DiscoveryGatewayHarness gw;
    const uint64_t poleId = 0x555500000001ULL;

    mesh::DiscoveryReportPayload validRpt{};
    validRpt.poleId           = poleId;
    validRpt.selectedParentId = mesh::kGatewayNodeId;
    validRpt.hopCount         = 1;
    validRpt.parentRssi       = -68;
    validRpt.parentSnrX4      = 32;
    validRpt.parentLinkScore  = 85;
    validRpt.pathScore        = 85;

    mesh::MeshPacket pkt{};
    pkt.msgType     = mesh::MeshMsgType::DISCOVERY_REPORT;
    pkt.originId    = poleId;
    pkt.finalDestId = mesh::kGatewayNodeId;
    pkt.prevHopId   = poleId;
    pkt.nextHopId   = mesh::kGatewayNodeId;
    pkt.packetId    = 1;
    pkt.maxHops     = mesh::kMaxMeshHops;
    TEST_ASSERT_TRUE(mesh::encodeDiscoveryReport(validRpt, pkt.payload, sizeof(pkt.payload), pkt.payloadLen));

    uint8_t wire[mesh::kMaxPacketBytes];
    size_t wireLen = 0;
    TEST_ASSERT_TRUE(mesh::encodePacket(pkt, wire, sizeof(wire), wireLen));

    // 19. Invalid CRC packet rejected
    uint8_t badCrc[mesh::kMaxPacketBytes];
    std::memcpy(badCrc, wire, wireLen);
    badCrc[wireLen - 1] ^= 0x5A;
    TEST_ASSERT_FALSE(gw.ingestRawWire(badCrc, wireLen, -68, 8.0f, 1000));
    TEST_ASSERT_EQUAL_UINT32(1, gw.crcRejectCount);
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(gw.registry.count()));

    // 20. Wrong final destination rejected
    mesh::MeshPacket wrongDest = pkt;
    wrongDest.finalDestId = 0x999900000001ULL;
    wrongDest.packetId = 2;
    TEST_ASSERT_FALSE(gw.ingestPacket(wrongDest, -68, 8.0f, 1100));
    TEST_ASSERT_EQUAL_UINT32(1, gw.wrongDestDropCount);
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(gw.registry.count()));

    // 21a. Truncated discovery payload rejected
    mesh::MeshPacket truncPkt = pkt;
    truncPkt.packetId = 3;
    truncPkt.payloadLen = 10;
    TEST_ASSERT_FALSE(gw.ingestPacket(truncPkt, -68, 8.0f, 1200));
    TEST_ASSERT_EQUAL_UINT32(1, gw.discoveryDecodeFailCount);

    // 21b. Spoofed/mismatched originId != rpt.poleId rejected
    mesh::MeshPacket spoofPkt = pkt;
    spoofPkt.packetId = 4;
    spoofPkt.originId = 0x777700000001ULL;
    TEST_ASSERT_FALSE(gw.ingestPacket(spoofPkt, -68, 8.0f, 1300));
    TEST_ASSERT_EQUAL_UINT32(2, gw.discoveryDecodeFailCount);
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(gw.registry.count()));

    // Phase C check: Gateway intended for LoRa mesh cannot pass local health when radio is unavailable
    MockGatewayBootPlatform plat;
    ota::OtaBootValidator gwVal(&plat);
    gwVal.begin(100, 1, 0x150000UL, 0);

    ota::OtaLocalHealthChecks badRadioChecks{};
    badRadioChecks.runningPartitionValid = true;
    badRadioChecks.appDescReadable       = true;
    badRadioChecks.sessionMatchesTarget  = true;
    badRadioChecks.nvsAccessible         = true;
    badRadioChecks.identityValid         = true;
    badRadioChecks.configValid           = true;
    badRadioChecks.securityRequired      = false;
    badRadioChecks.radioRequired         = true;
    badRadioChecks.radioInitialized      = false;
    badRadioChecks.storageHealthy        = true;
    badRadioChecks.meshInitialized       = true;
    badRadioChecks.servicesInitialized   = true;
    badRadioChecks.fatalInitError        = !badRadioChecks.allRequiredPassed();
    badRadioChecks.fatalReason           = badRadioChecks.describeFailure();

    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::ROLLBACK_REQUESTED),
                            static_cast<uint8_t>(gwVal.evaluate(badRadioChecks, 200)));
    TEST_ASSERT_EQUAL_UINT32(0, plat.markValidCalls);
    TEST_ASSERT_EQUAL_UINT32(1, plat.rollbackCalls);
}

void test_pole_discovery_tx_stagger_prevents_multi_pole_collision() {
    DiscoveryGatewayHarness gw;
    const mesh::MeshPacket beacon = gw.buildBeacon();

    const uint64_t poleZeroId = mesh::normalizePoleIdFromMac(0x246F28AA0001ULL);
    const uint64_t poleAId    = mesh::normalizePoleIdFromMac(0x246F28AA0002ULL);
    const uint64_t poleBId    = mesh::normalizePoleIdFromMac(0x246F28AA0003ULL);

    pole::PoleMeshConfig cfgZero; // Default txStaggerMs == 0 preserves immediate transmission
    pole::PoleMeshConfig cfgA;
    cfgA.txStaggerMs = 150;
    pole::PoleMeshConfig cfgB;
    cfgB.txStaggerMs = 450;

    pole::PoleMeshNode poleZero(poleZeroId, cfgZero);
    pole::PoleMeshNode poleA(poleAId, cfgA);
    pole::PoleMeshNode poleB(poleBId, cfgB);

    // All Poles hear the same Gateway beacon at t=1000
    poleZero.onReceivePacket(beacon, -64, 9.0f, 1000);
    poleA.onReceivePacket(beacon, -65, 8.5f, 1000);
    poleB.onReceivePacket(beacon, -66, 8.0f, 1000);

    // At t=1000: zero-stagger Pole queues immediately; staggered Poles hold off
    poleZero.tick(1000);
    poleA.tick(1000);
    poleB.tick(1000);
    TEST_ASSERT_EQUAL_UINT32(1, poleZero.discoveryQueuedCount());
    TEST_ASSERT_EQUAL_UINT32(0, poleA.discoveryQueuedCount());
    TEST_ASSERT_EQUAL_UINT32(0, poleB.discoveryQueuedCount());

    // Just before poleA window opens (t=1149): still deferred
    poleA.tick(1149);
    poleB.tick(1149);
    TEST_ASSERT_EQUAL_UINT32(0, poleA.discoveryQueuedCount());
    TEST_ASSERT_EQUAL_UINT32(0, poleB.discoveryQueuedCount());

    // At t=1150: poleA transmits while poleB continues waiting until t=1450
    poleA.tick(1150);
    poleB.tick(1150);
    TEST_ASSERT_EQUAL_UINT32(1, poleA.discoveryQueuedCount());
    TEST_ASSERT_EQUAL_UINT32(0, poleB.discoveryQueuedCount());

    poleB.tick(1449);
    TEST_ASSERT_EQUAL_UINT32(0, poleB.discoveryQueuedCount());
    poleB.tick(1450);
    TEST_ASSERT_EQUAL_UINT32(1, poleB.discoveryQueuedCount());

    // Both staggered Poles' discovery packets register as distinct PENDING entries at Gateway
    auto forwardDiscovery = [&gw](pole::PoleMeshNode& node, uint32_t rxMs) {
        mesh::MeshPacket txPkt;
        uint8_t wire[mesh::kMaxPacketBytes];
        size_t wireLen = 0;
        bool queued = false;
        while (node.popTxPacket(txPkt)) {
            if (txPkt.msgType == mesh::MeshMsgType::DISCOVERY_REPORT) {
                TEST_ASSERT_TRUE(mesh::encodePacket(txPkt, wire, sizeof(wire), wireLen));
                TEST_ASSERT_TRUE(gw.ingestRawWire(wire, wireLen, -65, 8.5f, rxMs));
                queued = true;
            }
        }
        return queued;
    };
    TEST_ASSERT_TRUE(forwardDiscovery(poleA, 1160));
    TEST_ASSERT_TRUE(forwardDiscovery(poleB, 1460));
    TEST_ASSERT_EQUAL_UINT32(2, static_cast<uint32_t>(gw.registry.listByState(PoleRegState::PENDING).size()));
    TEST_ASSERT_EQUAL_UINT32(2, static_cast<uint32_t>(gw.notices.size()));
}

void test_telegram_lora_reply_reports_active_esp32s3_pins() {
    TelegramRouter router;
    RouterInputContext ctx;
    ctx.authorizedAdminChatId = "10001";
    ctx.loraSummary = "READY";
    ctx.meshSecurityReady = true;

    const auto out = router.handleIncoming("10001", "/lora", false, ctx);
    TEST_ASSERT_TRUE(out.shouldReply);
    TEST_ASSERT_TRUE(out.replyText.find("NSS=10 RST=14 DIO0=2 SCK=12 MISO=13 MOSI=11 (3.3V)") != std::string::npos);
    TEST_ASSERT_TRUE(out.replyText.find("NSS=5") == std::string::npos);
    TEST_ASSERT_TRUE(out.replyText.find("AES-128-GCM Active") != std::string::npos);
}

void test_gateway_rx_pipeline_stages_rejections_and_discovery_diagnostics() {
    PoleRegistry reg;
    mesh::PacketDeduplicator dedup;
    GatewayRxPipelineStats rxStats{};

    const uint64_t poleId = 0x50D3F8F57630ULL;

    auto makeRawDiscovery = [&](uint64_t origin, uint64_t dest, uint64_t nextHop, uint64_t rptPole, uint32_t pktId,
                                std::vector<uint8_t>& outWire) {
        mesh::DiscoveryReportPayload rpt{};
        rpt.poleId           = rptPole;
        rpt.selectedParentId = mesh::kGatewayNodeId;
        rpt.hopCount         = 1;
        rpt.parentRssi       = -41;
        rpt.parentSnrX4      = 36;
        rpt.parentLinkScore  = 96;
        rpt.pathScore        = 96;

        mesh::MeshPacket pkt{};
        pkt.msgType     = mesh::MeshMsgType::DISCOVERY_REPORT;
        pkt.originId    = origin;
        pkt.finalDestId = dest;
        pkt.prevHopId   = origin;
        pkt.nextHopId   = nextHop;
        pkt.packetId    = pktId;
        pkt.hopCount    = 0;
        pkt.maxHops     = mesh::kMaxMeshHops;
        TEST_ASSERT_TRUE(mesh::encodeDiscoveryReport(rpt, pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
        uint8_t raw[mesh::kMaxPacketBytes]{};
        size_t len = 0;
        TEST_ASSERT_TRUE(mesh::encodePacket(pkt, raw, sizeof(raw), len));
        outWire.assign(raw, raw + len);
    };

    // 1. Corrupt CRC -> DECODE_FAILED + PACKET_CRC16_FAIL
    std::vector<uint8_t> badCrc;
    makeRawDiscovery(poleId, mesh::kGatewayNodeId, mesh::kGatewayNodeId, poleId, 1, badCrc);
    badCrc.back() ^= 0xFF;
    mesh::MeshPacket parsed{};
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(GatewayRawDecodeOutcome::DECODE_FAILED),
                            static_cast<uint8_t>(decodeAndValidateGatewayFrame(
                                badCrc.data(), badCrc.size(), -55, 8.0f, 1000, dedup, rxStats, parsed)));
    TEST_ASSERT_EQUAL_UINT32(1, rxStats.rawRxPacketCount);
    TEST_ASSERT_EQUAL_UINT32(1, rxStats.packetDecodeFailCount);
    TEST_ASSERT_EQUAL_UINT32(1, rxStats.decodeCrc16FailCount);
    TEST_ASSERT_EQUAL_STRING("PACKET_CRC16_FAIL", rxStats.lastRejectionReason);
    TEST_ASSERT_EQUAL_UINT32(1000, rxStats.lastRejectionMs);

    // 2. Wrong protocol version -> DECODE_FAILED + WRONG_PROTOCOL_VERSION
    std::vector<uint8_t> badVer;
    makeRawDiscovery(poleId, mesh::kGatewayNodeId, mesh::kGatewayNodeId, poleId, 2, badVer);
    badVer[2] = 99;
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(GatewayRawDecodeOutcome::DECODE_FAILED),
                            static_cast<uint8_t>(decodeAndValidateGatewayFrame(
                                badVer.data(), badVer.size(), -54, 8.0f, 1100, dedup, rxStats, parsed)));
    TEST_ASSERT_EQUAL_UINT32(1, rxStats.wrongProtocolVersionCount);
    TEST_ASSERT_EQUAL_STRING("WRONG_PROTOCOL_VERSION", rxStats.lastRejectionReason);

    // 3. Invalid originId (0) -> PROTOCOL_REJECTED + discoveryRejectedCount
    std::vector<uint8_t> badOrigin;
    makeRawDiscovery(0, mesh::kGatewayNodeId, mesh::kGatewayNodeId, poleId, 3, badOrigin);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(GatewayRawDecodeOutcome::PROTOCOL_REJECTED),
                            static_cast<uint8_t>(decodeAndValidateGatewayFrame(
                                badOrigin.data(), badOrigin.size(), -53, 8.0f, 1200, dedup, rxStats, parsed)));
    TEST_ASSERT_EQUAL_UINT32(1, rxStats.protocolRejectionCount);
    TEST_ASSERT_EQUAL_UINT32(1, rxStats.discoveryRejectedCount);
    TEST_ASSERT_EQUAL_STRING("INVALID_ORIGIN_ID", rxStats.lastRejectionReason);

    // 4. Discovery payload origin mismatch -> rejected by processGatewayDiscoveryReport
    std::vector<uint8_t> rptMismatch;
    makeRawDiscovery(poleId, mesh::kGatewayNodeId, mesh::kGatewayNodeId, 0xF8E8E5FE8CE0ULL, 4, rptMismatch);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(GatewayRawDecodeOutcome::DECODE_OK),
                            static_cast<uint8_t>(decodeAndValidateGatewayFrame(
                                rptMismatch.data(), rptMismatch.size(), -52, 8.0f, 1300, dedup, rxStats, parsed)));
    mesh::DiscoveryReportPayload outRpt{};
    DiscoveryOutcome outOutcome = DiscoveryOutcome::IGNORED_INVALID;
    TEST_ASSERT_FALSE(processGatewayDiscoveryReport(
        parsed, -52, 8.0f, 1300, reg, rxStats, outRpt, outOutcome, true));
    TEST_ASSERT_EQUAL_UINT32(2, rxStats.discoveryRejectedCount);
    TEST_ASSERT_EQUAL_STRING("DISCOVERY_ORIGIN_MISMATCH", rxStats.lastRejectionReason);

    // 5. Valid DISCOVERY_REPORT -> accepted, registry updated, telemetry recorded
    std::vector<uint8_t> validWire;
    makeRawDiscovery(poleId, mesh::kGatewayNodeId, mesh::kGatewayNodeId, poleId, 5, validWire);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(GatewayRawDecodeOutcome::DECODE_OK),
                            static_cast<uint8_t>(decodeAndValidateGatewayFrame(
                                validWire.data(), validWire.size(), -39, 9.75f, 1400, dedup, rxStats, parsed)));
    TEST_ASSERT_TRUE(processGatewayDiscoveryReport(
        parsed, -39, 9.75f, 1400, reg, rxStats, outRpt, outOutcome, true));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(DiscoveryOutcome::NEW_PENDING),
                            static_cast<uint8_t>(outOutcome));
    TEST_ASSERT_EQUAL_UINT32(1, rxStats.discoveryRxCount);
    TEST_ASSERT_EQUAL_UINT32(1, rxStats.discoveryAcceptedCount);
    TEST_ASSERT_EQUAL_UINT32(1, rxStats.registryUpdateOkCount);
    TEST_ASSERT_TRUE(rxStats.hasLastDiscovery);
    TEST_ASSERT_EQUAL_UINT64(poleId, rxStats.lastDiscoveryPoleId);
    TEST_ASSERT_EQUAL_INT16(-39, rxStats.lastDiscoveryRssi);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::MeshMsgType::DISCOVERY_REPORT), rxStats.lastRxMsgType);
    TEST_ASSERT_NOT_NULL(reg.find(poleId));

    // 6. Exact same wire packet replayed -> DUPLICATE_DROPPED
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(GatewayRawDecodeOutcome::DUPLICATE_DROPPED),
                            static_cast<uint8_t>(decodeAndValidateGatewayFrame(
                                validWire.data(), validWire.size(), -39, 9.75f, 1450, dedup, rxStats, parsed)));
    TEST_ASSERT_EQUAL_UINT32(1, rxStats.duplicatePacketCount);

    // 7. Registry confirmation aligns parent & hops cleanly
    std::string err;
    TEST_ASSERT_TRUE(reg.registerPendingPole(poleId, "50D3-Pole", "Sector 1", mesh::kGatewayNodeId, 1700000100, err));
    TEST_ASSERT_TRUE(reg.confirmRouteAssign(
        poleId, 77, 1600, 1, static_cast<uint8_t>(PoleRegState::ACTIVE), mesh::kGatewayNodeId, {}));
    const PoleRecord* rec = reg.find(poleId);
    TEST_ASSERT_NOT_NULL(rec);
    TEST_ASSERT_EQUAL_UINT64(mesh::kGatewayNodeId, rec->confirmedParentId);
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(rec->confirmedRouteHops.size()));
    TEST_ASSERT_EQUAL_UINT64(poleId, rec->confirmedRouteHops[0]);
}

void test_pole_discovery_time_sync_collision_avoidance_and_tx_counters() {
    const uint64_t poleId = 0x50D3F8F57630ULL;
    pole::PoleMeshConfig cfg{};
    cfg.txStaggerMs = 1180;
    pole::PoleMeshNode poleNode(poleId, cfg);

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

    poleNode.onReceivePacket(gwB, -39, 9.5f, 1000);
    poleNode.tick(1000);
    TEST_ASSERT_EQUAL_UINT32(0, poleNode.discoveryQueuedCount());

    // Stagger opens at t=2180: DISCOVERY_REPORT queues, TIME_SYNC_REQ MUST remain deferred
    poleNode.tick(2180);
    TEST_ASSERT_EQUAL_UINT32(1, poleNode.discoveryQueuedCount());
    mesh::MeshPacket discPkt{};
    TEST_ASSERT_TRUE(poleNode.popTxPacket(discPkt));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::MeshMsgType::DISCOVERY_REPORT),
                            static_cast<uint8_t>(discPkt.msgType));
    mesh::MeshPacket extra{};
    TEST_ASSERT_FALSE(poleNode.popTxPacket(extra)); // TIME_SYNC_REQ did NOT co-queue!

    // Local TX failure increments discoveryTxFailCount and marks TX_FAIL
    poleNode.reportTxPacketStarted(discPkt, 2180);
    TEST_ASSERT_EQUAL_UINT32(1, poleNode.discoveryTxStartedCount());
    TEST_ASSERT_EQUAL_STRING("TX_STARTED", poleNode.lastDiscoveryTxResult());
    poleNode.reportTxPacketCompleted(discPkt, false, 2360);
    TEST_ASSERT_EQUAL_UINT32(1, poleNode.discoveryTxFailCount());
    TEST_ASSERT_EQUAL_STRING("TX_FAIL", poleNode.lastDiscoveryTxResult());

    // Next tick retries discovery & succeeds local TX -> TIME_SYNC_REQ stays held past Gateway ROUTE_ASSIGN window
    poleNode.tick(2400);
    TEST_ASSERT_EQUAL_UINT32(2, poleNode.discoveryQueuedCount());
    TEST_ASSERT_TRUE(poleNode.discoveryRetryCount() >= 1);
    TEST_ASSERT_TRUE(poleNode.popTxPacket(discPkt));
    poleNode.reportTxPacketStarted(discPkt, 2400);
    poleNode.reportTxPacketCompleted(discPkt, true, 2580);
    TEST_ASSERT_EQUAL_UINT32(1, poleNode.discoveryTxOkCount());
    TEST_ASSERT_EQUAL_STRING("TX_OK", poleNode.lastDiscoveryTxResult());

    // During Gateway ROUTE_ASSIGN window (t=2800..4579), TIME_SYNC_REQ stays quiet so no half-duplex self-collision
    poleNode.tick(2800);
    TEST_ASSERT_FALSE(poleNode.popTxPacket(extra));
    poleNode.tick(3850);
    TEST_ASSERT_FALSE(poleNode.popTxPacket(extra));

    // After initial +2400ms stagger window opens (t=1000+1180+2400=4580), TIME_SYNC_REQ transmits normally
    poleNode.tick(4600);
    TEST_ASSERT_TRUE(poleNode.popTxPacket(extra));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::MeshMsgType::TIME_SYNC_REQ),
                            static_cast<uint8_t>(extra.msgType));
}

void test_stagger_pushback_capped_and_retry_backoff_no_blacklist() {
    const uint64_t poleId = 0x50D3F8F57631ULL;
    pole::PoleMeshConfig cfg{};
    cfg.txStaggerMs = 99999; // Oversized stagger must clamp to <= 2500ms
    pole::PoleMeshNode poleNode(poleId, cfg);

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

    // Attach to Gateway at t=1000 -> stagger deadline must be <= 1000 + 2500 = 3500ms
    poleNode.onReceivePacket(gwB, -55, 9.0f, 1000);
    TEST_ASSERT_TRUE(poleNode.hasParent());
    TEST_ASSERT_EQUAL_UINT64(mesh::kGatewayNodeId, poleNode.primaryParentId());

    // Simulate stronger active parent beacon arriving before t=3500; stagger must NOT push past original deadline
    mesh::MeshPacket relayB{};
    relayB.msgType     = mesh::MeshMsgType::POLE_BEACON;
    relayB.originId    = 0x246F28AA0099ULL;
    relayB.finalDestId = mesh::kBroadcastNodeId;
    relayB.prevHopId   = 0x246F28AA0099ULL;
    relayB.nextHopId   = mesh::kBroadcastNodeId;
    relayB.packetId    = 2;
    relayB.maxHops     = 1;
    mesh::PoleBeaconPayload pbp{};
    pbp.parentId  = mesh::kGatewayNodeId;
    pbp.hopCount  = 1;
    pbp.pathScore = 99;
    pbp.regState  = static_cast<uint8_t>(mesh::RegStateWire::ACTIVE);
    TEST_ASSERT_TRUE(mesh::encodePoleBeacon(pbp, relayB.payload, sizeof(relayB.payload), relayB.payloadLen));
    poleNode.onReceivePacket(relayB, -40, 11.0f, 3400);

    // Original stagger deadline (t=3500) still opens promptly without indefinite pushback
    poleNode.tick(3500);
    TEST_ASSERT_EQUAL_UINT32(1, poleNode.discoveryQueuedCount());
    mesh::MeshPacket discPkt{};
    TEST_ASSERT_TRUE(poleNode.popTxPacket(discPkt));

    // Local encode failure must re-arm discovery without blacklisting Gateway parent
    for (int i = 0; i < 4; ++i) {
        poleNode.reportTxPacketEncodeFailed(discPkt, 3550 + i * 10);
    }
    TEST_ASSERT_TRUE(poleNode.discoveryPending());
    TEST_ASSERT_EQUAL_UINT32(4, poleNode.discoveryEncodeFailCount());
    poleNode.tick(3700);
    TEST_ASSERT_TRUE(poleNode.hasParent()); // Not blacklisted by local encode failure

    // Succeed TX at t=4600 (after backoff) -> verifies [PoleDiscovery] diagnostics fields
    poleNode.tick(4600);
    TEST_ASSERT_TRUE(poleNode.popTxPacket(discPkt));
    poleNode.reportTxPacketStarted(discPkt, 4600);
    poleNode.reportTxPacketCompleted(discPkt, true, 4700);

    pole::PoleLoraDiagContext diagCtx{};
    diagCtx.loraInitialized = true;
    diagCtx.nowMs           = 4850;
    const std::string discDiag = pole::formatPoleDiscoveryDiagLine(poleNode, diagCtx);
    TEST_ASSERT_TRUE(discDiag.find("[PoleDiscovery]") != std::string::npos);
    TEST_ASSERT_TRUE(discDiag.find("reg_state=UNREGISTERED_OR_PENDING") != std::string::npos);
    TEST_ASSERT_TRUE(discDiag.find("radio_ready=YES") != std::string::npos);
    TEST_ASSERT_TRUE(discDiag.find("discovery_tx_ok=1") != std::string::npos);
    TEST_ASSERT_TRUE(discDiag.find("last_discovery_tx_result=TX_OK") != std::string::npos);
    TEST_ASSERT_TRUE(discDiag.find("last_discovery_age_ms=150") != std::string::npos);
}

void test_gateway_discovery_pipeline_stages_and_notice_queue_recovery() {
    PoleRegistry reg;
    mesh::PacketDeduplicator dedup;
    GatewayRxPipelineStats stats{};
    const uint64_t poleId = 0x50D3F8F57699ULL;

    auto makeWire = [&](uint32_t pktId) {
        mesh::MeshPacket pkt{};
        pkt.msgType     = mesh::MeshMsgType::DISCOVERY_REPORT;
        pkt.originId    = poleId;
        pkt.finalDestId = mesh::kGatewayNodeId;
        pkt.prevHopId   = poleId;
        pkt.nextHopId   = mesh::kGatewayNodeId;
        pkt.packetId    = pktId;
        pkt.maxHops     = mesh::kMaxMeshHops;
        mesh::DiscoveryReportPayload rpt{};
        rpt.poleId           = poleId;
        rpt.selectedParentId = mesh::kGatewayNodeId;
        rpt.hopCount         = 1;
        rpt.parentRssi       = -60;
        rpt.parentSnrX4      = 32;
        rpt.parentLinkScore  = 88;
        rpt.pathScore        = 88;
        TEST_ASSERT_TRUE(mesh::encodeDiscoveryReport(rpt, pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
        std::vector<uint8_t> wire(mesh::kMaxPacketBytes);
        size_t len = 0;
        TEST_ASSERT_TRUE(mesh::encodePacket(pkt, wire.data(), wire.size(), len));
        wire.resize(len);
        return wire;
    };

    // 1. NEW_PENDING -> NEW_PENDING counter = 1
    auto w1 = makeWire(1);
    mesh::MeshPacket rx{};
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(GatewayRawDecodeOutcome::DECODE_OK),
                            static_cast<uint8_t>(decodeAndValidateGatewayFrame(
                                w1.data(), w1.size(), -60, 8.0f, 1000, dedup, stats, rx)));
    mesh::DiscoveryReportPayload rptOut{};
    DiscoveryOutcome out = DiscoveryOutcome::IGNORED_INVALID;
    TEST_ASSERT_TRUE(processGatewayDiscoveryReport(rx, -60, 8.0f, 1000, reg, stats, rptOut, out, true));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(DiscoveryOutcome::NEW_PENDING), static_cast<uint8_t>(out));
    TEST_ASSERT_EQUAL_UINT32(1, stats.discoveryNewPendingCount);

    // 2. Simulate full dispatch queue of non-evictable pending notices -> must return false and allow pendingNoticeQueued recovery!
    TelegramDispatchController ctrl;
    for (size_t i = 0; i < TelegramDispatchController::kMaxP2P3Capacity; ++i) {
        MeshAdminNotice filler{};
        filler.type     = MeshNoticeType::NEW_PENDING_POLE;
        filler.poleId   = 0x9000ULL + i;
        filler.parentId = mesh::kGatewayNodeId;
        TEST_ASSERT_TRUE(ctrl.enqueueMeshNoticeChecked(filler, 1000));
    }
    MeshAdminNotice newPoleNotice{};
    newPoleNotice.type     = MeshNoticeType::NEW_PENDING_POLE;
    newPoleNotice.poleId   = poleId;
    newPoleNotice.parentId = mesh::kGatewayNodeId;
    TEST_ASSERT_FALSE(ctrl.enqueueMeshNoticeChecked(newPoleNotice, 1005));
    TEST_ASSERT_TRUE(reg.markPendingNoticeQueued(poleId, false, "DISPATCH_QUEUE_FULL"));
    TEST_ASSERT_FALSE(reg.find(poleId)->pendingNoticeQueued);
    TEST_ASSERT_FALSE(reg.find(poleId)->pendingNoticeDelivered);

    // 3. Repeated Pending report -> UPDATED_PENDING counter = 1, eligible to re-queue
    auto w2 = makeWire(2);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(GatewayRawDecodeOutcome::DECODE_OK),
                            static_cast<uint8_t>(decodeAndValidateGatewayFrame(
                                w2.data(), w2.size(), -58, 8.5f, 2000, dedup, stats, rx)));
    TEST_ASSERT_TRUE(processGatewayDiscoveryReport(rx, -58, 8.5f, 2000, reg, stats, rptOut, out, true));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(DiscoveryOutcome::UPDATED_PENDING), static_cast<uint8_t>(out));
    TEST_ASSERT_EQUAL_UINT32(1, stats.discoveryUpdatedPendingCount);

    // 4. Register ACTIVE -> Discovery report -> UPDATED_ACTIVE counter = 1 (no duplicate registration)
    std::string err;
    TEST_ASSERT_TRUE(reg.registerPendingPole(poleId, "Pole99", "Sector 9", mesh::kGatewayNodeId, 3000, err));
    auto w3 = makeWire(3);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(GatewayRawDecodeOutcome::DECODE_OK),
                            static_cast<uint8_t>(decodeAndValidateGatewayFrame(
                                w3.data(), w3.size(), -59, 8.5f, 4000, dedup, stats, rx)));
    TEST_ASSERT_TRUE(processGatewayDiscoveryReport(rx, -59, 8.5f, 4000, reg, stats, rptOut, out, true));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(DiscoveryOutcome::UPDATED_ACTIVE), static_cast<uint8_t>(out));
    TEST_ASSERT_EQUAL_UINT32(1, stats.discoveryUpdatedActiveCount);
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(reg.count()));

    // 5. Delete -> Discovery report -> REDETECTED_DELETED counter = 1 and state remains DELETED
    TEST_ASSERT_TRUE(reg.deletePole(poleId, 4500, err));
    auto w4 = makeWire(4);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(GatewayRawDecodeOutcome::DECODE_OK),
                            static_cast<uint8_t>(decodeAndValidateGatewayFrame(
                                w4.data(), w4.size(), -61, 8.0f, 5000, dedup, stats, rx)));
    TEST_ASSERT_TRUE(processGatewayDiscoveryReport(rx, -61, 8.0f, 5000, reg, stats, rptOut, out, true));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(DiscoveryOutcome::REDETECTED_DELETED), static_cast<uint8_t>(out));
    TEST_ASSERT_EQUAL_UINT32(1, stats.discoveryRedetectedDeletedCount);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(PoleRegState::DELETED), static_cast<uint8_t>(reg.find(poleId)->state));
}

int main(int argc, char** argv) {
    UNITY_BEGIN();
    RUN_TEST(test_gateway_candidate_pins_valid_and_legacy_rejected);
    RUN_TEST(test_pole_easyeda_pin_mapping_and_dio0_regression);
    RUN_TEST(test_direct_pole_discovery_registration_and_telegram_notice);
    RUN_TEST(test_indirect_2hop_and_3hop_discovery_preserving_origin_and_dest);
    RUN_TEST(test_parent_loss_and_queue_saturation_retry_discovery);
    RUN_TEST(test_invalid_packets_rejected_and_gateway_radio_health_required);
    RUN_TEST(test_pole_discovery_tx_stagger_prevents_multi_pole_collision);
    RUN_TEST(test_telegram_lora_reply_reports_active_esp32s3_pins);
    RUN_TEST(test_gateway_rx_pipeline_stages_rejections_and_discovery_diagnostics);
    RUN_TEST(test_pole_discovery_time_sync_collision_avoidance_and_tx_counters);
    RUN_TEST(test_stagger_pushback_capped_and_retry_backoff_no_blacklist);
    RUN_TEST(test_gateway_discovery_pipeline_stages_and_notice_queue_recovery);
    return UNITY_END();
}
