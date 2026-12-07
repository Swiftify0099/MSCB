#include <unity.h>

#include <map>
#include <string>
#include <vector>

#include "link_quality.h"
#include "mesh_protocol.h"
#include "pole_mesh_node.h"
#include "pole_registry.h"
#include "telegram_router.h"

using namespace mscb;

void setUp() {}
void tearDown() {}

namespace {

// Lightweight simulated RF medium connecting Gateway + PoleMeshNode instances
// with directional link quality (RSSI, SNR) and link up/down control.
struct SimLink {
    int16_t rssi = -70;
    float   snr  = 8.0f;
    bool    up   = true;
};

class SimulatedMeshNetwork {
public:
    PoleRegistry registry;
    mesh::PacketDeduplicator gwDedup;
    std::map<uint64_t, pole::PoleMeshNode*> poles;
    std::map<std::pair<uint64_t, uint64_t>, SimLink> links;
    uint32_t gwPacketId = 1;
    uint32_t gwBeaconSeq = 1;
    bool lastPongReceived = false;
    uint64_t lastPongOrigin = 0;
    uint8_t lastPongHopCount = 0;
    uint32_t lastPongNonce = 0;

    void addPole(pole::PoleMeshNode* node) {
        poles[node->selfId()] = node;
    }

    void setBidirectionalLink(uint64_t a, uint64_t b, int16_t rssi, float snr, bool up = true) {
        links[{a, b}] = SimLink{rssi, snr, up};
        links[{b, a}] = SimLink{rssi, snr, up};
    }

    void broadcastGatewayBeacon(uint32_t nowMs) {
        mesh::MeshPacket pkt;
        pkt.msgType     = mesh::MeshMsgType::GATEWAY_BEACON;
        pkt.originId    = mesh::kGatewayNodeId;
        pkt.finalDestId = mesh::kBroadcastNodeId;
        pkt.prevHopId   = mesh::kGatewayNodeId;
        pkt.nextHopId   = mesh::kBroadcastNodeId;
        pkt.packetId    = gwPacketId++;
        pkt.hopCount    = 0;
        pkt.maxHops     = 1;
        mesh::GatewayBeaconPayload bp{gwBeaconSeq++};
        mesh::encodeGatewayBeacon(bp, pkt.payload, sizeof(pkt.payload), pkt.payloadLen);
        deliverPacket(pkt, nowMs);
    }

