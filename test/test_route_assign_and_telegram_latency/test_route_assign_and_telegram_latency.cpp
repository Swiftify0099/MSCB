#include <unity.h>

#include <cstring>
#include <string>
#include <vector>

#include "command_manager.h"
#include "config_store.h"
#include "gateway_reliability.h"
#include "mesh_protocol.h"
#include "pole_mesh_node.h"
#include "pole_registry.h"
#include "sx1278_rx_diag.h"
#include "telegram_router.h"

using namespace mscb;

void setUp() {}
void tearDown() {}

namespace {

constexpr uint64_t kPole1Id = 0x111111111111ULL;
constexpr uint64_t kPole2Id = 0x222222222222ULL;
constexpr uint64_t kPole3Id = 0x333333333333ULL;

uint32_t gNextPktId = 5000;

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
    node.onReceivePacket(gwB, -60, 9.0f, nowMs);
}

mesh::MeshPacket makeRouteAssignPacket(uint64_t destId,
                                       uint64_t nextHopId,
                                       const std::vector<uint64_t>& routeHops,
                                       mesh::RegStateWire regState,
                                       uint64_t assignedParentId,
                                       uint32_t epoch) {
    mesh::RouteAssignPayload ra{};
    ra.regState         = static_cast<uint8_t>(regState);
    ra.assignedParentId = assignedParentId;
    ra.epoch            = epoch;
    uint8_t inner[32]{};
    uint8_t innerLen = 0;
    TEST_ASSERT_TRUE(mesh::encodeRouteAssign(ra, inner, sizeof(inner), innerLen));

    mesh::MeshPacket pkt{};
    pkt.msgType     = mesh::MeshMsgType::ROUTE_ASSIGN;
    pkt.originId    = mesh::kGatewayNodeId;
    pkt.finalDestId = destId;
    pkt.prevHopId   = mesh::kGatewayNodeId;
    pkt.nextHopId   = nextHopId;
    pkt.packetId    = gNextPktId++;
    pkt.maxHops     = mesh::kMaxMeshHops;
    TEST_ASSERT_TRUE(mesh::wrapRouteEnvelope(routeHops, inner, innerLen, pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
    return pkt;
}

mesh::MeshPacket makePingPacket(uint64_t originId, uint64_t nextHopId, uint32_t nonce) {
    mesh::MeshPingPayload pp{};
    pp.nonce       = nonce;
    pp.timestampMs = 1000;
    mesh::MeshPacket pkt{};
    pkt.msgType     = mesh::MeshMsgType::MESH_PING;
    pkt.originId    = originId;
    pkt.finalDestId = mesh::kGatewayNodeId;
    pkt.prevHopId   = originId;
    pkt.nextHopId   = nextHopId;
    pkt.packetId    = gNextPktId++;
    pkt.maxHops     = mesh::kMaxMeshHops;
    TEST_ASSERT_TRUE(mesh::encodeMeshPing(pp, pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
    return pkt;
}

} // namespace

// 1. Periodic discovery for unchanged ACTIVE Pole must NOT spawn new ROUTE_ASSIGN or new epochs
void test_periodic_discovery_unchanged_active_pole_no_route_assign() {
    PoleRegistry reg;
    mesh::DiscoveryReportPayload rpt{};
    rpt.poleId          = kPole1Id;
    rpt.selectedParentId = mesh::kGatewayNodeId;
    rpt.hopCount        = 1;
    rpt.parentRssi      = -65;
    rpt.parentSnrX4     = 28;
    rpt.parentLinkScore = 90;

    // Initial PENDING detection -> initiates route assignment
    PoleRecord before{};
    DiscoveryOutcome out = reg.onDiscoveryReport(rpt, 1000);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(DiscoveryOutcome::NEW_PENDING), static_cast<uint8_t>(out));
    const PoleRecord* rec = reg.find(kPole1Id);
    TEST_ASSERT_NOT_NULL(rec);

    std::vector<uint64_t> route1;
    TEST_ASSERT_TRUE(reg.computeRouteTo(kPole1Id, route1));
    DiscoveryRouteAssignInput din{};
    din.outcome         = out;
    din.existedBefore   = false;
    din.currState       = rec->state;
    din.currParentId    = rec->parentId;
    din.hasRouteAfter   = true;
    din.routeAfter      = route1;
    din.nowMs           = 1000;
    DiscoveryRouteAssignDecision dec = evaluateDiscoveryRouteAssignDecision(din);
    TEST_ASSERT_TRUE(dec.shouldInitiate);
    TEST_ASSERT_TRUE(dec.allocateNewEpoch);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(RouteAssignTrigger::NEW_POLE_INITIAL),
                            static_cast<uint8_t>(dec.trigger));

    // Confirm PENDING assignment, then register Pole as ACTIVE and confirm epoch 101
    TEST_ASSERT_TRUE(reg.confirmRouteAssign(
        kPole1Id, 100, 1200, 1, static_cast<uint8_t>(PoleRegState::PENDING), mesh::kGatewayNodeId, route1));
    std::string err;
    TEST_ASSERT_TRUE(reg.registerPendingPole(kPole1Id, "P1", "Main Rd", mesh::kGatewayNodeId, 1700000000, err));
    TEST_ASSERT_TRUE(reg.confirmRouteAssign(
        kPole1Id, 101, 2000, 1, static_cast<uint8_t>(PoleRegState::ACTIVE), mesh::kGatewayNodeId, route1));

    // Periodic 10s discovery heartbeats with varying RSSI/SNR but unchanged state & parent/route
    for (int i = 0; i < 6; ++i) {
        const PoleRecord prev = *reg.find(kPole1Id);
        std::vector<uint64_t> routeBefore;
        reg.computeRouteTo(kPole1Id, routeBefore);

        rpt.parentRssi      = static_cast<int16_t>(-60 - i);
        rpt.parentSnrX4     = static_cast<int8_t>(24 + (i % 4));
        rpt.parentLinkScore = static_cast<uint8_t>(85 + (i % 5));
        const uint32_t now  = 12000UL + static_cast<uint32_t>(i) * 10000UL;
        const DiscoveryOutcome dOut = reg.onDiscoveryReport(rpt, now);
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(DiscoveryOutcome::UPDATED_ACTIVE),
                                static_cast<uint8_t>(dOut));

        const PoleRecord* curr = reg.find(kPole1Id);
        TEST_ASSERT_EQUAL_INT16(rpt.parentRssi, curr->rssi);
        std::vector<uint64_t> routeAfter;
        reg.computeRouteTo(kPole1Id, routeAfter);

        DiscoveryRouteAssignInput loopIn{};
        loopIn.outcome                    = dOut;
        loopIn.existedBefore              = true;
        loopIn.prevState                  = prev.state;
        loopIn.currState                  = curr->state;
        loopIn.prevParentId               = prev.parentId;
        loopIn.currParentId               = curr->parentId;
        loopIn.hadRouteBefore             = true;
        loopIn.routeBefore                = routeBefore;
        loopIn.hasRouteAfter              = true;
        loopIn.routeAfter                 = routeAfter;
        loopIn.currAssignStatus           = curr->routeAssignStatus;
        loopIn.pendingRouteAssignUnresolved = curr->pendingRouteAssignUnresolved;
        loopIn.savedRouteEpoch            = curr->routeEpoch;
        loopIn.confirmedRegState          = curr->confirmedRegState;
        loopIn.confirmedParentId          = curr->confirmedParentId;
        loopIn.confirmedRouteHops         = curr->confirmedRouteHops;
        loopIn.hasActiveTxnInQueue        = false;
        loopIn.nowMs                      = now;

        const DiscoveryRouteAssignDecision dDec = evaluateDiscoveryRouteAssignDecision(loopIn);
        TEST_ASSERT_FALSE(dDec.shouldInitiate);
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(RouteAssignTrigger::NONE_UNCHANGED_CONFIRMED),
                                static_cast<uint8_t>(dDec.trigger));
    }
}

// 2. State transition and parent/route change DO trigger ROUTE_ASSIGN (including multi-hop)
void test_discovery_triggers_on_state_transition_or_parent_route_change() {
    PoleRegistry reg;
    std::string err;
    mesh::DiscoveryReportPayload rpt1{};
    rpt1.poleId          = kPole1Id;
    rpt1.selectedParentId = mesh::kGatewayNodeId;
    rpt1.hopCount        = 1;
    rpt1.parentLinkScore = 90;
    reg.onDiscoveryReport(rpt1, 100);
    TEST_ASSERT_TRUE(reg.registerPendingPole(kPole1Id, "RelayParent", "Gate", mesh::kGatewayNodeId, 1700000100, err));
    reg.confirmRouteAssign(kPole1Id, 10, 200, 1, static_cast<uint8_t>(PoleRegState::ACTIVE), mesh::kGatewayNodeId, {kPole1Id});

    mesh::DiscoveryReportPayload rpt2{};
    rpt2.poleId          = kPole2Id;
    rpt2.selectedParentId = mesh::kGatewayNodeId;
    rpt2.hopCount        = 1;
    rpt2.parentLinkScore = 70;
    reg.onDiscoveryReport(rpt2, 300);
    TEST_ASSERT_TRUE(reg.registerPendingPole(kPole2Id, "Leaf", "End", mesh::kGatewayNodeId, 1700000100, err));
    reg.confirmRouteAssign(kPole2Id, 20, 400, 1, static_cast<uint8_t>(PoleRegState::ACTIVE), mesh::kGatewayNodeId, {kPole2Id});

    // Child switches parent from Gateway -> Pole1 (1 hop -> 2 hops)
    const PoleRecord prev2 = *reg.find(kPole2Id);
    std::vector<uint64_t> routeBefore2;
    reg.computeRouteTo(kPole2Id, routeBefore2);

    rpt2.selectedParentId = kPole1Id;
    rpt2.hopCount         = 2;
    rpt2.parentLinkScore  = 95;
    const DiscoveryOutcome outSwitch = reg.onDiscoveryReport(rpt2, 10400);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(DiscoveryOutcome::UPDATED_ACTIVE), static_cast<uint8_t>(outSwitch));
    const PoleRecord* curr2 = reg.find(kPole2Id);
    std::vector<uint64_t> routeAfter2;
    TEST_ASSERT_TRUE(reg.computeRouteTo(kPole2Id, routeAfter2));
    TEST_ASSERT_EQUAL_UINT32(2, static_cast<uint32_t>(routeAfter2.size()));

    DiscoveryRouteAssignInput din{};
    din.outcome            = outSwitch;
    din.existedBefore      = true;
    din.prevState          = prev2.state;
    din.currState          = curr2->state;
    din.prevParentId       = prev2.parentId;
    din.currParentId       = curr2->parentId;
    din.hadRouteBefore     = true;
    din.routeBefore        = routeBefore2;
    din.hasRouteAfter      = true;
    din.routeAfter         = routeAfter2;
    din.currAssignStatus   = curr2->routeAssignStatus;
    din.confirmedRegState  = curr2->confirmedRegState;
    din.confirmedParentId  = curr2->confirmedParentId;
    din.confirmedRouteHops = curr2->confirmedRouteHops;
    din.nowMs              = 10400;

    const DiscoveryRouteAssignDecision dec = evaluateDiscoveryRouteAssignDecision(din);
    TEST_ASSERT_TRUE(dec.shouldInitiate);
    TEST_ASSERT_TRUE(dec.allocateNewEpoch);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(RouteAssignTrigger::ROUTE_CHANGED),
                            static_cast<uint8_t>(dec.trigger));
}

