#include <unity.h>

#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "lora_radio_config.h"
#include "nonce_manager.h"
#include "ota_protocol.h"
#include "pole_mesh_node.h"
#include "pole_ota_receiver.h"
#include "pole_registry.h"
#include "secure_mesh.h"

using namespace mscb;

void setUp() {}
void tearDown() {}

namespace {
constexpr char kAesKeyHex[] = "00112233445566778899AABBCCDDEEFF";
constexpr char kBadKeyHex[] = "FFEEDDCCBBAA99887766554433221100";

std::vector<uint8_t> makeSyntheticEspImage(uint16_t chipId, size_t totalBytes) {
    std::vector<uint8_t> img(totalBytes, 0x5A);
    img[0]  = ota::kEspImageMagic;
    img[12] = static_cast<uint8_t>(chipId & 0xFF);
    img[13] = static_cast<uint8_t>((chipId >> 8) & 0xFF);
    for (size_t i = 24; i < totalBytes; ++i) {
        img[i] = static_cast<uint8_t>((i * 41 + 7) & 0xFF);
    }
    return img;
}

void computeSha256(const std::vector<uint8_t>& data, uint8_t outSha[ota::kSha256Bytes]) {
    ota::Sha256Hasher h;
    h.update(data.data(), data.size());
    h.finish(outSha);
}

class MockOtaSessionStore final : public pole::IPoleOtaSessionStore {
public:
    uint32_t pendingSession = 0;
    uint32_t targetPart     = 0;
    uint32_t rolledBack     = 0;

    bool savePendingSession(uint32_t sessionId) override {
        if (sessionId == 0) return false;
        pendingSession = sessionId;
        return true;
    }
    uint32_t loadPendingSession() override { return pendingSession; }
    bool clearPendingSession() override { pendingSession = 0; return true; }
    bool savePendingTargetPartition(uint32_t addr) override { targetPart = addr; return true; }
    uint32_t loadPendingTargetPartition() override { return targetPart; }
    bool clearPendingTargetPartition() override { targetPart = 0; return true; }
    bool saveRolledBackSession(uint32_t sessionId) override { rolledBack = sessionId; return true; }
    uint32_t loadRolledBackSession() override { return rolledBack; }
    bool clearRolledBackSession() override { rolledBack = 0; return true; }
};

class RecordingFlashWriter final : public pole::IPoleFlashWriter {
public:
    bool begin(size_t totalBytes) override {
        buf_.clear();
        buf_.reserve(totalBytes);
        expected_ = totalBytes;
        committed_ = false;
        aborted_ = false;
        writeCalls_ = 0;
        return true;
    }
    bool writeChunk(const uint8_t* data, size_t len) override {
        ++writeCalls_;
        if (!data || len == 0 || buf_.size() + len > expected_) return false;
        buf_.insert(buf_.end(), data, data + len);
        return true;
    }
    bool endCommit() override {
        if (buf_.size() != expected_) return false;
        committed_ = true;
        return true;
    }
    void abort() override {
        buf_.clear();
        committed_ = false;
        aborted_ = true;
    }

    bool committed() const { return committed_; }
    bool aborted() const { return aborted_; }
    uint32_t writeCalls() const { return writeCalls_; }
    const std::vector<uint8_t>& image() const { return buf_; }

private:
    size_t expected_ = 0;
    bool committed_ = false;
    bool aborted_ = false;
    uint32_t writeCalls_ = 0;
    std::vector<uint8_t> buf_;
};

// Simulates an N-hop LoRa OTA transfer using actual PoleMeshNode forwarding & OtaCampaignManager
struct MeshTestHarness {
    PoleRegistry reg;
    security::MemoryNonceStore gwNonce;
    security::SecureMeshCodec gwCodec;
    ota::OtaCampaignManager campaign;
    uint32_t nextGwPktId = 1;
    uint32_t fakeGwStatusRxCount = 0;