    void sendRouteAssign(uint64_t targetId, uint32_t epoch, uint32_t nowMs) {
        const PoleRecord* rec = registry.find(targetId);
        TEST_ASSERT_NOT_NULL(rec);
        std::vector<uint64_t> route;
        if (!registry.computeRouteTo(targetId, route) || route.empty()) {
            route.clear();
            route.push_back(targetId);
        }
        mesh::RouteAssignPayload assign{};
        assign.regState = static_cast<uint8_t>(
            rec->state == PoleRegState::ACTIVE
                ? mesh::RegStateWire::ACTIVE
                : (rec->state == PoleRegState::DELETED
                       ? mesh::RegStateWire::DELETED
                       : mesh::RegStateWire::UNREGISTERED_OR_PENDING));
        assign.assignedParentId = rec->parentId;
        assign.epoch            = epoch;
        uint8_t inner[32];
        uint8_t innerLen = 0;
        TEST_ASSERT_TRUE(mesh::encodeRouteAssign(assign, inner, sizeof(inner), innerLen));

        mesh::MeshPacket pkt;
        pkt.msgType     = mesh::MeshMsgType::ROUTE_ASSIGN;
        pkt.originId    = mesh::kGatewayNodeId;
        pkt.finalDestId = targetId;
        pkt.prevHopId   = mesh::kGatewayNodeId;
        pkt.nextHopId   = route[0];
        pkt.packetId    = gwPacketId++;
        pkt.hopCount    = 0;
        pkt.maxHops     = mesh::kMaxMeshHops;
        TEST_ASSERT_TRUE(mesh::wrapRouteEnvelope(route, inner, innerLen, pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
        deliverPacket(pkt, nowMs);
    }

    void sendDownstreamPing(uint64_t targetId, uint32_t nonce, uint32_t nowMs) {
        std::vector<uint64_t> route;
        TEST_ASSERT_TRUE(registry.computeRouteTo(targetId, route));
        mesh::MeshPingPayload ping{nonce, nowMs};
        uint8_t inner[16];
        uint8_t innerLen = 0;
        TEST_ASSERT_TRUE(mesh::encodeMeshPing(ping, inner, sizeof(inner), innerLen));

        mesh::MeshPacket pkt;
        pkt.msgType     = mesh::MeshMsgType::MESH_PING;
        pkt.originId    = mesh::kGatewayNodeId;
        pkt.finalDestId = targetId;
        pkt.prevHopId   = mesh::kGatewayNodeId;
        pkt.nextHopId   = route[0];
        pkt.packetId    = gwPacketId++;
        pkt.hopCount    = 0;
        pkt.maxHops     = mesh::kMaxMeshHops;
        TEST_ASSERT_TRUE(mesh::wrapRouteEnvelope(route, inner, innerLen, pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
        deliverPacket(pkt, nowMs);
    }

    void stepAll(uint32_t nowMs, int rounds = 6) {
        for (auto& kv : poles) {
            kv.second->tick(nowMs);
        }
        for (int r = 0; r < rounds; ++r) {
            bool any = false;
            for (auto& kv : poles) {
                mesh::MeshPacket tx;
                while (kv.second->popTxPacket(tx)) {
                    any = true;
                    deliverPacket(tx, nowMs);
                }
            }
            if (!any) break;
        }
    }

private:
    void deliverPacket(const mesh::MeshPacket& pkt, uint32_t nowMs) {
        // Verify wire encode/decode integrity (CRC16 check)
        uint8_t wire[mesh::kMaxPacketBytes];
        size_t wireLen = 0;
        TEST_ASSERT_TRUE(mesh::encodePacket(pkt, wire, sizeof(wire), wireLen));
        mesh::MeshPacket decoded;
        TEST_ASSERT_TRUE(mesh::decodePacket(wire, wireLen, decoded));

        // Deliver to Gateway if within range
        if (pkt.prevHopId != mesh::kGatewayNodeId) {
            auto it = links.find({pkt.prevHopId, mesh::kGatewayNodeId});
            if (it != links.end() && it->second.up) {
                handleGatewayRx(decoded, nowMs);
            }
        }

        // Deliver to all Poles within RF link of prevHopId
        for (auto& kv : poles) {
            const uint64_t rxId = kv.first;
            if (rxId == pkt.prevHopId) continue;
            auto it = links.find({pkt.prevHopId, rxId});
            if (it != links.end() && it->second.up) {
                kv.second->onReceivePacket(decoded, it->second.rssi, it->second.snr, nowMs);
            }
        }
    }

    void handleGatewayRx(const mesh::MeshPacket& pkt, uint32_t nowMs) {
        if (pkt.nextHopId != mesh::kGatewayNodeId && pkt.nextHopId != mesh::kBroadcastNodeId) {
            return;
        }
        if (pkt.msgType == mesh::MeshMsgType::POLE_BEACON ||
            pkt.msgType == mesh::MeshMsgType::GATEWAY_BEACON) {
            return;
        }
        if (gwDedup.seenAndRecord(pkt.originId, pkt.packetId)) {
            return;
        }
        if (pkt.msgType == mesh::MeshMsgType::DISCOVERY_REPORT &&
            pkt.finalDestId == mesh::kGatewayNodeId) {
            mesh::DiscoveryReportPayload rpt;
            TEST_ASSERT_TRUE(mesh::decodeDiscoveryReport(pkt.payload, pkt.payloadLen, rpt));
            registry.onDiscoveryReport(rpt, nowMs);
        } else if (pkt.msgType == mesh::MeshMsgType::MESH_PONG &&
                   pkt.finalDestId == mesh::kGatewayNodeId) {
            mesh::MeshPongPayload pong;
            TEST_ASSERT_TRUE(mesh::decodeMeshPong(pkt.payload, pkt.payloadLen, pong));
            lastPongReceived = true;
            lastPongOrigin   = pkt.originId;
            lastPongHopCount = pkt.hopCount;
            lastPongNonce    = pong.nonce;
        }
    }
};

} // namespace

void test_link_quality_parent_selection_and_hysteresis() {
    mesh::NeighborTable nt;
    const uint64_t selfId = 0x1001ULL;
    const uint64_t poleA  = 0xA001ULL; // High RSSI but noisy/bad SNR
    const uint64_t poleB  = 0xB001ULL; // Moderate RSSI, clean SNR

    // Observe Pole A (hop 1, RSSI -62 but bad SNR -12 dB) & Pole B (hop 1, RSSI -74, SNR +8 dB)
    nt.observeBeacon(selfId, poleA, mesh::kGatewayNodeId, 1, 90, -62, -12.0f, 1000);
    nt.observeBeacon(selfId, poleB, mesh::kGatewayNodeId, 1, 90, -74, 8.0f, 1000);

    // Degrade Pole A reliability via TX failures -> actual performance favors Pole B
    nt.reportTxFailure(poleA);
    nt.reportTxFailure(poleA);

    const auto sel1 = nt.selectParents(0, 1100, 15000);
    TEST_ASSERT_TRUE(sel1.hasParent);
    TEST_ASSERT_EQUAL_UINT64(poleB, sel1.primaryParentId);
    TEST_ASSERT_EQUAL_UINT64(poleA, sel1.backupParentId);

    // Hysteresis: a slightly higher score (+5) on a single beacon must NOT flap parent
    const uint64_t poleC = 0xC001ULL;
    nt.observeBeacon(selfId, poleC, mesh::kGatewayNodeId, 1, 95, -68, 9.0f, 2000);
    const auto sel2 = nt.selectParents(poleB, 2100, 15000);
    TEST_ASSERT_EQUAL_UINT64(poleB, sel2.primaryParentId);
    TEST_ASSERT_FALSE(sel2.changed);
}

void test_multihop_mesh_3_levels_bidirectional_and_route_recovery() {
    SimulatedMeshNetwork net;
    const uint64_t p1Id = 0x111111111111ULL; // Direct to GW
    const uint64_t p2Id = 0x222222222222ULL; // Indirect via P1 (or backup P1B)
    const uint64_t p1bId = 0x1B1B1B1B1B1BULL; // Backup Direct to GW
    const uint64_t p3Id = 0x333333333333ULL; // 3-hop indirect: GW -> P1 -> P2 -> P3

    pole::PoleMeshNode p1(p1Id);
    pole::PoleMeshNode p1b(p1bId);
    pole::PoleMeshNode p2(p2Id);
    pole::PoleMeshNode p3(p3Id);

    net.addPole(&p1);
    net.addPole(&p1b);
    net.addPole(&p2);
    net.addPole(&p3);

    // Topology:
    // GW <-> P1 (strong), GW <-> P1B (backup, slightly weaker)
    // P1 <-> P2 (strong), P1B <-> P2 (backup)
    // P2 <-> P3 (only reachable via P2 -> 3 hops!)
    net.setBidirectionalLink(mesh::kGatewayNodeId, p1Id, -65, 9.0f);
    net.setBidirectionalLink(mesh::kGatewayNodeId, p1bId, -84, 3.0f);
    net.setBidirectionalLink(p1Id, p2Id, -66, 8.5f);
    net.setBidirectionalLink(p1bId, p2Id, -86, 2.5f);
    net.setBidirectionalLink(p2Id, p3Id, -68, 8.0f);

    // Updated for Phase 3 Active-only parent rule:
    // Step 1: Gateway beacons -> Direct Poles (P1 & P1B) attach as PENDING and report discovery;
    // PENDING Poles must NOT become parents for P2 yet.
    net.broadcastGatewayBeacon(1000);
    net.stepAll(1000);

    TEST_ASSERT_TRUE(p1.hasParent());
    TEST_ASSERT_EQUAL_UINT64(mesh::kGatewayNodeId, p1.primaryParentId());
    TEST_ASSERT_EQUAL_UINT8(1, p1.hopCount());

    TEST_ASSERT_TRUE(p1b.hasParent());
    TEST_ASSERT_EQUAL_UINT64(mesh::kGatewayNodeId, p1b.primaryParentId());
    TEST_ASSERT_EQUAL_UINT8(1, p1b.hopCount());
    TEST_ASSERT_FALSE(p2.hasParent());

    // Register P1 and P1B as ACTIVE via Gateway Registry -> ROUTE_ASSIGN activates their beacons
    std::string err;
    TEST_ASSERT_TRUE(net.registry.registerPendingPole(p1Id, "Pole-1", "Main Rd", mesh::kGatewayNodeId, 100, err));
    TEST_ASSERT_TRUE(net.registry.registerPendingPole(p1bId, "Pole-1B", "Side Rd", mesh::kGatewayNodeId, 101, err));
    net.sendRouteAssign(p1Id, 1, 2000);
    net.sendRouteAssign(p1bId, 2, 2100);
    net.broadcastGatewayBeacon(6000);
    net.stepAll(6000);
    net.stepAll(6100); // Flush P2's newly queued DISCOVERY_REPORT up to Gateway registry

    TEST_ASSERT_TRUE(p2.hasParent());
    TEST_ASSERT_EQUAL_UINT64(p1Id, p2.primaryParentId());
    TEST_ASSERT_EQUAL_UINT64(p1bId, p2.backupParentId());
    TEST_ASSERT_EQUAL_UINT8(2, p2.hopCount());
    TEST_ASSERT_FALSE(p3.hasParent()); // PENDING P2 cannot parent P3 yet

    // Register P2 as ACTIVE -> ROUTE_ASSIGN routes through P1 to activate P2 -> P3 attaches at hop 3
    TEST_ASSERT_TRUE(net.registry.registerPendingPole(p2Id, "Pole-2", "Main Rd 2", p1Id, 102, err));
    net.sendRouteAssign(p2Id, 3, 7000);
    net.stepAll(7100);  // Deliver ROUTE_ASSIGN to P2 via P1
    net.broadcastGatewayBeacon(12000);
    net.stepAll(12000); // P2 emits POLE_BEACON -> P3 attaches
    net.stepAll(12100); // Flush P3's newly queued DISCOVERY_REPORT up to Gateway registry

    TEST_ASSERT_TRUE(p3.hasParent());
    TEST_ASSERT_EQUAL_UINT64(p2Id, p3.primaryParentId());
    TEST_ASSERT_EQUAL_UINT8(3, p3.hopCount());

    // Register P3 as ACTIVE -> all 4 ACTIVE
    TEST_ASSERT_TRUE(net.registry.registerPendingPole(p3Id, "Pole-3", "Main Rd 3", p2Id, 103, err));
    net.sendRouteAssign(p3Id, 4, 13000);
    net.broadcastGatewayBeacon(15000);
    net.stepAll(15000);

    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(net.registry.listByState(PoleRegState::PENDING).size()));
    TEST_ASSERT_EQUAL_UINT32(4, static_cast<uint32_t>(net.registry.listByState(PoleRegState::ACTIVE).size()));

    // Verify Parent/Child queries
    TEST_ASSERT_EQUAL_UINT32(2, static_cast<uint32_t>(net.registry.getChildrenOf(mesh::kGatewayNodeId).size()));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(net.registry.getChildrenOf(p1Id).size()));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(net.registry.getChildrenOf(p2Id).size()));