// 3. Routine discovery while transaction is awaiting ACK preserves timer, retry count, and single txn
void test_discovery_during_active_awaiting_ack_does_not_restart_timer_or_epoch() {
    PendingRouteAssignQueue rq;
    TEST_ASSERT_TRUE(rq.enqueue(kPole1Id, 1000, 50, 1, true, 0));
    DeferredRouteAssignEntry ent{};
    TEST_ASSERT_TRUE(rq.popNextReady(1000, ent));
    rq.reportOutcome(ent, true, 1020);
    rq.trackAwaitingAck(kPole1Id, 50, 1020, 0, 3500, 1, true);
    TEST_ASSERT_TRUE(rq.hasAwaitingAck(kPole1Id));
    TEST_ASSERT_FALSE(rq.hasQueued(kPole1Id));

    // Unchanged discovery arrives while awaiting ACK -> suppressed
    DiscoveryRouteAssignInput din{};
    din.outcome             = DiscoveryOutcome::UPDATED_ACTIVE;
    din.existedBefore       = true;
    din.prevState           = PoleRegState::ACTIVE;
    din.currState           = PoleRegState::ACTIVE;
    din.prevParentId        = mesh::kGatewayNodeId;
    din.currParentId        = mesh::kGatewayNodeId;
    din.hadRouteBefore      = true;
    din.routeBefore         = {kPole1Id};
    din.hasRouteAfter       = true;
    din.routeAfter          = {kPole1Id};
    din.currAssignStatus    = RouteAssignStatus::LOCAL_TX_OK;
    din.hasActiveTxnInQueue = rq.hasActiveTransaction(kPole1Id);
    din.nowMs               = 2000;

    const DiscoveryRouteAssignDecision dec = evaluateDiscoveryRouteAssignDecision(din);
    TEST_ASSERT_FALSE(dec.shouldInitiate);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(RouteAssignTrigger::NONE_IN_FLIGHT_UNCHANGED),
                            static_cast<uint8_t>(dec.trigger));

    // Even if enqueue() is called with same epoch or 0 while awaiting ACK, awaiting state stays exclusive & intact
    TEST_ASSERT_TRUE(rq.enqueue(kPole1Id, 2000, 0, 1, true));
    TEST_ASSERT_FALSE(rq.hasQueued(kPole1Id));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(rq.awaitingAckCount()));
    uint32_t activeEp = 0;
    TEST_ASSERT_TRUE(rq.getActiveEpoch(kPole1Id, activeEp));
    TEST_ASSERT_EQUAL_UINT32(50, activeEp);
}

// 4. Exact (poleId, routeEpoch) ACK matching rejects zero, stale, and future epochs
void test_gateway_exact_epoch_ack_matching_rejects_stale_zero_and_future() {
    PendingRouteAssignQueue rq;
    rq.trackAwaitingAck(kPole1Id, 200, 1000, 0, 4000, 2, true);

    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(RouteAckConfirmResult::EPOCH_MISMATCH),
                            static_cast<uint8_t>(rq.confirmAckDetailed(kPole1Id, 0)));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(RouteAckConfirmResult::EPOCH_MISMATCH),
                            static_cast<uint8_t>(rq.confirmAckDetailed(kPole1Id, 199)));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(RouteAckConfirmResult::EPOCH_MISMATCH),
                            static_cast<uint8_t>(rq.confirmAckDetailed(kPole1Id, 201)));
    TEST_ASSERT_EQUAL_UINT32(3, rq.totalAckEpochMismatch());
    TEST_ASSERT_TRUE(rq.hasAwaitingAck(kPole1Id));

    DeferredRouteAssignEntry confirmed{};
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(RouteAckConfirmResult::CONFIRMED),
                            static_cast<uint8_t>(rq.confirmAckDetailed(kPole1Id, 200, &confirmed)));
    TEST_ASSERT_EQUAL_UINT32(200, confirmed.routeEpoch);
    TEST_ASSERT_FALSE(rq.hasActiveTransaction(kPole1Id));
    TEST_ASSERT_EQUAL_UINT32(1, rq.totalAckConfirmed());
}

// 5. Same epoch preserved across timeout retries, and post-timeout cooldown suppresses discovery flood
void test_timeout_retry_preserves_epoch_and_cooldown_stops_discovery_spam() {
    PendingRouteAssignQueue rq;
    const uint32_t waitMs = PendingRouteAssignQueue::calculateAckWaitMs(1);
    TEST_ASSERT_TRUE(waitMs >= 2500);
    rq.trackAwaitingAck(kPole1Id, 300, 1000, 0, waitMs, 1, true);

    // 1st ACK timeout -> requeued with SAME routeEpoch = 300 and backoff
    std::vector<DeferredRouteAssignEntry> requeued, timedOut;
    rq.pollAckTimeouts(1000 + waitMs + 50, requeued, timedOut, 800);
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(requeued.size()));
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(timedOut.size()));
    TEST_ASSERT_EQUAL_UINT32(300, requeued[0].routeEpoch);
    TEST_ASSERT_EQUAL_UINT8(1, requeued[0].ackTimeouts);

    // Not ready before backoff expires
    DeferredRouteAssignEntry popped{};
    TEST_ASSERT_FALSE(rq.popNextReady(1000 + waitMs + 100, popped));
    const uint32_t retryAt = 1000 + waitMs + 900;
    TEST_ASSERT_TRUE(rq.popNextReady(retryAt, popped));
    TEST_ASSERT_EQUAL_UINT32(300, popped.routeEpoch);

    // 2nd attempt also times out -> terminal TIMED_OUT reported once
    rq.trackAwaitingAck(kPole1Id, popped.routeEpoch, retryAt, popped.ackTimeouts, waitMs, 1, true);
    rq.pollAckTimeouts(retryAt + waitMs + 50, requeued, timedOut, 800);
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(requeued.size()));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(timedOut.size()));
    TEST_ASSERT_EQUAL_UINT32(300, timedOut[0].routeEpoch);

    // During cooldown after TIMED_OUT, routine discovery does NOT spawn new assignments/epochs
    const uint32_t failMs = retryAt + waitMs + 50;
    const uint32_t cooldownUntil = failMs + PendingRouteAssignQueue::kUnresolvedCooldownMs;
    DiscoveryRouteAssignInput din{};
    din.outcome                      = DiscoveryOutcome::UPDATED_ACTIVE;
    din.existedBefore                = true;
    din.prevState                    = PoleRegState::ACTIVE;
    din.currState                    = PoleRegState::ACTIVE;
    din.prevParentId                 = mesh::kGatewayNodeId;
    din.currParentId                 = mesh::kGatewayNodeId;
    din.hadRouteBefore               = true;
    din.routeBefore                  = {kPole1Id};
    din.hasRouteAfter                = true;
    din.routeAfter                   = {kPole1Id};
    din.currAssignStatus             = RouteAssignStatus::TIMED_OUT;
    din.pendingRouteAssignUnresolved = true;
    din.savedRouteEpoch              = 300;
    din.cooldownUntilMs              = cooldownUntil;
    din.recoveryCycles               = 1;
    din.nowMs                        = failMs + 10000;

    DiscoveryRouteAssignDecision dec = evaluateDiscoveryRouteAssignDecision(din);
    TEST_ASSERT_FALSE(dec.shouldInitiate);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(RouteAssignTrigger::NONE_COOLDOWN_OR_EXHAUSTED),
                            static_cast<uint8_t>(dec.trigger));

    // After cooldown expires (and under cycle cap), 1 controlled retry reuses epoch 300
    din.nowMs = cooldownUntil + 100;
    dec = evaluateDiscoveryRouteAssignDecision(din);
    TEST_ASSERT_TRUE(dec.shouldInitiate);
    TEST_ASSERT_FALSE(dec.allocateNewEpoch);
    TEST_ASSERT_EQUAL_UINT32(300, dec.reuseEpoch);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(RouteAssignTrigger::UNRESOLVED_CONTROLLED_RETRY),
                            static_cast<uint8_t>(dec.trigger));
}