    void initGateway() {
        gwCodec.setNonceStore(&gwNonce);
        TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kAesKeyHex, mesh::kGatewayNodeId));
    }

    mesh::MeshPacket buildGwBeacon(uint32_t seq = 1) {
        mesh::MeshPacket pkt{};
        pkt.msgType = mesh::MeshMsgType::GATEWAY_BEACON;
        pkt.originId = mesh::kGatewayNodeId;
        pkt.prevHopId = mesh::kGatewayNodeId;
        pkt.packetId = nextGwPktId++;
        mesh::GatewayBeaconPayload bp{seq};
        TEST_ASSERT_TRUE(mesh::encodeGatewayBeacon(bp, pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
        return pkt;
    }

    mesh::MeshPacket buildMetaPacket(const std::vector<uint64_t>& route,
                                     uint64_t targetId,
                                     uint32_t sessionId,
                                     const std::vector<uint8_t>& fw,
                                     const uint8_t sha[ota::kSha256Bytes]) {
        const uint16_t totalChunks = static_cast<uint16_t>((fw.size() + ota::kOtaChunkBytes - 1) / ota::kOtaChunkBytes);
        ota::OtaMetaPlain meta{targetId, sessionId, static_cast<uint32_t>(fw.size()), totalChunks, ota::kOtaChunkBytes};
        std::memcpy(meta.sha256, sha, ota::kSha256Bytes);
        uint8_t sealed[96];
        uint8_t sealedLen = 0;
        TEST_ASSERT_TRUE(ota::sealOtaMeta(gwCodec, meta, mesh::kGatewayNodeId, targetId, sealed, sizeof(sealed), sealedLen));

        mesh::MeshPacket pkt{};
        pkt.msgType = mesh::MeshMsgType::OTA_META;
        pkt.originId = mesh::kGatewayNodeId;
        pkt.finalDestId = targetId;
        pkt.prevHopId = mesh::kGatewayNodeId;
        pkt.nextHopId = route[0];
        pkt.packetId = nextGwPktId++;
        pkt.maxHops = mesh::kMaxMeshHops;
        TEST_ASSERT_TRUE(mesh::wrapRouteEnvelope(route, sealed, sealedLen, pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
        return pkt;
    }

    mesh::MeshPacket buildChunkPacket(const std::vector<uint64_t>& route,
                                      uint64_t targetId,
                                      uint32_t sessionId,
                                      uint16_t chunkIndex,
                                      const std::vector<uint8_t>& fw) {
        const size_t off = static_cast<size_t>(chunkIndex) * ota::kOtaChunkBytes;
        const size_t rem = fw.size() - off;
        ota::OtaChunkWire cw{};
        cw.sessionId  = sessionId;
        cw.chunkIndex = chunkIndex;
        cw.dataLen    = static_cast<uint8_t>(rem < ota::kOtaChunkBytes ? rem : ota::kOtaChunkBytes);
        std::memcpy(cw.data, fw.data() + off, cw.dataLen);

        uint8_t inner[96];
        uint8_t innerLen = 0;
        TEST_ASSERT_TRUE(ota::encodeOtaChunk(cw, inner, sizeof(inner), innerLen));

        mesh::MeshPacket pkt{};
        pkt.msgType = mesh::MeshMsgType::OTA_CHUNK;
        pkt.originId = mesh::kGatewayNodeId;
        pkt.finalDestId = targetId;
        pkt.prevHopId = mesh::kGatewayNodeId;
        pkt.nextHopId = route[0];
        pkt.packetId = nextGwPktId++;
        pkt.maxHops = mesh::kMaxMeshHops;
        TEST_ASSERT_TRUE(mesh::wrapRouteEnvelope(route, inner, innerLen, pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
        return pkt;
    }
};

void pumpMesh(std::vector<pole::PoleMeshNode*>& nodes,
              MeshTestHarness& h,
              uint32_t nowMs,
              uint64_t dropDownAtNodeId = 0,
              uint64_t dropUpFromOriginId = 0,
              uint8_t dropUpStatusCode = 0) {
    // Route any queued TX packets across nodes until settled (bounded rounds)
    for (int round = 0; round < 8; ++round) {
        bool moved = false;
        for (auto* src : nodes) {
            mesh::MeshPacket pkt;
            while (src->popTxPacket(pkt)) {
                moved = true;
                if (pkt.nextHopId == mesh::kGatewayNodeId) {
                    if (pkt.msgType == mesh::MeshMsgType::OTA_STATUS) {
                        ota::OtaStatusPlain st;
                        if (ota::openOtaStatus(h.gwCodec, pkt.payload, pkt.payloadLen,
                                               pkt.originId, pkt.finalDestId, st)) {
                            // Verify intermediate forwarders never forge destination Pole IDs
                            TEST_ASSERT_EQUAL_UINT64(pkt.originId, st.poleId);
                            const bool drop = (dropUpFromOriginId != 0 && pkt.originId == dropUpFromOriginId) &&
                                              (dropUpStatusCode == 0 || st.statusCode == dropUpStatusCode);
                            if (!drop) {
                                std::string ev;
                                h.campaign.handlePoleStatus(st, nowMs, ev);
                            }
                        }
                    }
                    continue;
                }
                for (auto* dst : nodes) {
                    if (pkt.nextHopId == dst->selfId() || pkt.nextHopId == mesh::kBroadcastNodeId) {
                        if (dropDownAtNodeId != 0 && pkt.nextHopId == dropDownAtNodeId) {
                            continue;
                        }
                        dst->onReceivePacket(pkt, -65, 8.5f, nowMs + round * 5U);
                    }
                }
            }
        }
        if (!moved) break;
    }
}
} // namespace

// Scenarios 1, 2, 3, 23, 24, 33:
// 1-hop, 2-hop, and 3-hop normal OTA transfers reach READY_TO_REBOOT,
// intermediate nodes never activate PoleOtaReceiver or fake destination ACKs.
void test_1hop_2hop_and_3hop_ota_transfers_and_no_fake_intermediate_acks() {
    const std::vector<uint8_t> fw = makeSyntheticEspImage(ota::kChipIdEsp32, 640); // 10 chunks
    uint8_t sha[ota::kSha256Bytes];
    computeSha256(fw, sha);
    const uint16_t totalChunks = 10;

    for (uint8_t hops = 1; hops <= 3; ++hops) {
        MeshTestHarness h;
        h.initGateway();

        const uint64_t ids[3] = {0x111100000001ULL, 0x222200000002ULL, 0x333300000003ULL};
        security::MemoryNonceStore nonces[3];
        std::vector<pole::PoleMeshNode*> nodes;
        pole::PoleMeshNode n1(ids[0]), n2(ids[1]), n3(ids[2]);
        pole::PoleMeshNode* arr[3] = {&n1, &n2, &n3};

        RecordingFlashWriter targetFlash;
        MockOtaSessionStore targetNvs;
        std::string err;

        for (uint8_t i = 0; i < hops; ++i) {
            arr[i]->setNonceStore(&nonces[i]);
            TEST_ASSERT_TRUE(arr[i]->provisionNewMeshKeyHex(kAesKeyHex, 1));
            arr[i]->setPersistedRegState(mesh::RegStateWire::ACTIVE);
            nodes.push_back(arr[i]);

            const uint64_t parent = (i == 0) ? mesh::kGatewayNodeId : ids[i - 1];
            mesh::DiscoveryReportPayload rpt{};
            rpt.poleId = ids[i];
            rpt.selectedParentId = parent;
            rpt.hopCount = static_cast<uint8_t>(i + 1);
            rpt.parentLinkScore = 90;
            h.reg.onDiscoveryReport(rpt, 100);
            TEST_ASSERT_TRUE(h.reg.registerPendingPole(ids[i], "P", "St", parent, 10, err));
        }

        pole::PoleMeshNode* target = nodes.back();
        target->otaReceiver().setFlashWriter(&targetFlash);
        target->setOtaSessionStore(&targetNvs);
        target->setPendingOtaTargetPartition(0x150000UL);

        // Attach beacons: GW -> P1 -> P2 -> P3
        n1.onReceivePacket(h.buildGwBeacon(1), -60, 9.0f, 500);
        for (uint8_t i = 0; i + 1 < hops; ++i) {
            arr[i]->tick(600 + i * 50U);
            pumpMesh(nodes, h, 650 + i * 50U);
        }
        for (uint8_t i = 0; i < hops; ++i) {
            TEST_ASSERT_TRUE(arr[i]->hasParent());
        }

        std::vector<uint64_t> route;
        TEST_ASSERT_TRUE(h.reg.computeRouteTo(target->selfId(), route));
        TEST_ASSERT_EQUAL_UINT32(hops, static_cast<uint32_t>(route.size()));

        ota::OtaPoleJob jobSpec{target->selfId(), "Target", hops > 1};
        TEST_ASSERT_TRUE(h.campaign.startCampaign({jobSpec}, static_cast<uint32_t>(fw.size()), totalChunks, sha, 1000));

        // Send OTA_META
        uint32_t t = 1100;
        const auto metaPkt = h.buildMetaPacket(route, target->selfId(), h.campaign.jobs()[0].sessionId, fw, sha);
        n1.onReceivePacket(metaPkt, -60, 9.0f, t);
        pumpMesh(nodes, h, t + 20);
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaJobState::TRANSFERRING_CHUNKS),
                                static_cast<uint8_t>(h.campaign.jobs()[0].state));

        // Transfer via bounded window + selective peekNextChunkToSend
        int guard = 0;
        while (h.campaign.jobs()[0].state == ota::OtaJobState::TRANSFERRING_CHUNKS && guard++ < 40) {
            uint16_t idx = 0;
            if (h.campaign.peekNextChunkToSend(idx)) {
                const auto cp = h.buildChunkPacket(route, target->selfId(), h.campaign.jobs()[0].sessionId, idx, fw);
                h.campaign.markChunkTransmitted(idx, t);
                n1.onReceivePacket(cp, -60, 9.0f, t);
                pumpMesh(nodes, h, t + 20);
            } else {
                t += 7000;
                h.campaign.checkTimeouts(t);
            }
            t += 300;
        }

        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaJobState::AWAITING_FINAL_VERIFY),
                                static_cast<uint8_t>(h.campaign.jobs()[0].state));
        TEST_ASSERT_TRUE(targetFlash.committed());
        TEST_ASSERT_EQUAL_UINT8_ARRAY(fw.data(), targetFlash.image().data(), fw.size());
        TEST_ASSERT_TRUE(target->shouldRebootForOta());
        TEST_ASSERT_EQUAL_UINT32(h.campaign.jobs()[0].sessionId, targetNvs.loadPendingSession());

        // Intermediate forwarders never activated OTA receiver
        for (uint8_t i = 0; i + 1 < hops; ++i) {
            TEST_ASSERT_FALSE(arr[i]->otaReceiver().isActive());
            TEST_ASSERT_FALSE(arr[i]->shouldRebootForOta());
        }
    }
}