    // Bidirectional 3-hop ping: Gateway -> P1 -> P2 -> P3 -> P2 -> P1 -> Gateway
    net.lastPongReceived = false;
    net.sendDownstreamPing(p3Id, 0xCAFE01, 17000);
    net.stepAll(17000);

    TEST_ASSERT_TRUE(net.lastPongReceived);
    TEST_ASSERT_EQUAL_UINT64(p3Id, net.lastPongOrigin);
    TEST_ASSERT_EQUAL_UINT32(0xCAFE01, net.lastPongNonce);
    // Downstream GW->P1(0)->P2(1)->P3(2), Upstream P3->P2(0)->P1(1)->GW(2): P1 & P2 forwarded both ways!
    TEST_ASSERT_EQUAL_UINT32(1, p3.pongSentCount());
    TEST_ASSERT_TRUE(p1.forwardedCount() >= 2);
    TEST_ASSERT_TRUE(p2.forwardedCount() >= 2);
    // Intermediate nodes must NOT generate a Pong on behalf of P3
    TEST_ASSERT_EQUAL_UINT32(0, p1.pongSentCount());
    TEST_ASSERT_EQUAL_UINT32(0, p2.pongSentCount());

    // Parent Failure & Route Recovery: disable P1 <-> P2 link, trigger P1 failure on P2
    net.setBidirectionalLink(p1Id, p2Id, -120, -15.0f, false);
    p2.reportParentTxFailure(18000);
    p2.reportParentTxFailure(18100);
    p2.reportParentTxFailure(18200);
    net.stepAll(18300);