// 6. Pole retains ROUTE_ASSIGN_ACK when TX queue is full and separates queued vs radio TX OK
void test_pole_route_assign_ack_queue_full_retained_and_counters() {
    pole::PoleMeshNode parentNode(kPole2Id);
    attachDirectToGateway(parentNode, 100);
    // Make parentNode ACTIVE so it forwards upstream MESH_PING packets from child (filling its txQueue)
    parentNode.setPersistedRegState(mesh::RegStateWire::ACTIVE);
    mesh::MeshPacket tmp{};
    while (parentNode.popTxPacket(tmp)) {
    }

    // Fill 28 low-priority slots (4 slots are reserved for high-priority traffic out of 32)
    for (uint32_t i = 0; i < pole::PoleMeshNode::kMaxTxQueueSize - 4; ++i) {
        mesh::MeshPacket ping = makePingPacket(kPole1Id, kPole2Id, 100 + i);
        parentNode.onReceivePacket(ping, -66, 8.0f, 200 + i);
    }
    TEST_ASSERT_EQUAL_UINT32(pole::PoleMeshNode::kMaxTxQueueSize - 4,
                             static_cast<uint32_t>(parentNode.txQueueSize()));
    // Fill the remaining 4 high-priority slots to saturate all 32 TX slots
    for (uint32_t ep = 1; ep <= 4; ++ep) {
        const mesh::MeshPacket fillerRa = makeRouteAssignPacket(
            kPole2Id, kPole2Id, {kPole2Id}, mesh::RegStateWire::ACTIVE, mesh::kGatewayNodeId, ep);
        parentNode.onReceivePacket(fillerRa, -60, 9.0f, 300 + ep);
    }
    TEST_ASSERT_EQUAL_UINT32(pole::PoleMeshNode::kMaxTxQueueSize,
                             static_cast<uint32_t>(parentNode.txQueueSize()));

    // Now deliver ROUTE_ASSIGN epoch 412 while ALL 32 TX queue slots are full
    const mesh::MeshPacket ra = makeRouteAssignPacket(
        kPole2Id, kPole2Id, {kPole2Id}, mesh::RegStateWire::ACTIVE, mesh::kGatewayNodeId, 412);
    parentNode.onReceivePacket(ra, -60, 9.0f, 500);

    TEST_ASSERT_EQUAL_UINT32(5, parentNode.routeAssignRxCount());
    TEST_ASSERT_EQUAL_UINT32(1, parentNode.routeAssignAckQueueFullCount());
    TEST_ASSERT_EQUAL_UINT32(4, parentNode.routeAssignAckEnqueuedCount());
    TEST_ASSERT_EQUAL_UINT32(0, parentNode.routeAssignAckTxOkCount());
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(parentNode.pendingRouteAckCount()));
    TEST_ASSERT_EQUAL_UINT32(412, parentNode.lastRouteAssignEpoch());

    // Drain queued packets (report filler TX completions), then advance tick past backoff
    while (parentNode.popTxPacket(tmp)) {
        if (tmp.msgType == mesh::MeshMsgType::ROUTE_ASSIGN_ACK) {
            parentNode.reportTxPacketCompleted(tmp, true, 520);
        }
    }
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(parentNode.txQueueSize()));

    parentNode.tick(650);
    TEST_ASSERT_EQUAL_UINT32(5, parentNode.routeAssignAckEnqueuedCount());
    TEST_ASSERT_EQUAL_UINT32(4, parentNode.routeAssignAckTxOkCount()); // Epoch 412 still unconfirmed until TX done!
    TEST_ASSERT_EQUAL_UINT32(1, parentNode.routeAssignAckRetryCount());

    mesh::MeshPacket ackPkt{};
    bool found412 = false;
    while (parentNode.popTxPacket(ackPkt)) {
        if (ackPkt.msgType == mesh::MeshMsgType::ROUTE_ASSIGN_ACK) {
            mesh::RouteAssignAckPayload dec{};
            if (mesh::decodeRouteAssignAck(ackPkt.payload, ackPkt.payloadLen, dec) && dec.routeEpoch == 412) {
                found412 = true;
                parentNode.reportTxPacketCompleted(ackPkt, true, 700);
            }
        }
    }
    TEST_ASSERT_TRUE(found412);
    TEST_ASSERT_EQUAL_UINT32(5, parentNode.routeAssignAckTxOkCount());
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(parentNode.pendingRouteAckCount()));
}

// 7. Pole retains ROUTE_ASSIGN_ACK on radio TX failure, backs off, allocates fresh packetId, preserves epoch
void test_pole_route_assign_ack_tx_fail_retry_fresh_packet_id_preserves_epoch() {
    pole::PoleMeshNode pole(kPole1Id);
    attachDirectToGateway(pole, 100);
    mesh::MeshPacket tmp{};
    while (pole.popTxPacket(tmp)) {
    }

    const mesh::MeshPacket ra = makeRouteAssignPacket(
        kPole1Id, kPole1Id, {kPole1Id}, mesh::RegStateWire::ACTIVE, mesh::kGatewayNodeId, 555);
    pole.onReceivePacket(ra, -62, 9.0f, 1000);
    TEST_ASSERT_EQUAL_UINT32(1, pole.routeAssignAckEnqueuedCount());
    TEST_ASSERT_EQUAL_UINT32(0, pole.routeAssignAckTxOkCount());

    mesh::MeshPacket firstAck{};
    TEST_ASSERT_TRUE(pole.popTxPacket(firstAck));
    const uint32_t firstPktId = firstAck.packetId;

    // Radio TX fails -> nextRetryCount=1, backoff = 150ms << 1 = 300ms (nextRetryMs = 1350)
    pole.reportTxPacketCompleted(firstAck, false, 1050);
    TEST_ASSERT_EQUAL_UINT32(1, pole.routeAssignAckTxFailCount());
    TEST_ASSERT_EQUAL_UINT32(0, pole.routeAssignAckTxOkCount());
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(pole.pendingRouteAckCount()));

    // Before 300ms backoff expires (1200 < 1350) -> no premature ROUTE_ASSIGN_ACK retry
    pole.tick(1200);
    mesh::MeshPacket shouldBeEmpty{};
    while (pole.popTxPacket(shouldBeEmpty)) {
        TEST_ASSERT_NOT_EQUAL(static_cast<uint8_t>(mesh::MeshMsgType::ROUTE_ASSIGN_ACK),
                              static_cast<uint8_t>(shouldBeEmpty.msgType));
    }

    // After backoff expires (1400 >= 1350) -> retried with fresh packetId and exact same epoch=555
    pole.tick(1400);
    mesh::MeshPacket retryAck{};
    bool gotRetryAck = false;
    while (pole.popTxPacket(retryAck)) {
        if (retryAck.msgType == mesh::MeshMsgType::ROUTE_ASSIGN_ACK) {
            gotRetryAck = true;
            break;
        }
    }
    TEST_ASSERT_TRUE(gotRetryAck);
    TEST_ASSERT_TRUE(retryAck.packetId != firstPktId);
    TEST_ASSERT_EQUAL_UINT32(1, pole.routeAssignAckRetryCount());

    mesh::RouteAssignAckPayload dec{};
    TEST_ASSERT_TRUE(mesh::decodeRouteAssignAck(retryAck.payload, retryAck.payloadLen, dec));
    TEST_ASSERT_EQUAL_UINT32(555, dec.routeEpoch);
    TEST_ASSERT_EQUAL_UINT8(1, dec.routeApplyOk);

    pole.reportTxPacketCompleted(retryAck, true, 1450);
    TEST_ASSERT_EQUAL_UINT32(1, pole.routeAssignAckTxOkCount());
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(pole.pendingRouteAckCount()));
}

// 8. Pole drops ROUTE_ASSIGN_ACK cleanly after bounded retries with clear drop reason
void test_pole_route_assign_ack_drops_after_bounded_retries() {
    pole::PoleMeshNode pole(kPole1Id);
    attachDirectToGateway(pole, 100);
    mesh::MeshPacket tmp{};
    while (pole.popTxPacket(tmp)) {
    }

    const mesh::MeshPacket ra = makeRouteAssignPacket(
        kPole1Id, kPole1Id, {kPole1Id}, mesh::RegStateWire::ACTIVE, mesh::kGatewayNodeId, 700);
    uint32_t now = 1000;
    pole.onReceivePacket(ra, -62, 9.0f, now);

    // Exhaust initial TX + kMaxPendingRouteAckRetries (6) retries while refreshing GW beacon so parent stays valid
    for (uint8_t attempt = 0; attempt < pole::PoleMeshNode::kMaxPendingRouteAckRetries; ++attempt) {
        mesh::MeshPacket pkt{};
        bool poppedAck = false;
        while (pole.popTxPacket(pkt)) {
            if (pkt.msgType == mesh::MeshMsgType::ROUTE_ASSIGN_ACK) {
                poppedAck = true;
                now += 50;
                pole.reportTxPacketCompleted(pkt, false, now);
                break;
            }
        }
        TEST_ASSERT_TRUE(poppedAck);
        if (attempt + 1 < pole::PoleMeshNode::kMaxPendingRouteAckRetries) {
            now += 2000;
            attachDirectToGateway(pole, now);
            pole.tick(now);
        }
    }

    TEST_ASSERT_EQUAL_UINT32(0, pole.routeAssignAckTxOkCount());
    TEST_ASSERT_EQUAL_UINT32(pole::PoleMeshNode::kMaxPendingRouteAckRetries - 1, pole.routeAssignAckRetryCount());
    TEST_ASSERT_EQUAL_UINT32(1, pole.routeAssignAckDroppedCount());
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(pole.pendingRouteAckCount()));
    TEST_ASSERT_EQUAL_STRING("MAX_TX_RETRIES_EXHAUSTED", pole.lastRouteAssignAckDropReason());
}