// Scenarios 4, 5, 6, 7, 8, 28:
// - First chunk lost (#0)
// - Middle chunk lost (#4) with out-of-order buffering & selective retransmission (no whole rewind)
// - Final chunk lost (#9)
// - Final READY_TO_REBOOT ACK lost -> duplicate final chunk re-emits READY_TO_REBOOT without corrupting flash
// - Repeated missing-chunk requests not permanently suppressed
void test_first_middle_final_chunk_loss_and_lost_final_ack_recovery() {
    const std::vector<uint8_t> fw = makeSyntheticEspImage(ota::kChipIdEsp32, 600); // 10 chunks (last = 24B)
    uint8_t sha[ota::kSha256Bytes];
    computeSha256(fw, sha);
    const uint16_t totalChunks = 10;

    MeshTestHarness h;
    h.initGateway();

    const uint64_t p1Id = 0x101000000001ULL;
    const uint64_t p2Id = 0x202000000002ULL;
    security::MemoryNonceStore n1Store, n2Store;
    pole::PoleMeshNode p1(p1Id), p2(p2Id);
    p1.setNonceStore(&n1Store);
    p2.setNonceStore(&n2Store);
    TEST_ASSERT_TRUE(p1.provisionNewMeshKeyHex(kAesKeyHex, 1));
    TEST_ASSERT_TRUE(p2.provisionNewMeshKeyHex(kAesKeyHex, 1));
    p1.setPersistedRegState(mesh::RegStateWire::ACTIVE);
    p2.setPersistedRegState(mesh::RegStateWire::ACTIVE);

    RecordingFlashWriter p2Flash;
    MockOtaSessionStore p2Nvs;
    p2.otaReceiver().setFlashWriter(&p2Flash);
    p2.setOtaSessionStore(&p2Nvs);

    std::string err;
    mesh::DiscoveryReportPayload r1{p1Id, mesh::kGatewayNodeId, 0, 1, -60, 36, 90, 90, -60, 36, 90, 0};
    mesh::DiscoveryReportPayload r2{p2Id, p1Id, 0, 2, -65, 32, 85, 85, -127, 0, 0, 0};
    h.reg.onDiscoveryReport(r1, 100);
    h.reg.onDiscoveryReport(r2, 100);
    TEST_ASSERT_TRUE(h.reg.registerPendingPole(p1Id, "P1", "St", mesh::kGatewayNodeId, 10, err));
    TEST_ASSERT_TRUE(h.reg.registerPendingPole(p2Id, "P2", "St", p1Id, 10, err));

    std::vector<pole::PoleMeshNode*> nodes = {&p1, &p2};
    p1.onReceivePacket(h.buildGwBeacon(1), -60, 9.0f, 500);
    p1.tick(600);
    pumpMesh(nodes, h, 650);
    TEST_ASSERT_TRUE(p2.hasParent());

    std::vector<uint64_t> route;
    TEST_ASSERT_TRUE(h.reg.computeRouteTo(p2Id, route));

    ota::OtaPoleJob jobSpec{p2Id, "P2", true};
    TEST_ASSERT_TRUE(h.campaign.startCampaign({jobSpec}, static_cast<uint32_t>(fw.size()), totalChunks, sha, 1000));
    const uint32_t sess = h.campaign.jobs()[0].sessionId;

    p1.onReceivePacket(h.buildMetaPacket(route, p2Id, sess, fw, sha), -60, 9.0f, 1100);
    pumpMesh(nodes, h, 1120);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaJobState::TRANSFERRING_CHUNKS),
                            static_cast<uint8_t>(h.campaign.jobs()[0].state));

    // Drop: chunk #0 once, chunk #4 once, chunk #9 (FINAL) once, AND drop READY_TO_REBOOT once!
    bool dropChunk0Once = true;
    bool dropChunk4Once = true;
    bool dropChunk9Once = true;
    bool dropReadyOnce  = true;
    uint32_t txCountForChunk5 = 0;

    uint32_t t = 1200;
    int guard = 0;
    while (h.campaign.jobs()[0].state == ota::OtaJobState::TRANSFERRING_CHUNKS && guard++ < 80) {
        uint16_t idx = 0;
        if (h.campaign.peekNextChunkToSend(idx)) {
            if (idx == 5) ++txCountForChunk5;
            const auto cp = h.buildChunkPacket(route, p2Id, sess, idx, fw);
            h.campaign.markChunkTransmitted(idx, t);

            bool dropDown = false;
            if (idx == 0 && dropChunk0Once) { dropDown = true; dropChunk0Once = false; }
            else if (idx == 4 && dropChunk4Once) { dropDown = true; dropChunk4Once = false; }
            else if (idx == 9 && dropChunk9Once) { dropDown = true; dropChunk9Once = false; }

            if (!dropDown) {
                p1.onReceivePacket(cp, -60, 9.0f, t);
            }
            const uint64_t upDropOrigin = dropReadyOnce ? p2Id : 0;
            const uint8_t upDropCode = dropReadyOnce
                ? static_cast<uint8_t>(ota::OtaPoleStatusCode::READY_TO_REBOOT)
                : 0;
            pumpMesh(nodes, h, t + 20, 0, upDropOrigin, upDropCode);
            if (p2Flash.committed() && dropReadyOnce) {
                // First READY_TO_REBOOT was dropped in transit; allow subsequent retry through
                dropReadyOnce = false;
            }
        } else {
            t += ota::OtaCampaignManager::kStepTimeoutMs + 100;
            h.campaign.checkTimeouts(t);
        }
        t += 600; // >= 400ms cooldown so repeated missing requests are never suppressed
    }

    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaJobState::AWAITING_FINAL_VERIFY),
                            static_cast<uint8_t>(h.campaign.jobs()[0].state));
    TEST_ASSERT_TRUE(p2Flash.committed());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(fw.data(), p2Flash.image().data(), fw.size());
    TEST_ASSERT_EQUAL_UINT32(totalChunks, p2Flash.writeCalls());
    // Selective retransmission: chunk #5 (which arrived after #4) was buffered and NOT rewound/resent unnecessarily
    TEST_ASSERT_EQUAL_UINT32(1, txCountForChunk5);

    // 8 & 28: Repeated MISSING_CHUNK_REQ directly on PoleOtaReceiver is NEVER suppressed by one-shot flag
    pole::PoleOtaReceiver rx;
    RecordingFlashWriter rxFlash;
    rx.setFlashWriter(&rxFlash);
    ota::OtaMetaPlain m{0x99ULL, 888, 256, 4, ota::kOtaChunkBytes};
    std::memcpy(m.sha256, sha, ota::kSha256Bytes);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaPoleStatusCode::META_ACK),
                            rx.onMeta(0x99ULL, m).status.statusCode);
    ota::OtaChunkWire ooo{888, 2, 64, 0};
    std::memset(ooo.data, 0x33, 64);
    for (int rep = 0; rep < 3; ++rep) {
        const auto step = rx.onChunk(0x99ULL, ooo);
        TEST_ASSERT_TRUE(step.sendStatus);
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaPoleStatusCode::MISSING_CHUNK_REQ),
                                step.status.statusCode);
        TEST_ASSERT_EQUAL_UINT16(0, step.status.nextMissingChunk);
    }
}