    // P2 recovers onto Backup Parent P1B, updates Gateway registry, and P3 remains reachable via GW->P1B->P2->P3!
    TEST_ASSERT_EQUAL_UINT64(p1bId, p2.primaryParentId());
    const PoleRecord* p2Rec = net.registry.find(p2Id);
    TEST_ASSERT_NOT_NULL(p2Rec);
    TEST_ASSERT_EQUAL_UINT64(p1bId, p2Rec->parentId);

    net.lastPongReceived = false;
    net.sendDownstreamPing(p3Id, 0xCAFE02, 19000);
    net.stepAll(19000);
    TEST_ASSERT_TRUE(net.lastPongReceived);
    TEST_ASSERT_EQUAL_UINT64(p3Id, net.lastPongOrigin);
    TEST_ASSERT_EQUAL_UINT32(0xCAFE02, net.lastPongNonce);
}

void test_registration_duplicate_protection_delete_redetect_and_restore() {
    PoleRegistry reg;
    const uint64_t poleId = 0xAABBCCDDEEFFULL;

    mesh::DiscoveryReportPayload rpt{};
    rpt.poleId           = poleId;
    rpt.selectedParentId = mesh::kGatewayNodeId;
    rpt.hopCount         = 1;
    rpt.parentRssi       = -70;
    rpt.parentSnrX4      = 32;
    rpt.parentLinkScore  = 85;
    rpt.pathScore        = 85;

    // 1. Auto-discovery creates single Pending record
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(DiscoveryOutcome::NEW_PENDING),
                            static_cast<uint8_t>(reg.onDiscoveryReport(rpt, 1000)));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(reg.count()));

    // Repeated discovery updates metrics without duplicating record
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(DiscoveryOutcome::UPDATED_PENDING),
                            static_cast<uint8_t>(reg.onDiscoveryReport(rpt, 2000)));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(reg.count()));

    // 2. Administrator registration via TelegramRouter
    TelegramRouter router;
    RouterInputContext ctx;
    ctx.authorizedAdminChatId = "10001";
    ctx.poles = reg.all();

    auto out = router.handleIncoming("10001", "pr:AABBCCDDEEFF", true, ctx);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(AdminInputState::AWAITING_POLE_NAME),
                            static_cast<uint8_t>(router.inputState()));
    out = router.handleIncoming("10001", "Gate-North-01", false, ctx);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(AdminInputState::AWAITING_POLE_LOCATION),
                            static_cast<uint8_t>(router.inputState()));
    out = router.handleIncoming("10001", "Sector 4 Junction", false, ctx);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(AdminInputState::AWAITING_POLE_PARENT),
                            static_cast<uint8_t>(router.inputState()));
    out = router.handleIncoming("10001", "pp:GATEWAY", true, ctx);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(AdminInputState::AWAITING_POLE_CONFIRM),
                            static_cast<uint8_t>(router.inputState()));
    out = router.handleIncoming("10001", "pc:AABBCCDDEEFF", true, ctx);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(RouterActionType::REGISTER_POLE),
                            static_cast<uint8_t>(out.action));

    std::string err;
    TEST_ASSERT_TRUE(reg.registerPendingPole(out.targetPoleId, out.poleName, out.poleLocation,
                                             out.selectedParentId, 100, err));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(reg.listByState(PoleRegState::ACTIVE).size()));

    // 3. Duplicate Active registration blocked
    TEST_ASSERT_FALSE(reg.registerPendingPole(poleId, "Duplicate", "Elsewhere", mesh::kGatewayNodeId, 101, err));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(reg.count()));

    // Re-receiving discovery from Active Pole keeps single record and stays Active
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(DiscoveryOutcome::UPDATED_ACTIVE),
                            static_cast<uint8_t>(reg.onDiscoveryReport(rpt, 3000)));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(reg.count()));

    // 4. Delete Pole -> removed from Active directory, preserved as Deleted
    TEST_ASSERT_TRUE(reg.deletePole(poleId, 200, err));
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(reg.listByState(PoleRegState::ACTIVE).size()));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(reg.listByState(PoleRegState::DELETED).size()));

    // 5. Deleted Pole re-detected -> MUST remain DELETED (never auto-activate!)
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(DiscoveryOutcome::REDETECTED_DELETED),
                            static_cast<uint8_t>(reg.onDiscoveryReport(rpt, 4000)));
    const PoleRecord* rec = reg.find(poleId);
    TEST_ASSERT_NOT_NULL(rec);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(PoleRegState::DELETED), static_cast<uint8_t>(rec->state));
    TEST_ASSERT_TRUE(rec->redetectedAfterDelete);
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(reg.count()));

    // 6. Explicit Restore activates existing record without duplication
    TEST_ASSERT_TRUE(reg.restoreDeletedPole(poleId, 300, err));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(reg.listByState(PoleRegState::ACTIVE).size()));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(reg.count()));
    TEST_ASSERT_EQUAL_STRING("Gate-North-01", reg.find(poleId)->name.c_str());

    // 7. Cycle prevention check
    const uint64_t childId = 0x222222222222ULL;
    rpt.poleId = childId;
    rpt.selectedParentId = poleId;
    reg.onDiscoveryReport(rpt, 5000);
    TEST_ASSERT_TRUE(reg.registerPendingPole(childId, "Child", "Lane 2", poleId, 301, err));
    TEST_ASSERT_TRUE(reg.wouldCreateCycle(poleId, childId));
}