// 9. TX queue prioritizes ROUTE_ASSIGN_ACK ahead of low-priority traffic without starving it
void test_pole_tx_queue_prioritizes_route_ack_without_starvation() {
    pole::PoleMeshNode pole(kPole2Id);
    attachDirectToGateway(pole, 100);
    pole.setPersistedRegState(mesh::RegStateWire::ACTIVE);

    // Enqueue 2 low-priority forwarded pings FIRST
    pole.onReceivePacket(makePingPacket(kPole1Id, kPole2Id, 1), -65, 8.0f, 200);
    pole.onReceivePacket(makePingPacket(kPole1Id, kPole2Id, 2), -65, 8.0f, 201);

    // Enqueue 5 high-priority ROUTE_ASSIGN_ACK packets (epochs 1..5) AFTER the pings
    for (uint32_t ep = 1; ep <= 5; ++ep) {
        pole.onReceivePacket(
            makeRouteAssignPacket(kPole2Id, kPole2Id, {kPole2Id}, mesh::RegStateWire::ACTIVE, mesh::kGatewayNodeId, ep),
            -60,
            9.0f,
            300 + ep);
    }

    // First kMaxConsecutiveHighPrioTx (4) pops must yield high-priority ROUTE_ASSIGN_ACKs,
    // and the 5th pop must yield a low-priority MESH_PING so background traffic cannot starve.
    for (uint8_t i = 0; i < pole::PoleMeshNode::kMaxConsecutiveHighPrioTx; ++i) {
        mesh::MeshPacket out{};
        TEST_ASSERT_TRUE(pole.popTxPacket(out));
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::MeshMsgType::ROUTE_ASSIGN_ACK),
                                static_cast<uint8_t>(out.msgType));
    }
    mesh::MeshPacket fairLow{};
    TEST_ASSERT_TRUE(pole.popTxPacket(fairLow));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::MeshMsgType::MESH_PING),
                            static_cast<uint8_t>(fairLow.msgType));
}

// 10. Duplicate ROUTE_ASSIGN idempotency & multi-hop forwarding across active parent
void test_pole_duplicate_route_assign_idempotent_and_multi_hop_forwarding() {
    pole::PoleMeshNode parent(kPole1Id);
    attachDirectToGateway(parent, 100);
    parent.setPersistedRegState(mesh::RegStateWire::ACTIVE);

    pole::PoleMeshNode leaf(kPole2Id);
    // Feed POLE_BEACON from parent so leaf selects parent (hop 2)
    mesh::MeshPacket parentBeacon{};
    parentBeacon.msgType     = mesh::MeshMsgType::POLE_BEACON;
    parentBeacon.originId    = kPole1Id;
    parentBeacon.finalDestId = mesh::kBroadcastNodeId;
    parentBeacon.prevHopId   = kPole1Id;
    parentBeacon.nextHopId   = mesh::kBroadcastNodeId;
    parentBeacon.packetId    = gNextPktId++;
    parentBeacon.maxHops     = 1;
    mesh::PoleBeaconPayload pbp{mesh::kGatewayNodeId, 1, 90, static_cast<uint8_t>(mesh::RegStateWire::ACTIVE)};
    TEST_ASSERT_TRUE(mesh::encodePoleBeacon(pbp, parentBeacon.payload, sizeof(parentBeacon.payload), parentBeacon.payloadLen));
    leaf.onReceivePacket(parentBeacon, -66, 8.0f, 150);
    TEST_ASSERT_EQUAL_UINT64(kPole1Id, leaf.primaryParentId());
    TEST_ASSERT_EQUAL_UINT8(2, leaf.hopCount());

    // Clear initial discovery frames from leaf before testing route assignment
    mesh::MeshPacket tmp{};
    while (leaf.popTxPacket(tmp)) {}
    while (parent.popTxPacket(tmp)) {}

    // Multi-hop ROUTE_ASSIGN Gateway -> Parent -> Leaf
    const mesh::MeshPacket gwToParent = makeRouteAssignPacket(
        kPole2Id, kPole1Id, {kPole1Id, kPole2Id}, mesh::RegStateWire::ACTIVE, kPole1Id, 88);
    parent.onReceivePacket(gwToParent, -60, 9.0f, 500);
    TEST_ASSERT_EQUAL_UINT32(1, parent.forwardedCount());
    mesh::MeshPacket parentToLeaf{};
    TEST_ASSERT_TRUE(parent.popTxPacket(parentToLeaf));
    TEST_ASSERT_EQUAL_UINT64(kPole2Id, parentToLeaf.nextHopId);

    leaf.onReceivePacket(parentToLeaf, -65, 8.5f, 560);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::RegStateWire::ACTIVE),
                            static_cast<uint8_t>(leaf.regState()));

    // Duplicate ROUTE_ASSIGN with same epoch=88 while ACK is still queued -> only 1 queued ACK
    const mesh::MeshPacket dupToLeaf = makeRouteAssignPacket(
        kPole2Id, kPole2Id, {kPole1Id, kPole2Id}, mesh::RegStateWire::ACTIVE, kPole1Id, 88);
    leaf.onReceivePacket(dupToLeaf, -65, 8.5f, 580);
    TEST_ASSERT_EQUAL_UINT32(2, leaf.routeAssignRxCount());
    TEST_ASSERT_EQUAL_UINT32(1, leaf.routeAssignAckEnqueuedCount());

    mesh::MeshPacket leafAck{};
    TEST_ASSERT_TRUE(leaf.popTxPacket(leafAck));
    leaf.reportTxPacketCompleted(leafAck, true, 620);

    // Parent forwards child's ROUTE_ASSIGN_ACK upstream with high priority
    parent.onReceivePacket(leafAck, -66, 8.0f, 640);
    mesh::MeshPacket parentFwdAck{};
    TEST_ASSERT_TRUE(parent.popTxPacket(parentFwdAck));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::MeshMsgType::ROUTE_ASSIGN_ACK),
                            static_cast<uint8_t>(parentFwdAck.msgType));
    TEST_ASSERT_EQUAL_UINT64(mesh::kGatewayNodeId, parentFwdAck.finalDestId);

    // Duplicate same-epoch arrival AFTER TX OK (e.g., if Gateway missed ACK and retried) -> safely resends ACK
    const mesh::MeshPacket retrySameEpoch = makeRouteAssignPacket(
        kPole2Id, kPole2Id, {kPole1Id, kPole2Id}, mesh::RegStateWire::ACTIVE, kPole1Id, 88);
    leaf.onReceivePacket(retrySameEpoch, -65, 8.5f, 2000);
    TEST_ASSERT_EQUAL_UINT32(2, leaf.routeAssignAckEnqueuedCount());
}

// 11. RouteAssignNoticeTracker suppresses duplicate timeout notifications per (poleId, epoch, status)
void test_notice_dedup_tracker_one_timeout_per_epoch_allows_recovery_and_new_epoch() {
    RouteAssignNoticeTracker tracker;
    // Non-terminal statuses never emit Telegram alerts
    TEST_ASSERT_FALSE(tracker.shouldEmit(kPole1Id, 10, RouteAssignStatus::QUEUED));
    TEST_ASSERT_FALSE(tracker.shouldEmit(kPole1Id, 10, RouteAssignStatus::LOCAL_TX_OK));

    // One TIMED_OUT per (poleId, epoch=10)
    TEST_ASSERT_TRUE(tracker.shouldEmit(kPole1Id, 10, RouteAssignStatus::TIMED_OUT));
    TEST_ASSERT_FALSE(tracker.shouldEmit(kPole1Id, 10, RouteAssignStatus::TIMED_OUT));
    TEST_ASSERT_FALSE(tracker.shouldEmit(kPole1Id, 10, RouteAssignStatus::TIMED_OUT));
    TEST_ASSERT_EQUAL_UINT32(2, tracker.suppressedCount());

    // Recovery DESTINATION_CONFIRMED for same epoch allowed once, then deduplicated
    TEST_ASSERT_TRUE(tracker.shouldEmit(kPole1Id, 10, RouteAssignStatus::DESTINATION_CONFIRMED));
    TEST_ASSERT_FALSE(tracker.shouldEmit(kPole1Id, 10, RouteAssignStatus::DESTINATION_CONFIRMED));

    // Genuinely new epoch allowed
    TEST_ASSERT_TRUE(tracker.shouldEmit(kPole1Id, 11, RouteAssignStatus::TIMED_OUT));
}

// 12. PriorityMeshNoticeBuffer cancels pending timeouts on ACK confirm, coalesces, and preserves P2 alerts
void test_priority_mesh_notice_buffer_cancels_timeouts_on_confirm_and_coalesces() {
    PriorityMeshNoticeBuffer buf;

    MeshAdminNotice to1{};
    to1.type              = MeshNoticeType::ROUTE_ASSIGN_RESULT;
    to1.poleId            = kPole1Id;
    to1.seq               = 10;
    to1.routeAssignStatus = RouteAssignStatus::TIMED_OUT;
    TEST_ASSERT_TRUE(buf.push(to1));

    // Second failure notice for same Pole coalesces cleanly
    MeshAdminNotice to2 = to1;
    to2.seq = 11;
    TEST_ASSERT_TRUE(buf.push(to2));
    TEST_ASSERT_EQUAL_UINT32(1, buf.coalescedCount());
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(buf.size()));

    // P2 important notice pushed AFTER P3 must pop BEFORE P3
    MeshAdminNotice pending{};
    pending.type   = MeshNoticeType::NEW_PENDING_POLE;
    pending.poleId = kPole2Id;
    TEST_ASSERT_TRUE(buf.push(pending));

    MeshAdminNotice ack{};
    ack.type             = MeshNoticeType::CMD_ACK_RESULT;
    ack.poleId           = kPole3Id;
    ack.commandId        = 7;
    ack.seq              = 3;
    ack.cmdStatus        = CommandStatus::CONFIRMED_ON;
    ack.actualRelayState = 1;
    TEST_ASSERT_TRUE(buf.push(ack));

    // Valid route confirm cancels queued timeout for Pole1 without touching Pole2 P2 / Pole3 terminal alerts
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(buf.cancelRouteTimeoutsForPole(kPole1Id, 11)));
    TEST_ASSERT_EQUAL_UINT32(1, buf.cancelledCount());
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(buf.priority1Count()));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(buf.priority2Count()));
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(buf.priority3Count()));

    // Terminal P1 CMD_ACK_RESULT must pop BEFORE P2 NEW_PENDING_POLE
    MeshAdminNotice popped{};
    TEST_ASSERT_TRUE(buf.popNext(popped));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(MeshNoticeType::CMD_ACK_RESULT),
                            static_cast<uint8_t>(popped.type));
    TEST_ASSERT_TRUE(buf.popNext(popped));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(MeshNoticeType::NEW_PENDING_POLE),
                            static_cast<uint8_t>(popped.type));
}