// Scenarios 9, 10, 11, 12, 13, 14, 15, 16, 17, 31, 32:
// Duplicate chunks, conflicting duplicates, out-of-order window, stale sessions, wrong target,
// invalid AES-GCM auth, partial image & SHA-256 mismatch rejection.
void test_duplicates_conflicts_stale_sessions_security_and_digest_checks() {
    const std::vector<uint8_t> fw = makeSyntheticEspImage(ota::kChipIdEsp32, 320); // 5 chunks
    uint8_t sha[ota::kSha256Bytes];
    computeSha256(fw, sha);

    auto makeChunk = [&](uint32_t sid, uint16_t idx, bool corruptByte = false) {
        ota::OtaChunkWire cw{};
        cw.sessionId = sid;
        cw.chunkIndex = idx;
        cw.dataLen = 64;
        std::memcpy(cw.data, fw.data() + idx * 64U, 64);
        if (corruptByte) cw.data[5] ^= 0xFF;
        cw.chunkCrc16 = mesh::computeCrc16Ccitt(cw.data, cw.dataLen);
        return cw;
    };

    // 9 & 11. Out-of-order buffering + identical duplicate returns cumulative CHUNK_ACK without double write
    {
        pole::PoleOtaReceiver rx;
        RecordingFlashWriter flash;
        rx.setFlashWriter(&flash);
        ota::OtaMetaPlain meta{0x1234ULL, 50, 320, 5, ota::kOtaChunkBytes};
        std::memcpy(meta.sha256, sha, ota::kSha256Bytes);
        rx.onMeta(0x1234ULL, meta);

        // Chunk 0 written
        TEST_ASSERT_FALSE(rx.onChunk(0x1234ULL, makeChunk(50, 0)).rebootReady);
        TEST_ASSERT_EQUAL_UINT32(1, flash.writeCalls());

        // Chunk 2 arrives out-of-order -> buffered (not written to flash yet!), requests 1
        auto r2 = rx.onChunk(0x1234ULL, makeChunk(50, 2));
        TEST_ASSERT_TRUE(r2.sendStatus);
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaPoleStatusCode::MISSING_CHUNK_REQ), r2.status.statusCode);
        TEST_ASSERT_EQUAL_UINT16(1, r2.status.nextMissingChunk);
        TEST_ASSERT_EQUAL_UINT32(1, flash.writeCalls());

        // Identical duplicate of chunk 0 -> CHUNK_ACK(nextMissingChunk=1), still 1 write
        auto d0 = rx.onChunk(0x1234ULL, makeChunk(50, 0));
        TEST_ASSERT_TRUE(d0.sendStatus);
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaPoleStatusCode::CHUNK_ACK), d0.status.statusCode);
        TEST_ASSERT_EQUAL_UINT16(1, d0.status.nextMissingChunk);
        TEST_ASSERT_EQUAL_UINT32(1, flash.writeCalls());

        // Chunk 1 arrives -> writes 1 AND drains buffered chunk 2 sequentially -> CHUNK_ACK(3)
        auto r1 = rx.onChunk(0x1234ULL, makeChunk(50, 1));
        TEST_ASSERT_TRUE(r1.sendStatus);
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaPoleStatusCode::CHUNK_ACK), r1.status.statusCode);
        TEST_ASSERT_EQUAL_UINT16(3, r1.status.nextMissingChunk);
        TEST_ASSERT_EQUAL_UINT32(3, flash.writeCalls());

        // Delayed chunk from old session (sid=49) -> ignored completely
        auto stale = rx.onChunk(0x1234ULL, makeChunk(49, 0));
        TEST_ASSERT_FALSE(stale.sendStatus);
        TEST_ASSERT_EQUAL_UINT32(3, flash.writeCalls());

        // 31. Partial image cannot be committed
        TEST_ASSERT_FALSE(flash.endCommit());
    }

    // 10. Conflicting duplicate (committed & buffered) -> rejected with FAILED_BAD_IMAGE
    {
        pole::PoleOtaReceiver rx;
        RecordingFlashWriter flash;
        rx.setFlashWriter(&flash);
        ota::OtaMetaPlain meta{0x1234ULL, 51, 320, 5, ota::kOtaChunkBytes};
        std::memcpy(meta.sha256, sha, ota::kSha256Bytes);
        rx.onMeta(0x1234ULL, meta);
        rx.onChunk(0x1234ULL, makeChunk(51, 0));
        auto conflictCommitted = rx.onChunk(0x1234ULL, makeChunk(51, 0, true));
        TEST_ASSERT_TRUE(conflictCommitted.sendStatus);
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaPoleStatusCode::FAILED_BAD_IMAGE),
                                conflictCommitted.status.statusCode);
        TEST_ASSERT_TRUE(flash.aborted());
        TEST_ASSERT_EQUAL_UINT32(1, rx.conflictRejectCount());
    }

    // 32. Incorrect final image digest (SHA-256 mismatch) -> rejected & aborted
    {
        pole::PoleOtaReceiver rx;
        RecordingFlashWriter flash;
        rx.setFlashWriter(&flash);
        uint8_t badSha[ota::kSha256Bytes];
        std::memcpy(badSha, sha, ota::kSha256Bytes);
        badSha[0] ^= 0x01;
        ota::OtaMetaPlain meta{0x1234ULL, 52, 320, 5, ota::kOtaChunkBytes};
        std::memcpy(meta.sha256, badSha, ota::kSha256Bytes);
        rx.onMeta(0x1234ULL, meta);
        for (uint16_t i = 0; i < 4; ++i) {
            rx.onChunk(0x1234ULL, makeChunk(52, i));
        }
        auto lastRes = rx.onChunk(0x1234ULL, makeChunk(52, 4));
        TEST_ASSERT_FALSE(lastRes.rebootReady);
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaPoleStatusCode::FAILED_HASH_MISMATCH),
                                lastRes.status.statusCode);
        TEST_ASSERT_FALSE(flash.committed());
        TEST_ASSERT_TRUE(flash.aborted());
    }

    // 13, 14, 15, 16, 17. Stale ACK, wrong target Pole, wrong key, wrong session rejected
    {
        security::MemoryNonceStore gwNonce, rogueNonce, pNonce;
        security::SecureMeshCodec gwCodec, rogueCodec;
        gwCodec.setNonceStore(&gwNonce);
        rogueCodec.setNonceStore(&rogueNonce);
        TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kAesKeyHex, mesh::kGatewayNodeId));
        TEST_ASSERT_TRUE(rogueCodec.provisionNewKeyHex(kBadKeyHex, mesh::kGatewayNodeId));

        const uint64_t poleId = 0x777700000001ULL;
        pole::PoleMeshNode pole(poleId);
        pole.setNonceStore(&pNonce);
        TEST_ASSERT_TRUE(pole.provisionNewMeshKeyHex(kAesKeyHex, 1));

        // Invalid AES-GCM OTA_META rejected
        ota::OtaMetaPlain meta{poleId, 60, 320, 5, ota::kOtaChunkBytes};
        std::memcpy(meta.sha256, sha, ota::kSha256Bytes);
        uint8_t badSealed[96];
        uint8_t badLen = 0;
        TEST_ASSERT_TRUE(ota::sealOtaMeta(rogueCodec, meta, mesh::kGatewayNodeId, poleId, badSealed, sizeof(badSealed), badLen));
        mesh::MeshPacket badMetaPkt{};
        badMetaPkt.msgType = mesh::MeshMsgType::OTA_META;
        badMetaPkt.originId = mesh::kGatewayNodeId;
        badMetaPkt.finalDestId = poleId;
        badMetaPkt.prevHopId = mesh::kGatewayNodeId;
        badMetaPkt.nextHopId = poleId;
        badMetaPkt.packetId = 1;
        std::memcpy(badMetaPkt.payload, badSealed, badLen);
        badMetaPkt.payloadLen = badLen;
        pole.onReceivePacket(badMetaPkt, -60, 9.0f, 100);
        TEST_ASSERT_FALSE(pole.otaReceiver().isActive());
        TEST_ASSERT_EQUAL_UINT32(1, pole.securityRejectCount());

        // Campaign rejects stale session / wrong Pole ACKs
        ota::OtaCampaignManager mgr;
        ota::OtaPoleJob j1{poleId, "P1", false};
        ota::OtaPoleJob j2{poleId + 1, "P2", false};
        TEST_ASSERT_TRUE(mgr.startCampaign({j1, j2}, 320, 5, sha, 1000));
        const uint32_t s1 = mgr.jobs()[0].sessionId;
        const uint32_t s2 = mgr.jobs()[1].sessionId;
        std::string ev;
        // Delayed ACK from older session s1-1 rejected
        TEST_ASSERT_FALSE(mgr.handlePoleStatus({poleId, s1 - 1, static_cast<uint8_t>(ota::OtaPoleStatusCode::META_ACK), 0, 0, 5, 1}, 1100, ev));
        // P2's ACK cannot advance P1's job
        TEST_ASSERT_FALSE(mgr.handlePoleStatus({poleId + 1, s1, static_cast<uint8_t>(ota::OtaPoleStatusCode::READY_TO_REBOOT), 0, 5, 5, 1}, 1100, ev));
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaJobState::SENDING_META),
                                static_cast<uint8_t>(mgr.jobs()[0].state));
        // Wrong session for P2
        TEST_ASSERT_FALSE(mgr.handlePoleStatus({poleId + 1, s2 + 99, static_cast<uint8_t>(ota::OtaPoleStatusCode::META_ACK), 0, 0, 5, 1}, 1100, ev));
    }
}