void test_dedup_and_ttl_loop_prevention() {
    pole::PoleMeshNode node(0x5555ULL);
    node.setPersistedRegState(mesh::RegStateWire::ACTIVE);
    // Attach node to Gateway
    mesh::MeshPacket gwBeacon;
    gwBeacon.msgType     = mesh::MeshMsgType::GATEWAY_BEACON;
    gwBeacon.originId    = mesh::kGatewayNodeId;
    gwBeacon.finalDestId = mesh::kBroadcastNodeId;
    gwBeacon.prevHopId   = mesh::kGatewayNodeId;
    gwBeacon.nextHopId   = mesh::kBroadcastNodeId;
    gwBeacon.packetId    = 1;
    gwBeacon.hopCount    = 0;
    gwBeacon.maxHops     = 1;
    mesh::GatewayBeaconPayload gbp{1};
    mesh::encodeGatewayBeacon(gbp, gwBeacon.payload, sizeof(gwBeacon.payload), gwBeacon.payloadLen);
    node.onReceivePacket(gwBeacon, -70, 8.0f, 1000);

    // Drain initial discovery
    mesh::MeshPacket discard;
    while (node.popTxPacket(discard)) {}

    // Send duplicate upstream packet twice: only forwarded once
    mesh::MeshPacket up;
    up.msgType     = mesh::MeshMsgType::DISCOVERY_REPORT;
    up.originId    = 0x6666ULL;
    up.finalDestId = mesh::kGatewayNodeId;
    up.prevHopId   = 0x6666ULL;
    up.nextHopId   = 0x5555ULL;
    up.packetId    = 42;
    up.hopCount    = 0;
    up.maxHops     = mesh::kMaxMeshHops;
    up.payloadLen  = 4;
    node.onReceivePacket(up, -70, 8.0f, 1100);
    node.onReceivePacket(up, -70, 8.0f, 1150);
    TEST_ASSERT_EQUAL_UINT32(1, node.forwardedCount());

    // Packet at TTL maxHops - 1 must NOT be forwarded further
    up.packetId = 43;
    up.hopCount = mesh::kMaxMeshHops - 1;
    node.onReceivePacket(up, -70, 8.0f, 1200);
    TEST_ASSERT_EQUAL_UINT32(1, node.forwardedCount());
}

int main(int argc, char** argv) {
    UNITY_BEGIN();
    RUN_TEST(test_link_quality_parent_selection_and_hysteresis);
    RUN_TEST(test_multihop_mesh_3_levels_bidirectional_and_route_recovery);
    RUN_TEST(test_registration_duplicate_protection_delete_redetect_and_restore);
    RUN_TEST(test_dedup_and_ttl_loop_prevention);
    return UNITY_END();
}