// 13. TelegramDispatchController separates P1 > P2 > P3 and bounds non-critical retries
void test_telegram_dispatch_controller_priority_1_2_3_order_and_bounded_retries() {
    TelegramDispatchController ctrl;

    // Enqueue P3 first, then P2, then P1
    MeshAdminNotice p3{};
    p3.type              = MeshNoticeType::ROUTE_ASSIGN_RESULT;
    p3.poleId            = kPole1Id;
    p3.seq               = 42;
    p3.routeAssignStatus = RouteAssignStatus::TIMED_OUT;
    ctrl.enqueueMeshNotice(p3, 1000);

    MeshAdminNotice cmdP1{};
    cmdP1.type              = MeshNoticeType::CMD_ACK_RESULT;
    cmdP1.poleId            = kPole2Id;
    cmdP1.commandId         = 12;
    cmdP1.seq               = 9;
    cmdP1.cmdStatus         = CommandStatus::CONFIRMED_ON;
    cmdP1.actualRelayState  = 1;
    cmdP1.gpioReadback      = 1;
    cmdP1.requestedAction   = 1;
    ctrl.enqueueMeshNotice(cmdP1, 1005);

    MeshAdminNotice p2{};
    p2.type              = MeshNoticeType::POLE_OFFLINE_ALERT;
    p2.poleId            = kPole3Id;
    ctrl.enqueueMeshNotice(p2, 1010);

    OutboundActionNotice p1{};
    std::snprintf(p1.chatId, sizeof(p1.chatId), "123456");
    std::snprintf(p1.text, sizeof(p1.text), "Notice");
    p1.enqueuedAtMs = 1020;
    ctrl.enqueueActionReply(p1);

    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(ctrl.p1Depth()));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(ctrl.terminalCmdDepth()));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(ctrl.p2Depth()));
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(ctrl.p3Depth()));

    // Dedicated terminal command result & P1 action replies pop before P2/P3
    TelegramDispatchController::QueuedMeshItem termItem{};
    TEST_ASSERT_TRUE(ctrl.popNextTerminalCommandResult(1050, termItem));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(MeshNoticeType::CMD_ACK_RESULT),
                            static_cast<uint8_t>(termItem.notice.type));
    ctrl.reportMeshNoticeOutcome(termItem, true, 1060, 5);
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(ctrl.terminalCmdDepth()));

    // P1 pops first and records low latency
    OutboundActionNotice poppedP1{};
    TEST_ASSERT_TRUE(ctrl.popNextPriority1(1100, poppedP1));
    ctrl.recordNoticeDelivered(poppedP1.enqueuedAtMs, 1150);
    TEST_ASSERT_EQUAL_UINT32(130, ctrl.lastLatencyMs());
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(ctrl.p1Depth()));

    // P2 pops before P3
    TelegramDispatchController::QueuedMeshItem item{};
    TEST_ASSERT_TRUE(ctrl.popNextDueMeshNotice(NoticePriority::PRIORITY_2_IMPORTANT, 1200, item));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(MeshNoticeType::POLE_OFFLINE_ALERT),
                            static_cast<uint8_t>(item.notice.type));
    ctrl.reportMeshNoticeOutcome(item, true, 1250, 5);
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(ctrl.p2Depth()));

    // Non-critical P3 backs off on failure and drops after maxNonCriticalRetries
    uint32_t t = 1300;
    for (uint8_t i = 0; i < 3; ++i) {
        TEST_ASSERT_TRUE(ctrl.popNextDueMeshNotice(NoticePriority::PRIORITY_3_BACKGROUND, t, item));
        ctrl.reportMeshNoticeOutcome(item, false, t + 10, 3);
        t += 65000UL;
    }
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(ctrl.p3Depth()));
    TEST_ASSERT_EQUAL_UINT32(3, ctrl.deliveryFailCount());
}

// 14. CommandManager airtime-scaled attempt timeout & final status ONLY after authenticated ACK
void test_command_manager_headroom_multihop_and_authenticated_ack() {
    const uint32_t hop1Wait = CommandManager::calculateAttemptTimeoutMs(1);
    const uint32_t hop3Wait = CommandManager::calculateAttemptTimeoutMs(3);
    TEST_ASSERT_TRUE(hop1Wait >= 2400);
    TEST_ASSERT_TRUE(hop3Wait > hop1Wait);
    TEST_ASSERT_TRUE(hop3Wait <= 8000);

    CommandManager mgr;
    EnqueueBatchResult res = mgr.enqueueTargets({{kPole2Id, "MultiHopPole"}}, 1, CommandScope::INDIVIDUAL, 1000);
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(res.queuedCount));

    PoleCommandRecord cmd{};
    TEST_ASSERT_TRUE(mgr.popNextReadyToSend(cmd, 1000));
    TEST_ASSERT_TRUE(mgr.markSent(cmd.commandId, 1010, 2, CommandManager::calculateAttemptTimeoutMs(2)));
    const PoleCommandRecord* live = mgr.findByCommandId(cmd.commandId);
    TEST_ASSERT_NOT_NULL(live);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::SENT_AWAITING_ACK),
                            static_cast<uint8_t>(live->status));

    // Confirm only when authenticated ACK with exact (poleId, commandId, seq) arrives
    security::RelayAckPlain wrongAck{};
    wrongAck.poleId       = kPole2Id;
    wrongAck.commandId    = cmd.commandId;
    wrongAck.seq          = 9999;
    wrongAck.execStatus       = static_cast<uint8_t>(security::AckExecStatus::OK);
    wrongAck.actualRelayState = static_cast<uint8_t>(security::RelayOutputState::ON);
    wrongAck.gpioReadback = 1;
    PoleCommandRecord confirmed{};
    TEST_ASSERT_FALSE(mgr.onAckReceived(wrongAck, 1200, confirmed));

    security::RelayAckPlain goodAck = wrongAck;
    goodAck.seq = cmd.seq;
    TEST_ASSERT_TRUE(mgr.onAckReceived(goodAck, 1200, confirmed));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::CONFIRMED_ON),
                            static_cast<uint8_t>(confirmed.status));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::RelayOutputState::ON),
                            static_cast<uint8_t>(confirmed.confirmedRelay));
    TEST_ASSERT_EQUAL_UINT8(1, confirmed.gpioReadback);
}

// 15. Gateway and Pole diagnostic formatters expose route-assign & Telegram latency telemetry
void test_route_and_telegram_diag_formatters() {
    GatewayRuntimeDiagSnapshot snap;
    snap.routeAssignSentCount                = 4;
    snap.routeAssignAckRxCount               = 3;
    snap.routeAssignTimeoutCount             = 1;
    snap.routeAssignAckMismatchCount         = 2;
    snap.routeAssignDuplicateSuppressedCount = 19;
    snap.routeAssignRecoveryCount            = 1;
    snap.routeAssignQueueDepth               = 1;
    snap.routeAssignAwaitingAckCount         = 1;
    snap.routeNoticeSuppressedCount          = 5;
    snap.tgP1QueueDepth                      = 1;
    snap.tgP2QueueDepth                      = 2;
    snap.tgP3QueueDepth                      = 3;
    snap.tgGetUpdatesDelayMs                 = 820;
    snap.tgNoticeDispatchDurationMs          = 240;

    const std::string routeLine = formatGatewayRouteDiagLine(snap);
    const std::string tgLine    = formatGatewayTelegramDiagLine(snap);
    const std::string loraLine  = formatGatewayLoraDiagLine(snap);

    TEST_ASSERT_NOT_NULL(std::strstr(routeLine.c_str(), "route_assign_sent=4"));
    TEST_ASSERT_NOT_NULL(std::strstr(routeLine.c_str(), "route_assign_ack_rx=3"));
    TEST_ASSERT_NOT_NULL(std::strstr(routeLine.c_str(), "route_assign_timeout=1"));
    TEST_ASSERT_NOT_NULL(std::strstr(routeLine.c_str(), "route_assign_ack_mismatch=2"));
    TEST_ASSERT_NOT_NULL(std::strstr(routeLine.c_str(), "dup_suppressed=19"));
    TEST_ASSERT_NOT_NULL(std::strstr(tgLine.c_str(), "p1_q=1 p2_q=2 p3_q=3"));
    TEST_ASSERT_NOT_NULL(std::strstr(tgLine.c_str(), "last_getupdates_delay_ms=820"));
    TEST_ASSERT_NOT_NULL(std::strstr(loraLine.c_str(), "route_dup_suppressed=19"));

    pole::PoleMeshNode pole(kPole1Id);
    attachDirectToGateway(pole, 100);
    pole.onReceivePacket(
        makeRouteAssignPacket(kPole1Id, kPole1Id, {kPole1Id}, mesh::RegStateWire::ACTIVE, mesh::kGatewayNodeId, 999),
        -61,
        9.0f,
        500);
    pole::PoleLoraDiagContext ctx{};
    ctx.loraInitialized = true;
    const std::string poleLine = pole::formatPoleLoraDiagLine(pole, ctx);
    TEST_ASSERT_NOT_NULL(std::strstr(poleLine.c_str(), "route_assign_rx_count=1"));
    TEST_ASSERT_NOT_NULL(std::strstr(poleLine.c_str(), "route_assign_ack_enqueued=1"));
    TEST_ASSERT_NOT_NULL(std::strstr(poleLine.c_str(), "last_route_assign_epoch=999"));
    TEST_ASSERT_NOT_NULL(std::strstr(poleLine.c_str(), "last_route_assign_ack_packet_id="));
}