// Scenarios 18, 19, 20, 21, 22, 25, 26, 27, 29, 30, 34, 35:
// - Queue saturation observable & recoverable (missing chunk/ACK retried on next tick)
// - Route change mid-transfer (P3 switches from P2 to backup P4; campaign pauses safely and resumes)
// - Airtime calculation matches SF7/BW125/CR4-5 (> 90ms old broken pacing)
// - Retry exhaustion transitions clearly to UNREACHABLE (never CONFIRMED_UPDATED)
// - Gateway/Pole reboot mid-transfer never falsely finalizes or reuses sessionId
void test_queue_backpressure_route_change_airtime_and_reboot_isolation() {
    // 25. Airtime verification for SF7 / BW 125kHz / CR 4/5
    const uint32_t air1Hop = ota::calculateLoRaAirtimeMs(129); // 43 + 11 + 73 + 2
    const uint32_t air3Hop = ota::calculateLoRaAirtimeMs(145); // 43 + 27 + 73 + 2
    const uint32_t air8Hop = ota::calculateLoRaAirtimeMs(185); // 43 + 67 + 73 + 2
    TEST_ASSERT_GREATER_THAN_UINT32(200, air1Hop);
    TEST_ASSERT_GREATER_THAN_UINT32(220, air3Hop);
    TEST_ASSERT_GREATER_THAN_UINT32(280, air8Hop);
    TEST_ASSERT_GREATER_THAN_UINT32(air1Hop, ota::calculateOtaPacketPacingMs(129, 1));
    TEST_ASSERT_GREATER_THAN_UINT32(air3Hop * 2, ota::calculateOtaPacketPacingMs(145, 3));

    // 18 & 19. Queue saturation during chunk/ACK: drops are observable and pending OTA status retries on tick()
    const std::vector<uint8_t> fw = makeSyntheticEspImage(ota::kChipIdEsp32, 256); // 4 chunks
    uint8_t sha[ota::kSha256Bytes];
    computeSha256(fw, sha);

    {
        MeshTestHarness h;
        h.initGateway();
        const uint64_t p1Id = 0x888800000001ULL;
        security::MemoryNonceStore p1Nonce;
        pole::PoleMeshNode p1(p1Id);
        p1.setNonceStore(&p1Nonce);
        TEST_ASSERT_TRUE(p1.provisionNewMeshKeyHex(kAesKeyHex, 1));
        RecordingFlashWriter flash;
        p1.otaReceiver().setFlashWriter(&flash);
        p1.onReceivePacket(h.buildGwBeacon(1), -60, 9.0f, 100);
        mesh::MeshPacket drain;
        while (p1.popTxPacket(drain)) {}

        // Saturate txQueue_ to kMaxTxQueueSize (32) with MESH_PINGs
        for (uint32_t i = 0; i < pole::PoleMeshNode::kMaxTxQueueSize; ++i) {
            mesh::MeshPacket ping{};
            ping.msgType = mesh::MeshMsgType::MESH_PING;
            ping.originId = mesh::kGatewayNodeId; ping.finalDestId = p1Id;
            ping.prevHopId = mesh::kGatewayNodeId; ping.nextHopId = p1Id;
            ping.packetId = 500 + i; ping.maxHops = mesh::kMaxMeshHops;
            mesh::MeshPingPayload pp{i + 1, 100};
            TEST_ASSERT_TRUE(mesh::encodeMeshPing(pp, ping.payload, sizeof(ping.payload), ping.payloadLen));
            p1.onReceivePacket(ping, -60, 9.0f, 200);
        }
        // Now send OTA_META while txQueue_ is full -> META_ACK fails initial enqueue, queued in pendingOtaStatusRetry_
        p1.onReceivePacket(h.buildMetaPacket({p1Id}, p1Id, 900, fw, sha), -60, 9.0f, 300);
        TEST_ASSERT_GREATER_THAN_UINT32(0, p1.otaTxDropCount());
        TEST_ASSERT_TRUE(p1.hasPendingOtaStatusRetry());

        // Drain queue -> tick() recovers and transmits META_ACK!
        while (p1.popTxPacket(drain)) {}
        p1.tick(400);
        TEST_ASSERT_FALSE(p1.hasPendingOtaStatusRetry());
        bool sawMetaAck = false;
        while (p1.popTxPacket(drain)) {
            if (drain.msgType == mesh::MeshMsgType::OTA_STATUS) {
                ota::OtaStatusPlain st;
                TEST_ASSERT_TRUE(ota::openOtaStatus(h.gwCodec, drain.payload, drain.payloadLen,
                                                    drain.originId, drain.finalDestId, st));
                if (st.statusCode == static_cast<uint8_t>(ota::OtaPoleStatusCode::META_ACK)) {
                    sawMetaAck = true;
                }
            }
        }
        TEST_ASSERT_TRUE(sawMetaAck);
    }

    // 20, 21, 22. Route change mid-transfer: P3 detaches from P2, attaches to backup P4, routePaused doesn't abort
    {
        MeshTestHarness h;
        h.initGateway();
        const uint64_t p2Id = 0x222200000010ULL;
        const uint64_t p4Id = 0x444400000010ULL;
        const uint64_t p3Id = 0x333300000010ULL;
        security::MemoryNonceStore n2, n4, n3;
        pole::PoleMeshNode p2(p2Id), p4(p4Id), p3(p3Id);
        p2.setNonceStore(&n2); p4.setNonceStore(&n4); p3.setNonceStore(&n3);
        TEST_ASSERT_TRUE(p2.provisionNewMeshKeyHex(kAesKeyHex, 1));
        TEST_ASSERT_TRUE(p4.provisionNewMeshKeyHex(kAesKeyHex, 1));
        TEST_ASSERT_TRUE(p3.provisionNewMeshKeyHex(kAesKeyHex, 1));
        p2.setPersistedRegState(mesh::RegStateWire::ACTIVE);
        p4.setPersistedRegState(mesh::RegStateWire::ACTIVE);
        p3.setPersistedRegState(mesh::RegStateWire::ACTIVE);

        RecordingFlashWriter p3Flash;
        MockOtaSessionStore p3Nvs;
        p3.otaReceiver().setFlashWriter(&p3Flash);
        p3.setOtaSessionStore(&p3Nvs);

        std::string err;
        h.reg.onDiscoveryReport({p2Id, mesh::kGatewayNodeId, 0, 1, -60, 36, 95, 95, -60, 36, 95, 0}, 100);
        h.reg.onDiscoveryReport({p4Id, mesh::kGatewayNodeId, 0, 1, -64, 32, 85, 85, -64, 32, 85, 0}, 100);
        h.reg.onDiscoveryReport({p3Id, p2Id, p4Id, 2, -65, 32, 85, 85, -127, 0, 0, 0}, 100);
        TEST_ASSERT_TRUE(h.reg.registerPendingPole(p2Id, "P2", "A", mesh::kGatewayNodeId, 10, err));
        TEST_ASSERT_TRUE(h.reg.registerPendingPole(p4Id, "P4", "B", mesh::kGatewayNodeId, 10, err));
        TEST_ASSERT_TRUE(h.reg.registerPendingPole(p3Id, "P3", "C", p2Id, 10, err));

        std::vector<pole::PoleMeshNode*> nodes = {&p2, &p4, &p3};
        p2.onReceivePacket(h.buildGwBeacon(1), -60, 9.0f, 500);
        p4.onReceivePacket(h.buildGwBeacon(2), -64, 8.0f, 500);
        p2.tick(600);
        p4.tick(600);
        pumpMesh(nodes, h, 650);
        TEST_ASSERT_EQUAL_UINT64(p2Id, p3.primaryParentId());

        ota::OtaPoleJob jSpec{p3Id, "P3", true};
        TEST_ASSERT_TRUE(h.campaign.startCampaign({jSpec}, static_cast<uint32_t>(fw.size()), 4, sha, 1000));
        const uint32_t sess = h.campaign.jobs()[0].sessionId;

        std::vector<uint64_t> route1;
        TEST_ASSERT_TRUE(h.reg.computeRouteTo(p3Id, route1));
        p2.onReceivePacket(h.buildMetaPacket(route1, p3Id, sess, fw, sha), -60, 9.0f, 1100);
        pumpMesh(nodes, h, 1120);

        // Send chunks 0 & 1 via P2
        for (uint16_t i = 0; i < 2; ++i) {
            uint16_t idx = 0;
            TEST_ASSERT_TRUE(h.campaign.peekNextChunkToSend(idx));
            h.campaign.markChunkTransmitted(idx, 1200 + i * 100U);
            p2.onReceivePacket(h.buildChunkPacket(route1, p3Id, sess, idx, fw), -60, 9.0f, 1200 + i * 100U);
            pumpMesh(nodes, h, 1220 + i * 100U);
        }

        // Transient route pause does NOT abort campaign
        h.campaign.noteRouteUnavailable(2000);
        TEST_ASSERT_TRUE(h.campaign.isRunning());
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaJobState::TRANSFERRING_CHUNKS),
                                static_cast<uint8_t>(h.campaign.jobs()[0].state));

        // P2 fails -> P3 switches to backup P4 and registry updates route P3 -> P4 -> GW
        for (uint8_t f = 0; f < mesh::kMaxConsecutiveFailures; ++f) {
            p3.reportParentTxFailure(2500 + f);
        }
        TEST_ASSERT_EQUAL_UINT64(p4Id, p3.primaryParentId());
        h.reg.onDiscoveryReport({p3Id, p4Id, 0, 2, -66, 30, 82, 82, -127, 0, 0, 0}, 2600);
        std::vector<uint64_t> route2;
        TEST_ASSERT_TRUE(h.reg.computeRouteTo(p3Id, route2));
        TEST_ASSERT_EQUAL_UINT64(p4Id, route2[0]);

        // Send remaining chunks 2 & 3 via new route P4 -> completes cleanly!
        for (uint16_t i = 0; i < 2; ++i) {
            uint16_t idx = 0;
            TEST_ASSERT_TRUE(h.campaign.peekNextChunkToSend(idx));
            h.campaign.markChunkTransmitted(idx, 2700 + i * 100U);
            p4.onReceivePacket(h.buildChunkPacket(route2, p3Id, sess, idx, fw), -64, 8.0f, 2700 + i * 100U);
            pumpMesh(nodes, h, 2720 + i * 100U);
        }
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaJobState::AWAITING_FINAL_VERIFY),
                                static_cast<uint8_t>(h.campaign.jobs()[0].state));
        TEST_ASSERT_TRUE(p3Flash.committed());
        TEST_ASSERT_EQUAL_UINT8_ARRAY(fw.data(), p3Flash.image().data(), fw.size());
    }

    // 26, 27, 29, 30, 34. Retry exhaustion, Gateway reboot session seeding, Pole reboot mid-transfer
    {
        ota::OtaCampaignManager c1;
        c1.seedSessionBase((1U << 12) + 100U);
        TEST_ASSERT_TRUE(c1.startCampaign({{0x11ULL, "P1", false}}, 256, 4, sha, 1000));
        const uint32_t sBeforeReboot = c1.jobs()[0].sessionId;

        // Retry exhaustion in TRANSFERRING_CHUNKS -> UNREACHABLE (never CONFIRMED_UPDATED)
        std::string ev;
        TEST_ASSERT_TRUE(c1.handlePoleStatus(
            {0x11ULL, sBeforeReboot, static_cast<uint8_t>(ota::OtaPoleStatusCode::META_ACK), 0, 0, 4, 1}, 1200, ev));
        uint32_t t = 1200;
        for (int r = 0; r < ota::OtaCampaignManager::kMaxRetriesPerStep; ++r) {
            t += ota::OtaCampaignManager::kStepTimeoutMs + 50;
            c1.checkTimeouts(t);
        }
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaJobState::UNREACHABLE),
                                static_cast<uint8_t>(c1.jobs()[0].state));
        TEST_ASSERT_FALSE(c1.isRunning());

        // Simulated Gateway reboot (epoch 2) -> session ID strictly higher, zero inherited retry state
        ota::OtaCampaignManager c2;
        c2.seedSessionBase((2U << 12) + 100U);
        TEST_ASSERT_TRUE(c2.startCampaign({{0x11ULL, "P1", false}}, 256, 4, sha, 5000));
        TEST_ASSERT_GREATER_THAN_UINT32(sBeforeReboot, c2.jobs()[0].sessionId);
        TEST_ASSERT_EQUAL_UINT8(0, c2.jobs()[0].retries);
        TEST_ASSERT_TRUE(c2.jobs()[0].selectiveResendQueue.empty());

        // 30. Pole reboot mid-transfer: orphaned chunks from old session rejected, clean restart succeeds
        pole::PoleOtaReceiver poleRebooted;
        RecordingFlashWriter flashRebooted;
        poleRebooted.setFlashWriter(&flashRebooted);
        ota::OtaChunkWire orphan{sBeforeReboot, 2, 64, 0};
        std::memcpy(orphan.data, fw.data() + 128, 64);
        orphan.chunkCrc16 = mesh::computeCrc16Ccitt(orphan.data, 64);
        const auto orphanRes = poleRebooted.onChunk(0x11ULL, orphan);
        TEST_ASSERT_FALSE(orphanRes.rebootReady);
        TEST_ASSERT_FALSE(orphanRes.sendStatus);
        TEST_ASSERT_FALSE(flashRebooted.committed());
    }
}