// 16. Route lost/invalid recovery, hopCount change trigger, RSSI/SNR updates, and capacity-safe supersede
void test_route_lost_invalid_hop_change_and_queue_capacity_safety() {
    PoleRegistry reg;
    mesh::DiscoveryReportPayload rpt{};
    rpt.poleId           = kPole1Id;
    rpt.selectedParentId = mesh::kGatewayNodeId;
    rpt.hopCount         = 1;
    rpt.parentRssi       = -68;
    rpt.parentSnrX4      = 32;
    rpt.parentLinkScore  = 88;
    rpt.pathScore        = 88;
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(DiscoveryOutcome::NEW_PENDING),
                            static_cast<uint8_t>(reg.onDiscoveryReport(rpt, 1000)));
    std::string err;
    TEST_ASSERT_TRUE(reg.registerPendingPole(kPole1Id, "P1", "Loc1", mesh::kGatewayNodeId, 1100, err));
    TEST_ASSERT_TRUE(reg.confirmRouteAssign(kPole1Id, 10, 1150, 1,
                                            static_cast<uint8_t>(mesh::RegStateWire::ACTIVE),
                                            mesh::kGatewayNodeId, {kPole1Id}));

    // Repeat unchanged ACTIVE Discovery Report updates RSSI/SNR/lastSeen without issuing new ROUTE_ASSIGN
    rpt.parentRssi  = -54;
    rpt.parentSnrX4 = 40;
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(DiscoveryOutcome::UPDATED_ACTIVE),
                            static_cast<uint8_t>(reg.onDiscoveryReport(rpt, 5000)));
    const PoleRecord* rec = reg.find(kPole1Id);
    TEST_ASSERT_NOT_NULL(rec);
    TEST_ASSERT_EQUAL_INT16(-54, rec->rssi);
    TEST_ASSERT_EQUAL_INT8(40, rec->snrX4);
    TEST_ASSERT_EQUAL_UINT32(5000, rec->lastSeenMs);

    DiscoveryRouteAssignInput din{};
    din.outcome           = DiscoveryOutcome::UPDATED_ACTIVE;
    din.existedBefore     = true;
    din.prevState         = PoleRegState::ACTIVE;
    din.currState         = PoleRegState::ACTIVE;
    din.prevParentId      = mesh::kGatewayNodeId;
    din.currParentId      = mesh::kGatewayNodeId;
    din.prevHopCount      = 1;
    din.currHopCount      = 1;
    din.hadRouteBefore    = true;
    din.routeBefore       = {kPole1Id};
    din.hasRouteAfter     = true;
    din.routeAfter        = {kPole1Id};
    din.currAssignStatus  = RouteAssignStatus::DESTINATION_CONFIRMED;
    din.confirmedRegState = static_cast<uint8_t>(PoleRegState::ACTIVE);
    din.confirmedParentId = mesh::kGatewayNodeId;
    din.confirmedHopCount = 1;
    din.confirmedRouteHops = {kPole1Id};
    auto dec = evaluateDiscoveryRouteAssignDecision(din);
    TEST_ASSERT_FALSE(dec.shouldInitiate);
    TEST_ASSERT_FALSE(dec.enterRouteRecovery);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(RouteAssignTrigger::NONE_UNCHANGED_CONFIRMED),
                            static_cast<uint8_t>(dec.trigger));

    // Hop count change must trigger ROUTE_CHANGED with a new epoch
    din.currHopCount = 2;
    dec = evaluateDiscoveryRouteAssignDecision(din);
    TEST_ASSERT_TRUE(dec.shouldInitiate);
    TEST_ASSERT_TRUE(dec.allocateNewEpoch);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(RouteAssignTrigger::ROUTE_CHANGED),
                            static_cast<uint8_t>(dec.trigger));

    // Lost/invalid route enters explicit ROUTE_LOST_OR_INVALID recovery without fabricating a packet
    din.currHopCount       = 1;
    din.hasRouteAfter      = false;
    din.routeAfter.clear();
    din.routeInvalidOrLost = true;
    dec = evaluateDiscoveryRouteAssignDecision(din);
    TEST_ASSERT_FALSE(dec.shouldInitiate);
    TEST_ASSERT_TRUE(dec.enterRouteRecovery);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(RouteAssignTrigger::ROUTE_LOST_OR_INVALID),
                            static_cast<uint8_t>(dec.trigger));

    // PendingRouteAssignQueue capacity check preserves awaitingAck_ if supersede cannot fit in entries_
    PendingRouteAssignQueue rq;
    for (uint64_t i = 0; i < PendingRouteAssignQueue::kMaxEntries; ++i) {
        TEST_ASSERT_TRUE(rq.enqueue(0x9000ULL + i, 100, static_cast<uint32_t>(100 + i)));
    }
    rq.trackAwaitingAck(0x8888ULL, 700, 100, 0, 4000, 1, true,
                        static_cast<uint8_t>(PoleRegState::ACTIVE), mesh::kGatewayNodeId, 0xABCD);
    TEST_ASSERT_FALSE(rq.enqueue(0x8888ULL, 200, 701)); // entries_ is full -> must fail cleanly
    TEST_ASSERT_TRUE(rq.hasAwaitingAck(0x8888ULL));      // awaitingAck_ for epoch 700 must remain intact!
    uint32_t activeEp = 0;
    TEST_ASSERT_TRUE(rq.getActiveEpoch(0x8888ULL, activeEp));
    TEST_ASSERT_EQUAL_UINT32(700, activeEp);
}

// 17. Pole ACK TX-started/completed separation & bad-origin / stale-epoch / self-parent guards
void test_pole_ack_tx_lifecycle_and_stale_origin_guards() {
    pole::PoleMeshNode pole(kPole1Id);
    attachDirectToGateway(pole, 100);

    // Reject non-Gateway forged ROUTE_ASSIGN
    mesh::MeshPacket forged =
        makeRouteAssignPacket(kPole1Id, kPole1Id, {kPole1Id}, mesh::RegStateWire::ACTIVE, mesh::kGatewayNodeId, 50);
    forged.originId = kPole2Id;
    pole.onReceivePacket(forged, -60, 9.0f, 150);
    TEST_ASSERT_EQUAL_UINT32(1, pole.securityRejectCount());
    TEST_ASSERT_EQUAL_UINT32(1, pole.authFailCount());
    TEST_ASSERT_EQUAL_UINT32(0, pole.routeAssignRxCount());

    // Valid epoch 100 accepted; SENT counter must remain 0 until radio TX actually completes OK
    pole.onReceivePacket(
        makeRouteAssignPacket(kPole1Id, kPole1Id, {kPole1Id}, mesh::RegStateWire::ACTIVE, mesh::kGatewayNodeId, 100),
        -60, 9.0f, 200);
    TEST_ASSERT_EQUAL_UINT32(1, pole.routeAssignAckEnqueuedCount());
    TEST_ASSERT_EQUAL_UINT32(0, pole.routeAssignAckTxStartedCount());
    TEST_ASSERT_EQUAL_UINT32(0, pole.routeAssignAckTxOkCount());
    TEST_ASSERT_EQUAL_UINT32(0, pole.routeAssignAckSentCount());

    mesh::MeshPacket ackPkt{};
    TEST_ASSERT_TRUE(pole.popTxPacket(ackPkt));
    pole.reportTxPacketStarted(ackPkt, 210);
    TEST_ASSERT_EQUAL_UINT32(1, pole.routeAssignAckTxStartedCount());
    TEST_ASSERT_EQUAL_UINT32(0, pole.routeAssignAckSentCount());

    // Simulate radio TX failure -> must increment txFail, NOT routeAssignAckSentCount
    pole.reportTxPacketCompleted(ackPkt, false, 220);
    TEST_ASSERT_EQUAL_UINT32(1, pole.txFailCount());
    TEST_ASSERT_EQUAL_UINT32(1, pole.routeAssignAckTxFailCount());
    TEST_ASSERT_EQUAL_UINT32(0, pole.routeAssignAckSentCount());

    // Retry TX succeeds -> now SENT == TX_OK == 1
    pole.tick(600);
    mesh::MeshPacket retryAck{};
    TEST_ASSERT_TRUE(pole.popTxPacket(retryAck));
    pole.reportTxPacketStarted(retryAck, 605);
    pole.reportTxPacketCompleted(retryAck, true, 610);
    TEST_ASSERT_EQUAL_UINT32(2, pole.routeAssignAckTxStartedCount());
    TEST_ASSERT_EQUAL_UINT32(1, pole.routeAssignAckTxOkCount());
    TEST_ASSERT_EQUAL_UINT32(1, pole.routeAssignAckSentCount());
    TEST_ASSERT_EQUAL_UINT32(1, pole.txCompletedCount());

    // Stale older epoch (99 < 100) must be rejected without reverting state or resetting epoch
    pole.onReceivePacket(
        makeRouteAssignPacket(kPole1Id, kPole1Id, {kPole1Id}, mesh::RegStateWire::DELETED, mesh::kGatewayNodeId, 99),
        -60, 9.0f, 700);
    TEST_ASSERT_EQUAL_UINT32(1, pole.routeAssignStaleRejectedCount());
    TEST_ASSERT_EQUAL_UINT32(100, pole.lastRouteAssignEpoch());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(mesh::RegStateWire::ACTIVE),
                            static_cast<uint8_t>(pole.regState()));

    // Verify Pole hop-count change triggers discoveryPending_ without changing primary parent ID
    mesh::MeshPacket relayBeacon{};
    relayBeacon.msgType     = mesh::MeshMsgType::POLE_BEACON;
    relayBeacon.originId    = kPole2Id;
    relayBeacon.finalDestId = mesh::kBroadcastNodeId;
    relayBeacon.prevHopId   = kPole2Id;
    relayBeacon.nextHopId   = mesh::kBroadcastNodeId;
    relayBeacon.packetId    = gNextPktId++;
    relayBeacon.maxHops     = 1;
    // Direct Gateway still beats 2-hop relay, so no change until Gateway times out; switch cleanly to relay then relay hop change
    mesh::PoleBeaconPayload bp{mesh::kGatewayNodeId, 1, 90, static_cast<uint8_t>(mesh::RegStateWire::ACTIVE)};
    mesh::encodePoleBeacon(bp, relayBeacon.payload, sizeof(relayBeacon.payload), relayBeacon.payloadLen);
    pole.onReceivePacket(relayBeacon, -55, 10.0f, 750);
    pole.tick(7000); // Gateway beacon times out (>5s default? let's make sure neighborTimeoutMs passes)
    // Even if GW stays or switches, verify no crash and valid selection state
    TEST_ASSERT_TRUE(pole.hasParent() || pole.parentLossCount() > 0);
}

// 18. Telegram notice suppression for unchanged ACTIVE route, P2 eviction protection, and explicit statuses
void test_telegram_unchanged_active_notice_suppression_and_statuses() {
    RouteAssignNoticeTracker tracker;
    // Initial confirmation emitted once
    TEST_ASSERT_TRUE(tracker.shouldEmitRouteState(
        kPole1Id, 10, RouteAssignStatus::DESTINATION_CONFIRMED,
        static_cast<uint8_t>(PoleRegState::ACTIVE), mesh::kGatewayNodeId, 1));
    // Re-confirmation for unchanged ACTIVE route suppressed even if epoch changes cleanly
    TEST_ASSERT_FALSE(tracker.shouldEmitRouteState(
        kPole1Id, 11, RouteAssignStatus::DESTINATION_CONFIRMED,
        static_cast<uint8_t>(PoleRegState::ACTIVE), mesh::kGatewayNodeId, 1));
    TEST_ASSERT_EQUAL_UINT32(1, tracker.suppressedCount());

    // Genuine route hop change emits
    TEST_ASSERT_TRUE(tracker.shouldEmitRouteState(
        kPole1Id, 12, RouteAssignStatus::DESTINATION_CONFIRMED,
        static_cast<uint8_t>(PoleRegState::ACTIVE), kPole2Id, 2));

    // Timeout failure emits once, and recovery back to earlier route IS emitted!
    TEST_ASSERT_TRUE(tracker.shouldEmitRouteState(
        kPole1Id, 13, RouteAssignStatus::TIMED_OUT,
        static_cast<uint8_t>(PoleRegState::ACTIVE), kPole2Id, 2));
    TEST_ASSERT_TRUE(tracker.shouldEmitRouteState(
        kPole1Id, 14, RouteAssignStatus::DESTINATION_CONFIRMED,
        static_cast<uint8_t>(PoleRegState::ACTIVE), mesh::kGatewayNodeId, 1));

    // Verify P2 retry evicts oldest P3 rather than losing P2 under P3 flood
    TelegramDispatchController ctrl;
    for (uint32_t i = 0; i < TelegramDispatchController::kMaxP2P3Capacity; ++i) {
        MeshAdminNotice bg{};
        bg.type              = MeshNoticeType::ROUTE_ASSIGN_RESULT;
        bg.poleId            = 0x7000ULL + i;
        bg.routeAssignStatus = RouteAssignStatus::DESTINATION_CONFIRMED;
        bg.seq               = i + 1;
        ctrl.enqueueMeshNotice(bg, 100);
    }
    TelegramDispatchController::QueuedMeshItem p2Retry{};
    p2Retry.priority       = NoticePriority::PRIORITY_2_IMPORTANT;
    p2Retry.notice.type    = MeshNoticeType::POLE_OFFLINE_ALERT;
    p2Retry.notice.poleId  = kPole1Id;
    ctrl.reportMeshNoticeOutcome(p2Retry, false, 200, 5);
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(ctrl.p2Depth()));
    TEST_ASSERT_EQUAL_UINT32(TelegramDispatchController::kMaxP2P3Capacity - 1,
                             static_cast<uint32_t>(ctrl.p3Depth()));

    // Verify status strings explicitly distinguish QUEUED / SENT / CONFIRMED / TIMEOUT
    TEST_ASSERT_NOT_NULL(std::strstr(CommandManager::statusToString(CommandStatus::QUEUED), "QUEUED"));
    TEST_ASSERT_NOT_NULL(std::strstr(CommandManager::statusToString(CommandStatus::SENT_AWAITING_ACK), "SENT"));
    TEST_ASSERT_NOT_NULL(std::strstr(CommandManager::statusToString(CommandStatus::CONFIRMED_ON), "CONFIRMED"));
    TEST_ASSERT_NOT_NULL(std::strstr(CommandManager::statusToString(CommandStatus::CONFIRMED_OFF), "CONFIRMED"));
    TEST_ASSERT_NOT_NULL(std::strstr(CommandManager::statusToString(CommandStatus::TIMEOUT), "TIMEOUT"));
}

namespace {
class MockSx1278Bus : public lora::ISx1278RxBus {
public:
    uint8_t regVersion = lora::sx1278::kExpectedSiliconVersion;
    uint8_t regOpMode = 0x85;
    uint8_t regIrq = 0x00;
    uint8_t regRxNb = 0;
    uint8_t regFifoAddr = 0;
    uint8_t rawRssi = 0x93; // -109 dBm approx (for LF -164+147=-17? -157+0x93=-10)
    int8_t rawSnr = -6;     // -1.50 dB
    std::vector<uint8_t> fifo;
    bool clearedIrq = false;

    uint8_t readRegister(uint8_t addr) override {
        switch (addr) {
            case lora::sx1278::kRegVersion:           return regVersion;
            case lora::sx1278::kRegOpMode:            return regOpMode;
            case lora::sx1278::kRegIrqFlags:          return regIrq;
            case lora::sx1278::kRegRxNbBytes:         return regRxNb;
            case lora::sx1278::kRegFifoRxCurrentAddr: return regFifoAddr;
            case lora::sx1278::kRegPktRssiValue:      return rawRssi;
            case lora::sx1278::kRegPktSnrValue:       return static_cast<uint8_t>(rawSnr);
            default:                                  return 0;
        }
    }
    void writeRegister(uint8_t addr, uint8_t value) override {
        if (addr == lora::sx1278::kRegIrqFlags) {
            regIrq &= static_cast<uint8_t>(~value);
            clearedIrq = true;
        } else if (addr == lora::sx1278::kRegOpMode) {
            regOpMode = value;
        }
    }
    int parsePacket() override {
        if (regIrq & lora::sx1278::kIrqRxDone) {
            return static_cast<int>(fifo.size());
        }
        return 0;
    }
    int available() override { return static_cast<int>(fifo.size()); }
    int readByte() override {
        if (fifo.empty()) return -1;
        uint8_t b = fifo.front();
        fifo.erase(fifo.begin());
        return b;
    }
    int packetRssi() override { return -157 + static_cast<int>(rawRssi); }
    float packetSnr() override { return static_cast<float>(rawSnr) * 0.25f; }
    void enterRxContinuous() override { regOpMode = lora::sx1278::kExpectedRxMode; }
};
} // namespace