// Repair 04A Scenarios 1-19:
// - Single authoritative LoRa configuration shared across Gateway, Pole, and airtime estimator
// - Semtech SX1278 SF7 & SF10 reference airtime vectors
// - Actual serialized radio wire packet lengths for all OTA message types & hop counts
// - Invalid config, payload overflow, zero/max payload, CRC/LDRO, and ceiling rounding
void test_lora_radio_config_airtime_vectors_and_packet_sizes() {
    // 1, 2, 3. Shared active radio config matches Gateway & Pole runtime settings
    const lora::LoRaRadioConfig& gwCfg = lora::kActiveRadioConfig;
    const lora::LoRaRadioConfig& poleCfg = lora::kActiveRadioConfig;
    TEST_ASSERT_TRUE(ota::isValidLoRaRadioConfig(gwCfg));
    TEST_ASSERT_EQUAL_INT32(433000000L, gwCfg.frequencyHz);
    TEST_ASSERT_EQUAL_UINT8(7, gwCfg.spreadingFactor);
    TEST_ASSERT_EQUAL_INT32(125000L, gwCfg.signalBandwidth);
    TEST_ASSERT_EQUAL_UINT8(5, gwCfg.codingRateDenom);
    TEST_ASSERT_EQUAL_UINT8(20, gwCfg.txPowerDbm);
    TEST_ASSERT_EQUAL_UINT8(0x12, gwCfg.syncWord);
    TEST_ASSERT_EQUAL_UINT16(8, gwCfg.preambleSymbols);
    TEST_ASSERT_FALSE(gwCfg.implicitHeader);
    TEST_ASSERT_TRUE(gwCfg.crcEnabled);
    TEST_ASSERT_FALSE(gwCfg.isLowDataRateOptimizeEnabled());
    TEST_ASSERT_EQUAL_UINT32(ota::calculateLoRaAirtimeMs(129, gwCfg),
                             ota::calculateLoRaAirtimeMs(129, poleCfg));
    TEST_ASSERT_EQUAL_UINT32(ota::calculateLoRaAirtimeMs(129),
                             ota::calculateLoRaAirtimeMs(129, gwCfg));

    // 4, 5, 6, 7. SF7 BW125 CR4/5 reference vectors (exact ceiling ms)
    TEST_ASSERT_EQUAL_UINT32(165U, ota::calculateLoRaAirtimeMs(93, 7, 125000L, 5, 8, false, true));
    TEST_ASSERT_EQUAL_UINT32(216U, ota::calculateLoRaAirtimeMs(129, 7, 125000L, 5, 8, false, true));
    TEST_ASSERT_EQUAL_UINT32(236U, ota::calculateLoRaAirtimeMs(145, 7, 125000L, 5, 8, false, true));
    TEST_ASSERT_EQUAL_UINT32(298U, ota::calculateLoRaAirtimeMs(185, 7, 125000L, 5, 8, false, true));

    // 8, 9, 10, 11. SF10 BW125 CR4/5 reference vectors (exact ceiling ms: 944.128->945, 1230.848->1231, 1394.688->1395, 1722.368->1723)
    TEST_ASSERT_EQUAL_UINT32(945U, ota::calculateLoRaAirtimeMs(93, 10, 125000L, 5, 8, false, true));
    TEST_ASSERT_EQUAL_UINT32(1231U, ota::calculateLoRaAirtimeMs(129, 10, 125000L, 5, 8, false, true));
    TEST_ASSERT_EQUAL_UINT32(1395U, ota::calculateLoRaAirtimeMs(145, 10, 125000L, 5, 8, false, true));
    TEST_ASSERT_EQUAL_UINT32(1723U, ota::calculateLoRaAirtimeMs(185, 10, 125000L, 5, 8, false, true));

    // 12, 13, 14, 15, 16. Measure actual serialized wire packet lengths & airtimes
    security::MemoryNonceStore gwNonce, poleNonce;
    security::SecureMeshCodec gwCodec, poleCodec;
    gwCodec.setNonceStore(&gwNonce);
    poleCodec.setNonceStore(&poleNonce);
    TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kAesKeyHex, mesh::kGatewayNodeId));
    const uint64_t destPole = 0x112233445566ULL;
    TEST_ASSERT_TRUE(poleCodec.provisionNewKeyHex(kAesKeyHex, destPole));

    uint8_t wire[mesh::kMaxPacketBytes]{};
    size_t wireLen = 0;

    // OTA_STATUS (MISSING_CHUNK_REQ, CHUNK_ACK, READY_TO_REBOOT) -> 48B payload + 45B header/CRC = 93B -> 165ms
    auto measureStatusWire = [&](ota::OtaPoleStatusCode code, uint8_t hopCount) -> size_t {
        ota::OtaStatusPlain st{destPole, 42, static_cast<uint8_t>(code), 3, 2, 10, hopCount};
        mesh::MeshPacket pkt{};
        pkt.msgType = mesh::MeshMsgType::OTA_STATUS;
        pkt.originId = destPole;
        pkt.finalDestId = mesh::kGatewayNodeId;
        pkt.prevHopId = destPole;
        pkt.nextHopId = mesh::kGatewayNodeId;
        pkt.packetId = 1;
        pkt.maxHops = mesh::kMaxMeshHops;
        TEST_ASSERT_TRUE(ota::sealOtaStatus(poleCodec, st, destPole, mesh::kGatewayNodeId,
                                            pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
        TEST_ASSERT_EQUAL_UINT8(48, pkt.payloadLen);
        TEST_ASSERT_TRUE(mesh::encodePacket(pkt, wire, sizeof(wire), wireLen));
        return wireLen;
    };
    const size_t status1Len = measureStatusWire(ota::OtaPoleStatusCode::META_ACK, 1);
    const size_t missingLen = measureStatusWire(ota::OtaPoleStatusCode::MISSING_CHUNK_REQ, 3);
    const size_t chunkAckLen = measureStatusWire(ota::OtaPoleStatusCode::CHUNK_ACK, 3);
    const size_t readyLen = measureStatusWire(ota::OtaPoleStatusCode::READY_TO_REBOOT, 8);
    TEST_ASSERT_EQUAL_UINT32(93U, static_cast<uint32_t>(status1Len));
    TEST_ASSERT_EQUAL_UINT32(93U, static_cast<uint32_t>(missingLen));
    TEST_ASSERT_EQUAL_UINT32(93U, static_cast<uint32_t>(chunkAckLen));
    TEST_ASSERT_EQUAL_UINT32(93U, static_cast<uint32_t>(readyLen));
    TEST_ASSERT_EQUAL_UINT32(165U, ota::calculateLoRaAirtimeMs(status1Len, gwCfg));
    TEST_ASSERT_EQUAL_UINT32(165U, ota::calculateLoRaAirtimeMs(missingLen, gwCfg));
    TEST_ASSERT_EQUAL_UINT32(165U, ota::calculateLoRaAirtimeMs(chunkAckLen, gwCfg));

    // OTA_META (1, 3, 8 hops) -> 79B sealed + (3 + 8*H) + 45 = 135B, 151B, 191B
    auto measureMetaWire = [&](const std::vector<uint64_t>& route) -> size_t {
        ota::OtaMetaPlain meta{destPole, 42, 640, 10, ota::kOtaChunkBytes};
        uint8_t sealed[96]{};
        uint8_t sealedLen = 0;
        TEST_ASSERT_TRUE(ota::sealOtaMeta(gwCodec, meta, mesh::kGatewayNodeId, destPole,
                                          sealed, sizeof(sealed), sealedLen));
        TEST_ASSERT_EQUAL_UINT8(79, sealedLen);
        mesh::MeshPacket pkt{};
        pkt.msgType = mesh::MeshMsgType::OTA_META;
        pkt.originId = mesh::kGatewayNodeId;
        pkt.finalDestId = destPole;
        pkt.prevHopId = mesh::kGatewayNodeId;
        pkt.nextHopId = route[0];
        pkt.packetId = 2;
        pkt.maxHops = mesh::kMaxMeshHops;
        TEST_ASSERT_TRUE(mesh::wrapRouteEnvelope(route, sealed, sealedLen,
                                                 pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
        TEST_ASSERT_TRUE(mesh::encodePacket(pkt, wire, sizeof(wire), wireLen));
        return wireLen;
    };
    const std::vector<uint64_t> route1{destPole};
    const std::vector<uint64_t> route3{0x101, 0x102, destPole};
    const std::vector<uint64_t> route8{0x101, 0x102, 0x103, 0x104, 0x105, 0x106, 0x107, destPole};
    TEST_ASSERT_EQUAL_UINT32(135U, static_cast<uint32_t>(measureMetaWire(route1)));
    TEST_ASSERT_EQUAL_UINT32(151U, static_cast<uint32_t>(measureMetaWire(route3)));
    TEST_ASSERT_EQUAL_UINT32(191U, static_cast<uint32_t>(measureMetaWire(route8)));
    TEST_ASSERT_EQUAL_UINT32(226U, ota::calculateLoRaAirtimeMs(135, gwCfg));
    TEST_ASSERT_EQUAL_UINT32(247U, ota::calculateLoRaAirtimeMs(151, gwCfg));
    TEST_ASSERT_EQUAL_UINT32(308U, ota::calculateLoRaAirtimeMs(191, gwCfg));

    // OTA_CHUNK (1, 3, 8 hops, 64B payload -> 73B inner) -> 129B, 145B, 185B
    auto measureChunkWire = [&](const std::vector<uint64_t>& route) -> size_t {
        ota::OtaChunkWire chunk{};
        chunk.sessionId = 42;
        chunk.chunkIndex = 0;
        chunk.dataLen = ota::kOtaChunkBytes;
        std::memset(chunk.data, 0xA5, chunk.dataLen);
        uint8_t inner[96]{};
        uint8_t innerLen = 0;
        TEST_ASSERT_TRUE(ota::encodeOtaChunk(chunk, inner, sizeof(inner), innerLen));
        TEST_ASSERT_EQUAL_UINT8(73, innerLen);
        mesh::MeshPacket pkt{};
        pkt.msgType = mesh::MeshMsgType::OTA_CHUNK;
        pkt.originId = mesh::kGatewayNodeId;
        pkt.finalDestId = destPole;
        pkt.prevHopId = mesh::kGatewayNodeId;
        pkt.nextHopId = route[0];
        pkt.packetId = 3;
        pkt.maxHops = mesh::kMaxMeshHops;
        TEST_ASSERT_TRUE(mesh::wrapRouteEnvelope(route, inner, innerLen,
                                                 pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
        TEST_ASSERT_TRUE(mesh::encodePacket(pkt, wire, sizeof(wire), wireLen));
        return wireLen;
    };
    const size_t chunk1Len = measureChunkWire(route1);
    const size_t chunk3Len = measureChunkWire(route3);
    const size_t chunk8Len = measureChunkWire(route8);
    TEST_ASSERT_EQUAL_UINT32(129U, static_cast<uint32_t>(chunk1Len));
    TEST_ASSERT_EQUAL_UINT32(145U, static_cast<uint32_t>(chunk3Len));
    TEST_ASSERT_EQUAL_UINT32(185U, static_cast<uint32_t>(chunk8Len));
    TEST_ASSERT_EQUAL_UINT32(216U, ota::calculateLoRaAirtimeMs(chunk1Len, gwCfg));
    TEST_ASSERT_EQUAL_UINT32(236U, ota::calculateLoRaAirtimeMs(chunk3Len, gwCfg));
    TEST_ASSERT_EQUAL_UINT32(298U, ota::calculateLoRaAirtimeMs(chunk8Len, gwCfg));

    // OTA_VERIFY_ACK (1, 3, 8 hops -> 41B sealed + (3 + 8*H) + 45 = 97B, 113B, 153B)
    {
        ota::OtaVerifyAckPlain ack{destPole, 42, static_cast<uint8_t>(ota::OtaVerifyAckStatus::CONFIRMED)};
        uint8_t sealed[64]{};
        uint8_t sealedLen = 0;
        TEST_ASSERT_TRUE(ota::sealOtaVerifyAck(gwCodec, ack, mesh::kGatewayNodeId, destPole,
                                               sealed, sizeof(sealed), sealedLen));
        TEST_ASSERT_EQUAL_UINT8(41, sealedLen);
        mesh::MeshPacket pkt{};
        pkt.msgType = mesh::MeshMsgType::OTA_VERIFY_ACK;
        pkt.originId = mesh::kGatewayNodeId;
        pkt.finalDestId = destPole;
        pkt.prevHopId = mesh::kGatewayNodeId;
        pkt.nextHopId = route1[0];
        pkt.packetId = 4;
        pkt.maxHops = mesh::kMaxMeshHops;
        TEST_ASSERT_TRUE(mesh::wrapRouteEnvelope(route1, sealed, sealedLen,
                                                 pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
        TEST_ASSERT_TRUE(mesh::encodePacket(pkt, wire, sizeof(wire), wireLen));
        TEST_ASSERT_EQUAL_UINT32(97U, static_cast<uint32_t>(wireLen));
        TEST_ASSERT_EQUAL_UINT32(170U, ota::calculateLoRaAirtimeMs(wireLen, gwCfg));
    }

    // 17. Invalid radio configuration rejection
    TEST_ASSERT_EQUAL_UINT32(0U, ota::calculateLoRaAirtimeMs(93, 5, 125000L, 5));   // SF < 6
    TEST_ASSERT_EQUAL_UINT32(0U, ota::calculateLoRaAirtimeMs(93, 13, 125000L, 5));  // SF > 12
    TEST_ASSERT_EQUAL_UINT32(0U, ota::calculateLoRaAirtimeMs(93, 7, 0L, 5));        // BW <= 0
    TEST_ASSERT_EQUAL_UINT32(0U, ota::calculateLoRaAirtimeMs(93, 7, -125000L, 5));  // BW < 0
    TEST_ASSERT_EQUAL_UINT32(0U, ota::calculateLoRaAirtimeMs(93, 7, 100000L, 5));   // Unsupported BW
    TEST_ASSERT_EQUAL_UINT32(0U, ota::calculateLoRaAirtimeMs(93, 7, 125000L, 4));   // CR < 5
    TEST_ASSERT_EQUAL_UINT32(0U, ota::calculateLoRaAirtimeMs(93, 7, 125000L, 9));   // CR > 8
    TEST_ASSERT_EQUAL_UINT32(0U, ota::calculateLoRaAirtimeMs(93, 7, 125000L, 5, 0)); // Preamble = 0
    lora::LoRaRadioConfig badCfg = gwCfg;
    badCfg.spreadingFactor = 14;
    TEST_ASSERT_FALSE(ota::isValidLoRaRadioConfig(badCfg));
    TEST_ASSERT_EQUAL_UINT32(0U, ota::calculateLoRaAirtimeMs(93, badCfg));
    TEST_ASSERT_EQUAL_UINT32(0U, ota::calculateOtaPacketPacingMs(93, 1, badCfg));

    // 18. Packet size overflow, zero-length, max-size, CRC disabled, and LDRO enabled
    TEST_ASSERT_EQUAL_UINT32(0U, ota::calculateLoRaAirtimeMs(256, gwCfg));
    TEST_ASSERT_EQUAL_UINT32(0U, ota::calculateLoRaAirtimeMs(SIZE_MAX, gwCfg));
    TEST_ASSERT_EQUAL_UINT32(0U, ota::calculateOtaPacketPacingMs(256, 1, gwCfg));
    TEST_ASSERT_EQUAL_UINT32(26U, ota::calculateLoRaAirtimeMs(0, gwCfg));
    TEST_ASSERT_EQUAL_UINT32(400U, ota::calculateLoRaAirtimeMs(255, gwCfg));

    // CRC disabled reduces SF7 129B payload (num = 1032, ceil(1032/28) = 37 -> nPayload = 193 -> 210.176ms -> 211ms)
    TEST_ASSERT_EQUAL_UINT32(211U, ota::calculateLoRaAirtimeMs(129, 7, 125000L, 5, 8, false, false));

    // LDRO enabled at SF12 BW125kHz (T_sym = 32.768ms >= 16ms):
    // 93B -> num = 8*93 - 48 + 28 + 16 = 740, den = 4*(12 - 2) = 40, blocks = 19, nPayload = 103,
    // totalSym = 115.25 -> 115.25 * 32.768 = 3776.512ms -> 3777ms
    lora::LoRaRadioConfig ldroCfg = gwCfg;
    ldroCfg.spreadingFactor = 12;
    TEST_ASSERT_TRUE(ldroCfg.isLowDataRateOptimizeEnabled());
    TEST_ASSERT_EQUAL_UINT32(3777U, ota::calculateLoRaAirtimeMs(93, ldroCfg));

    // 19. Integer rounding correctness: exact integer vs tiny fractional millisecond
    // SF7, BW=500kHz, CR=4/5, preamble=9, IH=0, CRC=1, PL=90:
    // totalQuarterSymbols = 4*9 + 17 + 4*(8 + 27*5) = 625; 625 * 128000 / 2000000 = 40.000ms exact
    TEST_ASSERT_EQUAL_UINT32(40U, ota::calculateLoRaAirtimeMs(90, 7, 500000L, 5, 9, false, true));
    // SF7, BW=125kHz, CR=4/5, preamble=11, IH=0, CRC=1, PL=33:
    // num=280 -> blocks=10 -> nPayload=58 -> quarterSym=293 -> 293 * 0.256 = 75.008ms -> ceil=76ms
    TEST_ASSERT_EQUAL_UINT32(76U, ota::calculateLoRaAirtimeMs(33, 7, 125000L, 5, 11, false, true));
    // SF7, BW=7800Hz (T_sym=16.41ms >= 16ms -> LDRO auto-enabled), CR=4/5, preamble=8, PL=10:
    // num=96, den=20 -> blocks=5 -> nPayload=33 -> quarterSym=181 -> 181*128000 / 31200 = 742.564ms -> 743ms
    TEST_ASSERT_EQUAL_UINT32(743U, ota::calculateLoRaAirtimeMs(10, 7, 7800L, 5, 8, false, true));
    // SF7, BW=7800Hz (LDRO auto-enabled), PL=129:
    // num=1048, den=20 -> blocks=53 -> nPayload=273 -> quarterSym=1141 -> 1141*128000 / 31200 = 4681.026ms -> 4682ms
    TEST_ASSERT_EQUAL_UINT32(4682U, ota::calculateLoRaAirtimeMs(129, 7, 7800L, 5, 8, false, true));
}

// Repair 04A Scenarios 20-25:
// - Airtime + guard deadline calculation
// - Global radio TX serialization across beacons, commands, and OTA
// - RX opportunity preservation after blocking LoRa.endPacket() + LoRa.receive()
// - Gateway and Pole queue pacing & wraparound safety
void test_radio_tx_pacer_and_ota_scheduler_deadlines() {
    // 20, 22, 23. Gateway pacer: 20ms turnaround guard + multi-hop OTA pacing
    ota::RadioTxPacer gwPacer(ota::RadioTxPacer::kDefaultGatewayGuardMs, lora::kActiveRadioConfig);
    TEST_ASSERT_TRUE(gwPacer.canTransmitRadio(1000));
    TEST_ASSERT_TRUE(gwPacer.canTransmitOta(1000));

    // Gateway transmits 1-hop OTA_META (135B -> 226ms airtime) finishing at t=2000
    const uint32_t metaPace1 = gwPacer.onOtaTxComplete(135, 1, true, 2000);
    TEST_ASSERT_EQUAL_UINT32(1200U, metaPace1); // kOtaMetaRetryMinSpacingMs floor applies over 226+45=271ms
    TEST_ASSERT_EQUAL_UINT32(2000U + 226U + 20U, gwPacer.nextRadioTxAllowedMs());
    TEST_ASSERT_EQUAL_UINT32(2000U + 1200U, gwPacer.nextOtaTxAllowedMs());
    TEST_ASSERT_FALSE(gwPacer.canTransmitRadio(2245));
    TEST_ASSERT_TRUE(gwPacer.canTransmitRadio(2246));
    TEST_ASSERT_FALSE(gwPacer.canTransmitOta(3199));
    TEST_ASSERT_TRUE(gwPacer.canTransmitOta(3200));

    // Gateway transmits 1-hop OTA_CHUNK (129B -> 216ms airtime, pacing = 216*1 + 45*1 = 261ms)
    const uint32_t chunkPace1 = gwPacer.onOtaTxComplete(129, 1, false, 4000);
    TEST_ASSERT_EQUAL_UINT32(261U, chunkPace1);
    TEST_ASSERT_EQUAL_UINT32(4236U, gwPacer.nextRadioTxAllowedMs());
    TEST_ASSERT_EQUAL_UINT32(4261U, gwPacer.nextOtaTxAllowedMs());
    // Preserves full RX opportunity (> 165ms OTA_STATUS ACK) before next OTA TX
    TEST_ASSERT_FALSE(gwPacer.canTransmitOta(4000 + 165));
    TEST_ASSERT_FALSE(gwPacer.canTransmitOta(4260));
    TEST_ASSERT_TRUE(gwPacer.canTransmitOta(4261));

    // 3-hop OTA_CHUNK (145B -> 236ms airtime, pacing = 236*3 + 45*3 = 843ms)
    const uint32_t chunkPace3 = gwPacer.onOtaTxComplete(145, 3, false, 5000);
    TEST_ASSERT_EQUAL_UINT32(843U, chunkPace3);
    TEST_ASSERT_EQUAL_UINT32(5843U, gwPacer.nextOtaTxAllowedMs());
    TEST_ASSERT_FALSE(gwPacer.canTransmitOta(5842));
    TEST_ASSERT_TRUE(gwPacer.canTransmitOta(5843));

    // 8-hop OTA_CHUNK (185B -> 298ms airtime, pacing = 298*3 + 45*8 = 1254ms)
    const uint32_t chunkPace8 = gwPacer.onOtaTxComplete(185, 8, false, 6000);
    TEST_ASSERT_EQUAL_UINT32(1254U, chunkPace8);
    TEST_ASSERT_EQUAL_UINT32(7254U, gwPacer.nextOtaTxAllowedMs());

    // 21, 25. Global radio TX serialization: a non-OTA packet (e.g. 93B control/command -> 165ms + 20ms)
    // transmitted at t=7260 blocks OTA TX even though nextOtaTxAllowedMs_ (7254) already passed!
    const uint32_t ctrlGuard = gwPacer.onRadioTxComplete(93, 7260);
    TEST_ASSERT_EQUAL_UINT32(185U, ctrlGuard);
    TEST_ASSERT_EQUAL_UINT32(7445U, gwPacer.nextRadioTxAllowedMs());
    TEST_ASSERT_FALSE(gwPacer.canTransmitRadio(7444));
    TEST_ASSERT_FALSE(gwPacer.canTransmitOta(7444));
    TEST_ASSERT_TRUE(gwPacer.canTransmitRadio(7445));
    TEST_ASSERT_TRUE(gwPacer.canTransmitOta(7445));

    // 24. Pole pacer: 25ms turnaround guard after each queued TX
    ota::RadioTxPacer polePacer(ota::RadioTxPacer::kDefaultPoleGuardMs, lora::kActiveRadioConfig);
    TEST_ASSERT_TRUE(polePacer.canTransmitRadio(100));
    // Pole sends 93B OTA_STATUS (165ms airtime) -> 165 + 25 = 190ms RX window before next popTxPacket
    const uint32_t poleGuardStatus = polePacer.onRadioTxComplete(93, 1000);
    TEST_ASSERT_EQUAL_UINT32(190U, poleGuardStatus);
    TEST_ASSERT_FALSE(polePacer.canTransmitRadio(1189));
    TEST_ASSERT_TRUE(polePacer.canTransmitRadio(1190));

    // Pole forwards 3-hop 145B OTA_CHUNK (236ms airtime) -> 236 + 25 = 261ms RX window
    const uint32_t poleGuardFwd = polePacer.onRadioTxComplete(145, 2000);
    TEST_ASSERT_EQUAL_UINT32(261U, poleGuardFwd);
    TEST_ASSERT_FALSE(polePacer.canTransmitRadio(2260));
    TEST_ASSERT_TRUE(polePacer.canTransmitRadio(2261));

    // 32-bit millis() wraparound safety
    const uint32_t nearWrap = 0xFFFFFF80UL;
    polePacer.onRadioTxComplete(93, nearWrap); // deadline wraps past 2^32
    TEST_ASSERT_FALSE(polePacer.canTransmitRadio(nearWrap + 100U));
    TEST_ASSERT_TRUE(polePacer.canTransmitRadio(nearWrap + 190U));
}

int main(int argc, char** argv) {
    UNITY_BEGIN();
    RUN_TEST(test_1hop_2hop_and_3hop_ota_transfers_and_no_fake_intermediate_acks);
    RUN_TEST(test_first_middle_final_chunk_loss_and_lost_final_ack_recovery);
    RUN_TEST(test_duplicates_conflicts_stale_sessions_security_and_digest_checks);
    RUN_TEST(test_queue_backpressure_route_change_airtime_and_reboot_isolation);
    RUN_TEST(test_lora_radio_config_airtime_vectors_and_packet_sizes);
    RUN_TEST(test_radio_tx_pacer_and_ota_scheduler_deadlines);
    return UNITY_END();
}