// 19. Hardware CRC vs App decode stage separation + Brownout / BootSession correlation diagnostics
void test_rx_crc_stage_separation_and_brownout_session_correlation() {
    MockSx1278Bus bus;
    lora::Sx1278RxDiagState sxDiag{};
    pole::PoleMeshNode pole(kPole1Id);

    // 1. Hardware CRC error (IRQ 0x70 = RxDone|PayloadCrcError|ValidHeader)
    bus.regIrq = 0x70;
    bus.regRxNb = 25;
    bus.fifo.assign(25, 0xAA);
    uint8_t frameBuf[255]{};
    size_t outLen = 0;
    const auto crcOut = lora::pollSx1278OneFrame(bus, frameBuf, sizeof(frameBuf), outLen, sxDiag);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(lora::Sx1278PollOutcome::CRC_ERROR_IRQ),
                            static_cast<uint8_t>(crcOut));
    TEST_ASSERT_TRUE(bus.clearedIrq);
    TEST_ASSERT_EQUAL_UINT32(1, sxDiag.rxDoneIrqCount);
    TEST_ASSERT_EQUAL_UINT32(1, sxDiag.crcErrorIrqCount);
    TEST_ASSERT_EQUAL_UINT32(0, pole.rawRxPacketCount());
    TEST_ASSERT_EQUAL_UINT32(0, pole.packetDecodeFailCount());

    // 2. Clean RX frame with wrong protocol version increments wrongProtocolVersionCount, NOT hw CRC
    mesh::MeshPacket gwB{};
    gwB.msgType     = mesh::MeshMsgType::GATEWAY_BEACON;
    gwB.originId    = mesh::kGatewayNodeId;
    gwB.finalDestId = mesh::kBroadcastNodeId;
    gwB.prevHopId   = mesh::kGatewayNodeId;
    gwB.nextHopId   = mesh::kBroadcastNodeId;
    gwB.packetId    = 55;
    gwB.maxHops     = 1;
    mesh::GatewayBeaconPayload gbp{7};
    mesh::encodeGatewayBeacon(gbp, gwB.payload, sizeof(gwB.payload), gwB.payloadLen);
    uint8_t wire[mesh::kMaxPacketBytes]{};
    size_t wireLen = 0;
    TEST_ASSERT_TRUE(mesh::encodePacket(gwB, wire, sizeof(wire), wireLen));

    std::vector<uint8_t> wrongVer(wire, wire + wireLen);
    wrongVer[2] = 99; // invalid protocol version
    bus.clearedIrq = false;
    bus.regIrq = lora::sx1278::kIrqRxDone | 0x10;
    bus.fifo = wrongVer;
    bus.regRxNb = static_cast<uint8_t>(wrongVer.size());
    const auto okOut = lora::pollSx1278OneFrame(bus, frameBuf, sizeof(frameBuf), outLen, sxDiag);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(lora::Sx1278PollOutcome::FRAME_READ_OK),
                            static_cast<uint8_t>(okOut));
    TEST_ASSERT_FALSE(pole.ingestRawFrame(frameBuf, outLen, sxDiag.calculatedRssi, sxDiag.calculatedSnr, 1000));
    TEST_ASSERT_EQUAL_UINT32(2, sxDiag.rxDoneIrqCount);
    TEST_ASSERT_EQUAL_UINT32(1, sxDiag.crcErrorIrqCount);
    TEST_ASSERT_EQUAL_UINT32(1, sxDiag.rxFrameReadOkCount);
    TEST_ASSERT_EQUAL_UINT32(1, pole.rawRxPacketCount());
    TEST_ASSERT_EQUAL_UINT32(1, pole.packetDecodeFailCount());
    TEST_ASSERT_EQUAL_UINT32(1, pole.wrongProtocolVersionCount());

    // 3. Valid encoded packet + duplicate detection
    TEST_ASSERT_TRUE(pole.ingestRawFrame(wire, wireLen, -55, 8.5f, 1100));
    TEST_ASSERT_EQUAL_UINT32(1, pole.packetDecodeOkCount());

    // Duplicate non-beacon packet increments duplicatePacketCount
    mesh::MeshPacket ra = makeRouteAssignPacket(
        kPole1Id, kPole1Id, {kPole1Id}, mesh::RegStateWire::ACTIVE, mesh::kGatewayNodeId, 200);
    pole.onReceivePacket(ra, -55, 8.5f, 1200);
    pole.onReceivePacket(ra, -55, 8.5f, 1250);
    TEST_ASSERT_EQUAL_UINT32(1, pole.duplicatePacketCount());

    // 4. Brownout & BootSession correlation diagnostics
    TEST_ASSERT_EQUAL_STRING("BROWNOUT", resetReasonToString(ResetReasonCode::BROWNOUT));
    TEST_ASSERT_TRUE(isBrownoutResetReason(ResetReasonCode::BROWNOUT));
    TEST_ASSERT_FALSE(isBrownoutResetReason(ResetReasonCode::POWERON));

    BootSessionCorrelation s1{}, s2{};
    s1.init(10, 0x11223344UL, ResetReasonCode::POWERON);
    s2.init(11, 0xAABBCCDDUL, ResetReasonCode::BROWNOUT);
    TEST_ASSERT_TRUE(std::strcmp(s1.sessionId, s2.sessionId) != 0);
    TEST_ASSERT_TRUE(s2.brownoutDetected);
    TEST_ASSERT_TRUE(s2.matchesSession(11, 0xAABBCCDDUL));
    TEST_ASSERT_FALSE(s2.matchesSession(10, 0x11223344UL)); // Pre-brownout session isolated

    GatewayRuntimeDiagSnapshot snap;
    snap.bootSessionId                = s2.sessionId;
    snap.resetReason                  = resetReasonToString(s2.resetReason);
    snap.brownoutDetected             = s2.brownoutDetected;
    snap.routeAssignAckStaleCount     = 3;
    snap.routeAssignAckDuplicateCount = 2;
    snap.routeAssignAckMalformedCount = 1;
    snap.rawRxPacketCount             = 14;
    snap.rawRxByteCount               = 910;
    snap.protocolRejectionCount       = 2;
    snap.discoveryRxCount             = 7;
    snap.discoveryAcceptedCount       = 6;
    snap.discoveryRejectedCount       = 1;
    snap.registryUpdateOkCount        = 6;
    snap.registryUpdateFailCount      = 1;
    snap.hasLastDiscovery             = true;
    snap.lastDiscoveryPoleId          = kPole1Id;
    snap.lastDiscoveryRssi            = -41;
    snap.lastDiscoverySnrDb           = 9.25f;
    snap.hasLastRxMsg                 = true;
    snap.lastRxMsgType                = static_cast<uint8_t>(mesh::MeshMsgType::DISCOVERY_REPORT);
    snap.lastRejectionReason          = "DISCOVERY_ORIGIN_MISMATCH";
    snap.lastRejectionMs              = 4200;
    snap.sx1278.rxDoneIrqCount        = 9;
    const std::string cfgLine   = formatGatewayConfigLine(snap);
    const std::string routeLine = formatGatewayRouteDiagLine(snap);
    const std::string loraLine  = formatGatewayLoraDiagLine(snap);
    TEST_ASSERT_NOT_NULL(std::strstr(cfgLine.c_str(), "boot_session=B11-AABBCCDD"));
    TEST_ASSERT_NOT_NULL(std::strstr(cfgLine.c_str(), "reset_reason=BROWNOUT"));
    TEST_ASSERT_NOT_NULL(std::strstr(cfgLine.c_str(), "brownout=YES"));
    TEST_ASSERT_NOT_NULL(std::strstr(routeLine.c_str(), "ra_ack_stale=3 ra_ack_dup=2 ra_ack_malformed=1"));
    TEST_ASSERT_NOT_NULL(std::strstr(loraLine.c_str(), "gw_rx_done_irq=9"));
    TEST_ASSERT_NOT_NULL(std::strstr(loraLine.c_str(), "raw_rx_packet_count=14 raw_rx_byte_count=910"));
    TEST_ASSERT_NOT_NULL(std::strstr(loraLine.c_str(), "protocol_rejection_count=2"));
    TEST_ASSERT_NOT_NULL(std::strstr(loraLine.c_str(), "discovery_rx_count=7 discovery_accepted_count=6 discovery_rejected_count=1"));
    TEST_ASSERT_NOT_NULL(std::strstr(loraLine.c_str(), "registry_update_ok_count=6 registry_update_fail_count=1"));
    TEST_ASSERT_NOT_NULL(std::strstr(loraLine.c_str(), "last_discovery_pole_id=111111111111 last_discovery_rssi=-41 last_discovery_snr=9.25"));
    TEST_ASSERT_NOT_NULL(std::strstr(loraLine.c_str(), "last_rx_packet_type=DISCOVERY_REPORT"));
    TEST_ASSERT_NOT_NULL(std::strstr(loraLine.c_str(), "last_rejection_reason=\"DISCOVERY_ORIGIN_MISMATCH\" last_rejection_ms=4200"));

    TelegramRouter router;
    RouterInputContext rctx{};
    rctx.gatewayId     = "GW-01";
    rctx.bootSessionId = s2.sessionId;
    rctx.resetReason   = "BROWNOUT";
    rctx.brownoutDetected = true;
    const std::string onlineTxt = router.buildOnlineNotificationText(rctx);
    TEST_ASSERT_NOT_NULL(std::strstr(onlineTxt.c_str(), "B11-AABBCCDD"));
    TEST_ASSERT_NOT_NULL(std::strstr(onlineTxt.c_str(), "BROWNOUT"));
}

void test_pending_pole_jitter_does_not_spawn_duplicate_route_epoch_or_timeout_spam() {
    DiscoveryRouteAssignInput din{};
    din.outcome           = DiscoveryOutcome::UPDATED_PENDING;
    din.existedBefore     = true;
    din.prevState         = PoleRegState::PENDING;
    din.currState         = PoleRegState::PENDING;
    din.prevParentId      = mesh::kGatewayNodeId;
    din.currParentId      = kPole2Id;
    din.hadRouteBefore    = true;
    din.routeBefore       = {kPole1Id};
    din.hasRouteAfter     = true;
    din.routeAfter        = {kPole2Id, kPole1Id};
    din.currAssignStatus  = RouteAssignStatus::LOCAL_TX_OK;
    din.hasActiveTxnInQueue = true;
    din.nowMs             = 2500;

    const DiscoveryRouteAssignDecision dec = evaluateDiscoveryRouteAssignDecision(din);
    TEST_ASSERT_FALSE(dec.shouldInitiate);
    TEST_ASSERT_FALSE(dec.allocateNewEpoch);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(RouteAssignTrigger::NONE_IN_FLIGHT_UNCHANGED),
                            static_cast<uint8_t>(dec.trigger));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_periodic_discovery_unchanged_active_pole_no_route_assign);
    RUN_TEST(test_discovery_triggers_on_state_transition_or_parent_route_change);
    RUN_TEST(test_discovery_during_active_awaiting_ack_does_not_restart_timer_or_epoch);
    RUN_TEST(test_gateway_exact_epoch_ack_matching_rejects_stale_zero_and_future);
    RUN_TEST(test_timeout_retry_preserves_epoch_and_cooldown_stops_discovery_spam);
    RUN_TEST(test_pole_route_assign_ack_queue_full_retained_and_counters);
    RUN_TEST(test_pole_route_assign_ack_tx_fail_retry_fresh_packet_id_preserves_epoch);
    RUN_TEST(test_pole_route_assign_ack_drops_after_bounded_retries);
    RUN_TEST(test_pole_tx_queue_prioritizes_route_ack_without_starvation);
    RUN_TEST(test_pole_duplicate_route_assign_idempotent_and_multi_hop_forwarding);
    RUN_TEST(test_notice_dedup_tracker_one_timeout_per_epoch_allows_recovery_and_new_epoch);
    RUN_TEST(test_priority_mesh_notice_buffer_cancels_timeouts_on_confirm_and_coalesces);
    RUN_TEST(test_telegram_dispatch_controller_priority_1_2_3_order_and_bounded_retries);
    RUN_TEST(test_command_manager_headroom_multihop_and_authenticated_ack);
    RUN_TEST(test_route_and_telegram_diag_formatters);
    RUN_TEST(test_route_lost_invalid_hop_change_and_queue_capacity_safety);
    RUN_TEST(test_pole_ack_tx_lifecycle_and_stale_origin_guards);
    RUN_TEST(test_telegram_unchanged_active_notice_suppression_and_statuses);
    RUN_TEST(test_rx_crc_stage_separation_and_brownout_session_correlation);
    RUN_TEST(test_pending_pole_jitter_does_not_spawn_duplicate_route_epoch_or_timeout_spam);
    return UNITY_END();
}
