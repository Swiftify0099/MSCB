#include <unity.h>

#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "ota_protocol.h"
#include "pole_mesh_node.h"
#include "pole_ota_receiver.h"
#include "pole_registry.h"
#include "secure_mesh.h"
#include "telegram_router.h"

using namespace mscb;

void setUp() {}
void tearDown() {}

namespace {
constexpr char kAesKeyHex[] = "00112233445566778899AABBCCDDEEFF";

std::vector<uint8_t> makeSyntheticEspImage(uint16_t chipId, size_t totalBytes) {
    std::vector<uint8_t> img(totalBytes, 0xA5);
    img[0]  = ota::kEspImageMagic;
    img[12] = static_cast<uint8_t>(chipId & 0xFF);
    img[13] = static_cast<uint8_t>((chipId >> 8) & 0xFF);
    for (size_t i = 24; i < totalBytes; ++i) {
        img[i] = static_cast<uint8_t>((i * 37 + 11) & 0xFF);
    }
    return img;
}

class MockOtaNvsStore final : public pole::IPoleOtaSessionStore {
public:
    uint32_t storedSession = 0;
    bool failSave  = false;
    bool failClear = false;
    uint32_t saveCalls  = 0;
    uint32_t clearCalls = 0;

    bool savePendingSession(uint32_t sessionId) override {
        ++saveCalls;
        if (failSave || sessionId == 0) {
            return false;
        }
        storedSession = sessionId;
        return true;
    }

    uint32_t loadPendingSession() override {
        return storedSession;
    }

    bool clearPendingSession() override {
        ++clearCalls;
        if (failClear) {
            return false;
        }
        storedSession = 0;
        return true;
    }
};

uint32_t gSimGwPktId = 5000;

mesh::MeshPacket buildGwOtaVerifyAckPacket(security::SecureMeshCodec& gwCodec,
                                           const std::vector<uint64_t>& route,
                                           uint64_t targetPoleId,
                                           uint32_t sessionId,
                                           uint8_t ackStatus = static_cast<uint8_t>(ota::OtaVerifyAckStatus::CONFIRMED)) {
    ota::OtaVerifyAckPlain ack;
    ack.targetPoleId = targetPoleId;
    ack.sessionId    = sessionId;
    ack.ackStatus    = ackStatus;

    uint8_t sealed[64];
    uint8_t sealedLen = 0;
    TEST_ASSERT_TRUE(ota::sealOtaVerifyAck(gwCodec, ack, mesh::kGatewayNodeId, targetPoleId,
                                           sealed, sizeof(sealed), sealedLen));

    mesh::MeshPacket pkt;
    pkt.msgType     = mesh::MeshMsgType::OTA_VERIFY_ACK;
    pkt.originId    = mesh::kGatewayNodeId;
    pkt.finalDestId = targetPoleId;
    pkt.prevHopId   = mesh::kGatewayNodeId;
    pkt.nextHopId   = route[0];
    pkt.packetId    = gSimGwPktId++;
    pkt.maxHops     = mesh::kMaxMeshHops;
    TEST_ASSERT_TRUE(mesh::wrapRouteEnvelope(route, sealed, sealedLen,
                                             pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
    return pkt;
}
} // namespace

void test_sha256_and_esp_chip_header_validation() {
    // NIST / RFC 6234 SHA-256("abc") = ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad
    ota::Sha256Hasher h;
    const uint8_t abc[3] = {'a', 'b', 'c'};
    h.update(abc, 3);
    uint8_t digest[ota::kSha256Bytes];
    h.finish(digest);
    TEST_ASSERT_EQUAL_STRING(
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
        ota::toSha256Hex(digest).c_str());

    // Target MCU validation: Gateway rejects Pole (0x0000); Pole rejects Gateway (0x0009)
    const auto gwImg   = makeSyntheticEspImage(ota::kChipIdEsp32S3, 256);
    const auto poleImg = makeSyntheticEspImage(ota::kChipIdEsp32, 256);
    std::string err;
    TEST_ASSERT_TRUE(ota::validateEspFirmwareHeader(gwImg.data(), gwImg.size(), ota::OtaTargetChip::ESP32S3_GW, err));
    TEST_ASSERT_FALSE(ota::validateEspFirmwareHeader(poleImg.data(), poleImg.size(), ota::OtaTargetChip::ESP32S3_GW, err));
    TEST_ASSERT_TRUE(ota::validateEspFirmwareHeader(poleImg.data(), poleImg.size(), ota::OtaTargetChip::ESP32_POLE, err));
    TEST_ASSERT_FALSE(ota::validateEspFirmwareHeader(gwImg.data(), gwImg.size(), ota::OtaTargetChip::ESP32_POLE, err));
}

void test_telegram_ota_menu_auth_and_url_validation() {
    TelegramRouter router;
    RouterInputContext ctx;
    ctx.authorizedAdminChatId = "10001";
    ctx.firmwareVersion       = "5.0.0-phase5";
    ctx.stagedPoleOtaReady    = true;
    ctx.stagedPoleOtaBytes    = 320000;
    ctx.stagedPoleOtaChunks   = 5000;
    ctx.stagedPoleOtaShaPrefix = "abcdef123456";

    PoleRecord r1{};
    r1.poleId = 0x111100000001ULL; r1.name = "P1"; r1.state = PoleRegState::ACTIVE;
    r1.parentId = mesh::kGatewayNodeId;
    PoleRecord r2{};
    r2.poleId = 0x222200000002ULL; r2.name = "P2"; r2.state = PoleRegState::ACTIVE;
    r2.parentId = r1.poleId;
    ctx.poles = {r1, r2};

    // Unauthorized user blocked from OTA menu
    const auto unauth = router.handleIncoming("99999", "cmd:ota", true, ctx);
    TEST_ASSERT_TRUE(unauth.replyText.find("Unauthorized") != std::string::npos);

    // Authorized admin opens OTA menu & selects Gateway OTA
    const auto menu = router.handleIncoming("10001", "cmd:ota", true, ctx);
    TEST_ASSERT_TRUE(menu.inlineKeyboardJson.find("ota:gw") != std::string::npos);
    TEST_ASSERT_TRUE(menu.inlineKeyboardJson.find("ota:all") != std::string::npos);

    const auto gwPrompt = router.handleIncoming("10001", "ota:gw", true, ctx);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(AdminInputState::AWAITING_GW_OTA_SOURCE),
                            static_cast<uint8_t>(router.inputState()));

    const auto gwUrlOut = router.handleIncoming("10001", "http://192.168.1.10:8000/gw.bin", false, ctx);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(RouterActionType::START_GW_OTA_URL),
                            static_cast<uint8_t>(gwUrlOut.action));
    TEST_ASSERT_EQUAL_STRING("http://192.168.1.10:8000/gw.bin", gwUrlOut.otaUrl.c_str());

    // All Poles OTA confirmation shows both Direct & Indirect count
    const auto allAsk = router.handleIncoming("10001", "ota:all", true, ctx);
    TEST_ASSERT_TRUE(allAsk.replyText.find("1 Direct, 1 Indirect") != std::string::npos);
    const auto allGo = router.handleIncoming("10001", "ota:all_cfm", true, ctx);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(RouterActionType::START_POLE_OTA_ALL),
                            static_cast<uint8_t>(allGo.action));
}

void test_indirect_3hop_pole_ota_missing_chunk_recovery_and_reboot_verify() {
    // 3-hop path: Gateway -> Direct Parent (P1) -> Intermediate Pole (P2) -> Target Pole (P3)
    const uint64_t p1Id = 0x111111111111ULL;
    const uint64_t p2Id = 0x222222222222ULL;
    const uint64_t p3Id = 0x333333333333ULL;

    PoleRegistry reg;
    std::string err;
    auto regPole = [&](uint64_t id, const std::string& name, uint64_t parent, uint8_t hops) {
        mesh::DiscoveryReportPayload rpt{};
        rpt.poleId = id; rpt.selectedParentId = parent; rpt.hopCount = hops; rpt.parentLinkScore = 90;
        reg.onDiscoveryReport(rpt, 100);
        TEST_ASSERT_TRUE(reg.registerPendingPole(id, name, "Rd", parent, 10, err));
    };
    regPole(p1Id, "P1", mesh::kGatewayNodeId, 1);
    regPole(p2Id, "P2", p1Id, 2);
    regPole(p3Id, "P3", p2Id, 3);

    security::MemoryNonceStore p1Nonce, p2Nonce, p3Nonce, gwNonce;
    pole::PoleMeshNode p1(p1Id);
    pole::PoleMeshNode p2(p2Id);
    pole::PoleMeshNode p3(p3Id);
    pole::MemoryFlashWriter p3Flash;
    MockOtaNvsStore p3Nvs;
    p3.otaReceiver().setFlashWriter(&p3Flash);
    p3.setOtaSessionStore(&p3Nvs);

    p1.setNonceStore(&p1Nonce);
    p2.setNonceStore(&p2Nonce);
    p3.setNonceStore(&p3Nonce);
    TEST_ASSERT_TRUE(p1.provisionNewMeshKeyHex(kAesKeyHex, 1));
    TEST_ASSERT_TRUE(p2.provisionNewMeshKeyHex(kAesKeyHex, 1));
    TEST_ASSERT_TRUE(p3.provisionNewMeshKeyHex(kAesKeyHex, 1));
    p1.setPersistedRegState(mesh::RegStateWire::ACTIVE);
    p2.setPersistedRegState(mesh::RegStateWire::ACTIVE);
    p3.setPersistedRegState(mesh::RegStateWire::ACTIVE);

    // Attach P1 -> GW, P2 -> P1, P3 -> P2
    mesh::MeshPacket gwB{};
    gwB.msgType = mesh::MeshMsgType::GATEWAY_BEACON;
    gwB.originId = mesh::kGatewayNodeId; gwB.prevHopId = mesh::kGatewayNodeId; gwB.packetId = 1;
    mesh::GatewayBeaconPayload gbp{1};
    mesh::encodeGatewayBeacon(gbp, gwB.payload, sizeof(gwB.payload), gwB.payloadLen);
    p1.onReceivePacket(gwB, -65, 9.0f, 1000);
    p1.tick(1000);
    mesh::MeshPacket tx;
    while (p1.popTxPacket(tx)) {
        if (tx.msgType == mesh::MeshMsgType::POLE_BEACON) p2.onReceivePacket(tx, -66, 8.5f, 1000);
    }
    p2.tick(1000);
    while (p2.popTxPacket(tx)) {
        if (tx.msgType == mesh::MeshMsgType::POLE_BEACON) p3.onReceivePacket(tx, -67, 8.0f, 1000);
    }
    p3.tick(1000);
    while (p3.popTxPacket(tx)) {}

    // Create 350-byte Pole firmware image (6 LoRa chunks of <= 64B)
    const auto firmware = makeSyntheticEspImage(ota::kChipIdEsp32, 350);
    ota::Sha256Hasher hasher;
    hasher.update(firmware.data(), firmware.size());
    uint8_t fwSha[ota::kSha256Bytes];
    hasher.finish(fwSha);
    const uint16_t totalChunks = static_cast<uint16_t>((firmware.size() + ota::kOtaChunkBytes - 1) / ota::kOtaChunkBytes);
    TEST_ASSERT_EQUAL_UINT16(6, totalChunks);

    security::SecureMeshCodec gwCodec;
    gwCodec.setNonceStore(&gwNonce);
    TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kAesKeyHex, mesh::kGatewayNodeId));

    ota::OtaCampaignManager campaign;
    ota::OtaPoleJob targetJob;
    targetJob.poleId = p3Id; targetJob.poleName = "P3"; targetJob.isIndirect = true;
    TEST_ASSERT_TRUE(campaign.startCampaign({targetJob}, firmware.size(), totalChunks, fwSha, 2000));

    std::vector<uint64_t> route;
    TEST_ASSERT_TRUE(reg.computeRouteTo(p3Id, route));
    TEST_ASSERT_EQUAL_UINT32(3, static_cast<uint32_t>(route.size()));

    uint32_t gwPktId = 100;
    auto routeDownAndUp = [&](const mesh::MeshPacket& downPkt, bool dropAtP3, uint32_t nowMs) {
        p1.onReceivePacket(downPkt, -65, 9.0f, nowMs);
        mesh::MeshPacket hop1;
        while (p1.popTxPacket(hop1)) {
            if (hop1.nextHopId == p2Id) {
                p2.onReceivePacket(hop1, -66, 8.5f, nowMs + 10);
            }
        }
        mesh::MeshPacket hop2;
        while (p2.popTxPacket(hop2)) {
            if (hop2.nextHopId == p3Id && !dropAtP3) {
                p3.onReceivePacket(hop2, -67, 8.0f, nowMs + 20);
            }
        }
        // Pump upstream OTA_STATUS packets P3 -> P2 -> P1 -> Gateway
        mesh::MeshPacket up;
        while (p3.popTxPacket(up)) {
            if (up.nextHopId == p2Id) p2.onReceivePacket(up, -67, 8.0f, nowMs + 30);
        }
        while (p2.popTxPacket(up)) {
            if (up.nextHopId == p1Id) p1.onReceivePacket(up, -66, 8.5f, nowMs + 40);
        }
        while (p1.popTxPacket(up)) {
            if (up.nextHopId == mesh::kGatewayNodeId && up.msgType == mesh::MeshMsgType::OTA_STATUS) {
                ota::OtaStatusPlain st;
                TEST_ASSERT_TRUE(ota::openOtaStatus(gwCodec, up.payload, up.payloadLen,
                                                    up.originId, up.finalDestId, st));
                std::string ev;
                campaign.handlePoleStatus(st, nowMs + 50, ev);
            }
        }
    };

    // 1. Send OTA_META along 3 hops -> P3 replies META_ACK
    ota::OtaPoleJob* job = campaign.currentActiveJob();
    TEST_ASSERT_NOT_NULL(job);
    ota::OtaMetaPlain meta{p3Id, job->sessionId, static_cast<uint32_t>(firmware.size()), totalChunks, ota::kOtaChunkBytes};
    std::memcpy(meta.sha256, fwSha, ota::kSha256Bytes);
    uint8_t sealedMeta[96];
    uint8_t sealedMetaLen = 0;
    TEST_ASSERT_TRUE(ota::sealOtaMeta(gwCodec, meta, mesh::kGatewayNodeId, p3Id, sealedMeta, sizeof(sealedMeta), sealedMetaLen));

    mesh::MeshPacket metaPkt;
    metaPkt.msgType = mesh::MeshMsgType::OTA_META;
    metaPkt.originId = mesh::kGatewayNodeId; metaPkt.finalDestId = p3Id;
    metaPkt.prevHopId = mesh::kGatewayNodeId; metaPkt.nextHopId = route[0];
    metaPkt.packetId = gwPktId++; metaPkt.maxHops = mesh::kMaxMeshHops;
    TEST_ASSERT_TRUE(mesh::wrapRouteEnvelope(route, sealedMeta, sealedMetaLen, metaPkt.payload, sizeof(metaPkt.payload), metaPkt.payloadLen));
    routeDownAndUp(metaPkt, false, 2100);

    // Intermediate P1 & P2 did NOT start OTA receiver
    TEST_ASSERT_FALSE(p1.otaReceiver().isActive());
    TEST_ASSERT_FALSE(p2.otaReceiver().isActive());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaJobState::TRANSFERRING_CHUNKS),
                            static_cast<uint8_t>(job->state));

    // 2. Transfer chunks 0..5, deliberately dropping chunk #3 on first pass!
    bool droppedChunk3Once = false;
    uint32_t simTime = 2200;
    int guard = 0;
    while (job->state == ota::OtaJobState::TRANSFERRING_CHUNKS && guard++ < 25) {
        const uint16_t idx = job->nextChunkToSend;
        if (idx >= totalChunks) break;

        ota::OtaChunkWire cw;
        cw.sessionId  = job->sessionId;
        cw.chunkIndex = idx;
        const size_t off = static_cast<size_t>(idx) * ota::kOtaChunkBytes;
        const size_t rem = firmware.size() - off;
        cw.dataLen = static_cast<uint8_t>(rem < ota::kOtaChunkBytes ? rem : ota::kOtaChunkBytes);
        std::memcpy(cw.data, firmware.data() + off, cw.dataLen);

        uint8_t inner[96];
        uint8_t innerLen = 0;
        TEST_ASSERT_TRUE(ota::encodeOtaChunk(cw, inner, sizeof(inner), innerLen));

        mesh::MeshPacket cp;
        cp.msgType = mesh::MeshMsgType::OTA_CHUNK;
        cp.originId = mesh::kGatewayNodeId; cp.finalDestId = p3Id;
        cp.prevHopId = mesh::kGatewayNodeId; cp.nextHopId = route[0];
        cp.packetId = gwPktId++; cp.maxHops = mesh::kMaxMeshHops;
        TEST_ASSERT_TRUE(mesh::wrapRouteEnvelope(route, inner, innerLen, cp.payload, sizeof(cp.payload), cp.payloadLen));

        ++job->nextChunkToSend;
        const bool drop = (idx == 3 && !droppedChunk3Once);
        if (drop) droppedChunk3Once = true;
        routeDownAndUp(cp, drop, simTime);
        simTime += 100;
    }

    // P3 recovered missing chunk #3, verified SHA-256, persisted ota_psess, committed flash, and is ready to reboot!
    TEST_ASSERT_TRUE(p3Flash.committed());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(firmware.data(), p3Flash.image().data(), firmware.size());
    TEST_ASSERT_TRUE(p3.shouldRebootForOta());
    TEST_ASSERT_EQUAL_UINT32(job->sessionId, p3Nvs.loadPendingSession());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaJobState::AWAITING_FINAL_VERIFY),
                            static_cast<uint8_t>(job->state));
    // Must NOT mark CONFIRMED_UPDATED before reboot verification!
    TEST_ASSERT_TRUE(campaign.isRunning());

    // 3. Simulate P3 reboot preserving identity, Parent, Schedule, & DesiredRelay, keeping ota_psess until ACK!
    pole::PoleMeshNode p3Rebooted(p3Id);
    p3Rebooted.setNonceStore(&p3Nonce);
    p3Rebooted.setOtaSessionStore(&p3Nvs);
    TEST_ASSERT_TRUE(p3Rebooted.setSecurityKeyHex(kAesKeyHex, 2));
    PoleSchedule savedSched{true, 18, 30, 6, 0, 7};
    p3Rebooted.restorePersistedState(mesh::RegStateWire::ACTIVE, 12, 1, savedSched);
    TEST_ASSERT_EQUAL_UINT32(job->sessionId, p3Nvs.loadPendingSession());
    p3Rebooted.setPendingOtaVerifySession(p3Nvs.loadPendingSession());
    // Pending session must NOT be cleared during startup!
    TEST_ASSERT_EQUAL_UINT32(job->sessionId, p3Nvs.loadPendingSession());

    // Re-attach to P2 & tick -> sends INSTALLED_VERIFIED upstream through P2 -> P1 -> Gateway
    mesh::MeshPacket p2B{};
    p2B.msgType = mesh::MeshMsgType::POLE_BEACON;
    p2B.originId = p2Id; p2B.prevHopId = p2Id; p2B.packetId = 888;
    mesh::PoleBeaconPayload p2bp{p1Id, 2, 85, 1};
    mesh::encodePoleBeacon(p2bp, p2B.payload, sizeof(p2B.payload), p2B.payloadLen);
    p3Rebooted.onReceivePacket(p2B, -67, 8.0f, 10000);
    p3Rebooted.tick(10000);

    bool ackSentByGw = false;
    mesh::MeshPacket gwAckPkt{};
    mesh::MeshPacket up;
    while (p3Rebooted.popTxPacket(up)) {
        if (up.nextHopId == p2Id) p2.onReceivePacket(up, -67, 8.0f, 10010);
    }
    while (p2.popTxPacket(up)) {
        if (up.nextHopId == p1Id) p1.onReceivePacket(up, -66, 8.5f, 10020);
    }
    while (p1.popTxPacket(up)) {
        if (up.nextHopId == mesh::kGatewayNodeId && up.msgType == mesh::MeshMsgType::OTA_STATUS) {
            ota::OtaStatusPlain st;
            TEST_ASSERT_TRUE(ota::openOtaStatus(gwCodec, up.payload, up.payloadLen,
                                                up.originId, up.finalDestId, st));
            std::string ev;
            TEST_ASSERT_TRUE(campaign.handlePoleStatus(st, 10030, ev));
            if (st.statusCode == static_cast<uint8_t>(ota::OtaPoleStatusCode::INSTALLED_VERIFIED)) {
                gwAckPkt = buildGwOtaVerifyAckPacket(gwCodec, route, st.poleId, st.sessionId);
                ackSentByGw = true;
            }
        }
    }
    TEST_ASSERT_TRUE(ackSentByGw);
    // Before ACK arrives at P3, ota_psess is still persisted in simulated NVS
    TEST_ASSERT_EQUAL_UINT32(job->sessionId, p3Nvs.loadPendingSession());

    // Route Gateway OTA_VERIFY_ACK downstream: Gateway -> P1 -> P2 -> P3Rebooted
    p1.onReceivePacket(gwAckPkt, -65, 9.0f, 10040);
    mesh::MeshPacket down;
    while (p1.popTxPacket(down)) {
        if (down.nextHopId == p2Id) p2.onReceivePacket(down, -66, 8.5f, 10050);
    }
    while (p2.popTxPacket(down)) {
        if (down.nextHopId == p3Id) p3Rebooted.onReceivePacket(down, -67, 8.0f, 10060);
    }

    // Only after valid Gateway ACK does P3 clear NVS ota_psess and pending RAM state
    TEST_ASSERT_EQUAL_UINT32(0, p3Nvs.loadPendingSession());
    TEST_ASSERT_FALSE(p3Rebooted.hasPendingOtaVerify());
    TEST_ASSERT_TRUE(p3Rebooted.isOtaVerifyConfirmed());
    TEST_ASSERT_FALSE(p3Rebooted.isOtaNvsCleanupPending());

    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaJobState::CONFIRMED_UPDATED),
                            static_cast<uint8_t>(campaign.jobs()[0].state));
    TEST_ASSERT_FALSE(campaign.isRunning());
    // Preserved state verified after OTA reboot
    TEST_ASSERT_EQUAL_UINT32(12, p3Rebooted.lastExecutedSeq());
    TEST_ASSERT_EQUAL_INT8(1, p3Rebooted.desiredRelayOn());
    TEST_ASSERT_TRUE(p3Rebooted.scheduler().schedule().enabled);
}

void test_corrupted_ota_rejected_and_all_pole_campaign_handles_unreachable() {
    // 1. Corrupted firmware byte -> SHA-256 mismatch -> abort flash write!
    const auto firmware = makeSyntheticEspImage(ota::kChipIdEsp32, 128);
    ota::Sha256Hasher h;
    h.update(firmware.data(), firmware.size());
    uint8_t fwSha[ota::kSha256Bytes];
    h.finish(fwSha);

    pole::PoleOtaReceiver rx;
    pole::MemoryFlashWriter flash;
    rx.setFlashWriter(&flash);

    ota::OtaMetaPlain meta{0x1111ULL, 55, 128, 2, ota::kOtaChunkBytes};
    std::memcpy(meta.sha256, fwSha, ota::kSha256Bytes);
    auto r0 = rx.onMeta(0x1111ULL, meta);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaPoleStatusCode::META_ACK), r0.status.statusCode);

    ota::OtaChunkWire c0{55, 0, 64, 0};
    std::memcpy(c0.data, firmware.data(), 64);
    TEST_ASSERT_FALSE(rx.onChunk(0x1111ULL, c0).rebootReady);

    ota::OtaChunkWire c1{55, 1, 64, 0};
    std::memcpy(c1.data, firmware.data() + 64, 64);
    c1.data[10] ^= 0xFF; // Corrupt byte after header
    const auto r1 = rx.onChunk(0x1111ULL, c1);
    TEST_ASSERT_FALSE(r1.rebootReady);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaPoleStatusCode::FAILED_HASH_MISMATCH),
                            r1.status.statusCode);
    TEST_ASSERT_FALSE(flash.committed());
    TEST_ASSERT_TRUE(flash.aborted());

    // 2. All Pole OTA campaign tracks separate status & marks unreachable Pole honestly
    ota::OtaCampaignManager mgr;
    ota::OtaPoleJob j1{0x1001ULL, "Direct-1", false};
    ota::OtaPoleJob j2{0x1002ULL, "Indirect-2", true};
    TEST_ASSERT_TRUE(mgr.startCampaign({j1, j2}, 128, 2, fwSha, 1000));

    // Direct-1 completes & verifies
    std::string ev;
    mgr.handlePoleStatus({0x1001ULL, mgr.jobs()[0].sessionId,
                          static_cast<uint8_t>(ota::OtaPoleStatusCode::INSTALLED_VERIFIED), 0, 2, 2, 1},
                         2000, ev);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaJobState::CONFIRMED_UPDATED),
                            static_cast<uint8_t>(mgr.jobs()[0].state));

    // Indirect-2 never responds across max retries -> marked UNREACHABLE (not updated!)
    uint32_t t = 7000;
    for (int i = 0; i < ota::OtaCampaignManager::kMaxRetriesPerStep; ++i) {
        mgr.checkTimeouts(t);
        t += ota::OtaCampaignManager::kStepTimeoutMs + 100;
    }
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaJobState::UNREACHABLE),
                            static_cast<uint8_t>(mgr.jobs()[1].state));
    TEST_ASSERT_FALSE(mgr.isRunning());
}

void test_ota_nvs_persistence_no_parent_queue_full_and_controlled_retry() {
    const uint64_t poleId = 0x444444444444ULL;
    const auto firmware = makeSyntheticEspImage(ota::kChipIdEsp32, 64);
    ota::Sha256Hasher h;
    h.update(firmware.data(), firmware.size());
    uint8_t fwSha[ota::kSha256Bytes];
    h.finish(fwSha);

    security::MemoryNonceStore gwNonce, poleNonce;
    security::SecureMeshCodec gwCodec;
    gwCodec.setNonceStore(&gwNonce);
    TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kAesKeyHex, mesh::kGatewayNodeId));

    // 1. Pre-reboot NVS persistence failure must abort OTA reboot and report failure
    MockOtaNvsStore nvs;
    nvs.failSave = true;
    pole::PoleMeshNode preBootFail(poleId);
    pole::MemoryFlashWriter flashFail;
    preBootFail.otaReceiver().setFlashWriter(&flashFail);
    preBootFail.setNonceStore(&poleNonce);
    preBootFail.setOtaSessionStore(&nvs);
    TEST_ASSERT_TRUE(preBootFail.provisionNewMeshKeyHex(kAesKeyHex, 1));

    // Attach direct Gateway parent so status packet can be queued
    mesh::MeshPacket gwB{};
    gwB.msgType = mesh::MeshMsgType::GATEWAY_BEACON;
    gwB.originId = mesh::kGatewayNodeId; gwB.prevHopId = mesh::kGatewayNodeId; gwB.packetId = 1;
    mesh::GatewayBeaconPayload gbp{1};
    mesh::encodeGatewayBeacon(gbp, gwB.payload, sizeof(gwB.payload), gwB.payloadLen);
    preBootFail.onReceivePacket(gwB, -60, 10.0f, 100);
    mesh::MeshPacket drain;
    while (preBootFail.popTxPacket(drain)) {}

    ota::OtaMetaPlain meta{poleId, 201, 64, 1, ota::kOtaChunkBytes};
    std::memcpy(meta.sha256, fwSha, ota::kSha256Bytes);
    uint8_t sealedMeta[96];
    uint8_t sealedMetaLen = 0;
    TEST_ASSERT_TRUE(ota::sealOtaMeta(gwCodec, meta, mesh::kGatewayNodeId, poleId,
                                      sealedMeta, sizeof(sealedMeta), sealedMetaLen));
    mesh::MeshPacket metaPkt{};
    metaPkt.msgType = mesh::MeshMsgType::OTA_META;
    metaPkt.originId = mesh::kGatewayNodeId; metaPkt.finalDestId = poleId;
    metaPkt.prevHopId = mesh::kGatewayNodeId; metaPkt.nextHopId = poleId;
    metaPkt.packetId = 2; metaPkt.maxHops = mesh::kMaxMeshHops;
    std::memcpy(metaPkt.payload, sealedMeta, sealedMetaLen);
    metaPkt.payloadLen = sealedMetaLen;
    preBootFail.onReceivePacket(metaPkt, -60, 10.0f, 200);
    while (preBootFail.popTxPacket(drain)) {}

    ota::OtaChunkWire cw{201, 0, 64, 0};
    std::memcpy(cw.data, firmware.data(), 64);
    mesh::MeshPacket chunkPkt{};
    chunkPkt.msgType = mesh::MeshMsgType::OTA_CHUNK;
    chunkPkt.originId = mesh::kGatewayNodeId; chunkPkt.finalDestId = poleId;
    chunkPkt.prevHopId = mesh::kGatewayNodeId; chunkPkt.nextHopId = poleId;
    chunkPkt.packetId = 3; chunkPkt.maxHops = mesh::kMaxMeshHops;
    TEST_ASSERT_TRUE(ota::encodeOtaChunk(cw, chunkPkt.payload, sizeof(chunkPkt.payload), chunkPkt.payloadLen));
    preBootFail.onReceivePacket(chunkPkt, -60, 10.0f, 300);

    TEST_ASSERT_FALSE(preBootFail.shouldRebootForOta());
    TEST_ASSERT_TRUE(preBootFail.consumeOtaPersistFailure());
    TEST_ASSERT_EQUAL_UINT32(0, nvs.loadPendingSession());
    bool sawFailStatus = false;
    while (preBootFail.popTxPacket(drain)) {
        if (drain.msgType == mesh::MeshMsgType::OTA_STATUS) {
            ota::OtaStatusPlain st;
            TEST_ASSERT_TRUE(ota::openOtaStatus(gwCodec, drain.payload, drain.payloadLen,
                                                drain.originId, drain.finalDestId, st));
            TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaPoleStatusCode::FAILED_FLASH_WRITE),
                                    st.statusCode);
            sawFailStatus = true;
        }
    }
    TEST_ASSERT_TRUE(sawFailStatus);

    // 2. Successful persistence before reboot -> ota_psess saved and restored across repeated reboots
    nvs.failSave = false;
    pole::PoleMeshNode preBootOk(poleId);
    pole::MemoryFlashWriter flashOk;
    preBootOk.otaReceiver().setFlashWriter(&flashOk);
    preBootOk.setNonceStore(&poleNonce);
    preBootOk.setOtaSessionStore(&nvs);
    TEST_ASSERT_TRUE(preBootOk.setSecurityKeyHex(kAesKeyHex, 1));
    preBootOk.onReceivePacket(gwB, -60, 10.0f, 100);
    while (preBootOk.popTxPacket(drain)) {}
    metaPkt.packetId = 4; chunkPkt.packetId = 5;
    preBootOk.onReceivePacket(metaPkt, -60, 10.0f, 200);
    while (preBootOk.popTxPacket(drain)) {}
    preBootOk.onReceivePacket(chunkPkt, -60, 10.0f, 300);

    TEST_ASSERT_TRUE(preBootOk.shouldRebootForOta());
    TEST_ASSERT_EQUAL_UINT32(201, nvs.loadPendingSession());

    // 3. Reboot #1: No Parent yet -> must NOT mark sent and must preserve ota_psess
    pole::PoleMeshNode boot1(poleId);
    boot1.setNonceStore(&poleNonce);
    boot1.setOtaSessionStore(&nvs);
    TEST_ASSERT_TRUE(boot1.setSecurityKeyHex(kAesKeyHex, 2));
    boot1.setPendingOtaVerifySession(nvs.loadPendingSession());
    TEST_ASSERT_EQUAL_UINT32(201, nvs.loadPendingSession()); // Not cleared at boot

    boot1.tick(1000);
    boot1.tick(6000);
    TEST_ASSERT_FALSE(boot1.hasParent());
    TEST_ASSERT_FALSE(boot1.isOtaVerifyTxAttempted());
    TEST_ASSERT_EQUAL_UINT32(0, boot1.otaVerifyAttemptCount());
    TEST_ASSERT_EQUAL_UINT32(201, nvs.loadPendingSession());

    // 4. Parent appears, but TX queue is saturated -> sendOtaStatus fails cleanly without marking sent
    boot1.onReceivePacket(gwB, -60, 10.0f, 7000);
    // Saturate txQueue_ up to kMaxTxQueueSize via valid ping replies
    for (uint32_t i = 0; i < pole::PoleMeshNode::kMaxTxQueueSize; ++i) {
        mesh::MeshPacket pingPkt{};
        pingPkt.msgType = mesh::MeshMsgType::MESH_PING;
        pingPkt.originId = mesh::kGatewayNodeId; pingPkt.finalDestId = poleId;
        pingPkt.prevHopId = mesh::kGatewayNodeId; pingPkt.nextHopId = poleId;
        pingPkt.packetId = 100 + i; pingPkt.maxHops = mesh::kMaxMeshHops;
        mesh::MeshPingPayload pp{i + 1, 7000};
        TEST_ASSERT_TRUE(mesh::encodeMeshPing(pp, pingPkt.payload, sizeof(pingPkt.payload), pingPkt.payloadLen));
        boot1.onReceivePacket(pingPkt, -60, 10.0f, 7000);
    }
    boot1.tick(7100);
    TEST_ASSERT_FALSE(boot1.isOtaVerifyTxAttempted());
    TEST_ASSERT_EQUAL_UINT32(0, boot1.otaVerifyAttemptCount());
    TEST_ASSERT_EQUAL_UINT32(201, nvs.loadPendingSession());

    // Drain saturated queue -> next tick queues INSTALLED_VERIFIED, and respects controlled retry interval
    while (boot1.popTxPacket(drain)) {}
    boot1.tick(7200);
    TEST_ASSERT_TRUE(boot1.isOtaVerifyTxAttempted());
    TEST_ASSERT_EQUAL_UINT32(1, boot1.otaVerifyAttemptCount());
    while (boot1.popTxPacket(drain)) {}

    // Before retry interval (5000 ms), no flood
    boot1.tick(9000);
    TEST_ASSERT_EQUAL_UINT32(1, boot1.otaVerifyAttemptCount());
    // At retry interval, fresh packet is queued
    boot1.tick(12200);
    TEST_ASSERT_EQUAL_UINT32(2, boot1.otaVerifyAttemptCount());

    // 5. Simulate repeated reboot without Gateway ACK -> ota_psess survives and Pole resumes verification
    pole::PoleMeshNode boot2(poleId);
    boot2.setNonceStore(&poleNonce);
    boot2.setOtaSessionStore(&nvs);
    TEST_ASSERT_TRUE(boot2.setSecurityKeyHex(kAesKeyHex, 3));
    boot2.setPendingOtaVerifySession(nvs.loadPendingSession());
    TEST_ASSERT_EQUAL_UINT32(201, nvs.loadPendingSession());
    boot2.onReceivePacket(gwB, -60, 10.0f, 15000);
    boot2.tick(15000);
    TEST_ASSERT_EQUAL_UINT32(1, boot2.otaVerifyAttemptCount());
    bool sawInstalled = false;
    while (boot2.popTxPacket(drain)) {
        if (drain.msgType == mesh::MeshMsgType::OTA_STATUS) {
            ota::OtaStatusPlain st;
            TEST_ASSERT_TRUE(ota::openOtaStatus(gwCodec, drain.payload, drain.payloadLen,
                                                drain.originId, drain.finalDestId, st));
            TEST_ASSERT_EQUAL_UINT32(201, st.sessionId);
            TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaPoleStatusCode::INSTALLED_VERIFIED),
                                    st.statusCode);
            sawInstalled = true;
        }
    }
    TEST_ASSERT_TRUE(sawInstalled);
}

void test_ota_lost_status_lost_ack_idempotent_multi_pole_and_nvs_clear_failure() {
    const uint64_t p1Id = 0x111100000001ULL;
    const uint64_t p2Id = 0x222200000002ULL;
    const uint64_t p3Id = 0x333300000003ULL;
    const uint64_t p4Id = 0x444400000004ULL;

    PoleRegistry reg;
    std::string err;
    auto regPole = [&](uint64_t id, const std::string& name, uint64_t parent, uint8_t hops) {
        mesh::DiscoveryReportPayload rpt{};
        rpt.poleId = id; rpt.selectedParentId = parent; rpt.hopCount = hops; rpt.parentLinkScore = 90;
        reg.onDiscoveryReport(rpt, 100);
        TEST_ASSERT_TRUE(reg.registerPendingPole(id, name, "St", parent, 10, err));
    };
    regPole(p1Id, "P1", mesh::kGatewayNodeId, 1);
    regPole(p2Id, "P2", p1Id, 2);
    regPole(p3Id, "P3", p2Id, 3);
    regPole(p4Id, "P4", mesh::kGatewayNodeId, 1);

    std::vector<uint64_t> routeP3;
    TEST_ASSERT_TRUE(reg.computeRouteTo(p3Id, routeP3));
    TEST_ASSERT_EQUAL_UINT32(3, static_cast<uint32_t>(routeP3.size()));

    security::MemoryNonceStore p1Nonce, p2Nonce, p3Nonce, gwNonce;
    pole::PoleMeshNode p1(p1Id);
    pole::PoleMeshNode p2(p2Id);
    p1.setNonceStore(&p1Nonce);
    p2.setNonceStore(&p2Nonce);
    TEST_ASSERT_TRUE(p1.provisionNewMeshKeyHex(kAesKeyHex, 1));
    TEST_ASSERT_TRUE(p2.provisionNewMeshKeyHex(kAesKeyHex, 1));
    p1.setPersistedRegState(mesh::RegStateWire::ACTIVE);
    p2.setPersistedRegState(mesh::RegStateWire::ACTIVE);

    // Attach P1 -> GW and P2 -> P1
    mesh::MeshPacket gwB{};
    gwB.msgType = mesh::MeshMsgType::GATEWAY_BEACON;
    gwB.originId = mesh::kGatewayNodeId; gwB.prevHopId = mesh::kGatewayNodeId; gwB.packetId = 1;
    mesh::GatewayBeaconPayload gbp{1};
    mesh::encodeGatewayBeacon(gbp, gwB.payload, sizeof(gwB.payload), gwB.payloadLen);
    p1.onReceivePacket(gwB, -65, 9.0f, 1000);
    p1.tick(1000);
    mesh::MeshPacket tx;
    while (p1.popTxPacket(tx)) {
        if (tx.msgType == mesh::MeshMsgType::POLE_BEACON) p2.onReceivePacket(tx, -66, 8.5f, 1000);
    }
    p2.tick(1000);
    mesh::MeshPacket p2BeaconForP3{};
    while (p2.popTxPacket(tx)) {
        if (tx.msgType == mesh::MeshMsgType::POLE_BEACON) p2BeaconForP3 = tx;
    }

    security::SecureMeshCodec gwCodec;
    gwCodec.setNonceStore(&gwNonce);
    TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kAesKeyHex, mesh::kGatewayNodeId));

    uint8_t dummySha[ota::kSha256Bytes]{0x11};
    ota::OtaCampaignManager campaign;
    ota::OtaPoleJob jP3{p3Id, "P3", true};
    ota::OtaPoleJob jP4{p4Id, "P4", false};
    TEST_ASSERT_TRUE(campaign.startCampaign({jP3, jP4}, 128, 2, dummySha, 2000));
    const uint32_t p3Sess = campaign.jobs()[0].sessionId;
    const uint32_t p4Sess = campaign.jobs()[1].sessionId;

    // Advance P3 job into AWAITING_FINAL_VERIFY (simulating READY_TO_REBOOT received)
    std::string ev;
    TEST_ASSERT_TRUE(campaign.handlePoleStatus(
        {p3Id, p3Sess, static_cast<uint8_t>(ota::OtaPoleStatusCode::READY_TO_REBOOT), 0, 2, 2, 3}, 3000, ev));

    // P3 reboots with persisted ota_psess
    MockOtaNvsStore p3Nvs;
    p3Nvs.storedSession = p3Sess;
    pole::PoleMeshNode p3(p3Id);
    p3.setNonceStore(&p3Nonce);
    p3.setOtaSessionStore(&p3Nvs);
    TEST_ASSERT_TRUE(p3.provisionNewMeshKeyHex(kAesKeyHex, 2));
    p3.restorePersistedState(mesh::RegStateWire::ACTIVE, 5, 1, PoleSchedule{});
    p3.setPendingOtaVerifySession(p3Nvs.loadPendingSession());
    p3.onReceivePacket(p2BeaconForP3, -67, 8.0f, 10000);

    // Helper: pump P3 -> P2 -> P1 -> Gateway (optionally drop at GW), then route GW ACK back
    auto pumpVerifyRound = [&](uint32_t nowMs, bool dropStatusAtGw, bool dropAckBeforeP3, bool& outGwReceived) {
        outGwReceived = false;
        p3.tick(nowMs);
        mesh::MeshPacket pkt;
        while (p3.popTxPacket(pkt)) {
            if (pkt.nextHopId == p2Id) p2.onReceivePacket(pkt, -67, 8.0f, nowMs + 10);
        }
        while (p2.popTxPacket(pkt)) {
            if (pkt.nextHopId == p1Id) p1.onReceivePacket(pkt, -66, 8.5f, nowMs + 20);
        }
        std::vector<mesh::MeshPacket> gwAcks;
        while (p1.popTxPacket(pkt)) {
            if (pkt.nextHopId == mesh::kGatewayNodeId &&
                pkt.msgType == mesh::MeshMsgType::OTA_STATUS && !dropStatusAtGw) {
                ota::OtaStatusPlain st;
                TEST_ASSERT_TRUE(ota::openOtaStatus(gwCodec, pkt.payload, pkt.payloadLen,
                                                    pkt.originId, pkt.finalDestId, st));
                std::string stepEv;
                if (campaign.handlePoleStatus(st, nowMs + 30, stepEv) &&
                    st.statusCode == static_cast<uint8_t>(ota::OtaPoleStatusCode::INSTALLED_VERIFIED)) {
                    outGwReceived = true;
                    gwAcks.push_back(buildGwOtaVerifyAckPacket(gwCodec, routeP3, st.poleId, st.sessionId));
                }
            }
        }
        for (const auto& ackPkt : gwAcks) {
            p1.onReceivePacket(ackPkt, -65, 9.0f, nowMs + 40);
            while (p1.popTxPacket(pkt)) {
                if (pkt.nextHopId == p2Id) p2.onReceivePacket(pkt, -66, 8.5f, nowMs + 50);
            }
            while (p2.popTxPacket(pkt)) {
                if (pkt.nextHopId == p3Id && !dropAckBeforeP3) {
                    p3.onReceivePacket(pkt, -67, 8.0f, nowMs + 60);
                }
            }
        }
    };

    // Attempt 1: INSTALLED_VERIFIED lost before Gateway -> P3 stays pending, campaign still awaiting P3
    bool gwGot = false;
    pumpVerifyRound(10000, true, false, gwGot);
    TEST_ASSERT_FALSE(gwGot);
    TEST_ASSERT_EQUAL_UINT32(p3Sess, p3Nvs.loadPendingSession());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaJobState::AWAITING_FINAL_VERIFY),
                            static_cast<uint8_t>(campaign.jobs()[0].state));

    // Attempt 2: Gateway receives INSTALLED_VERIFIED, marks P3 CONFIRMED_UPDATED & starts P4,
    // BUT Gateway ACK is lost before reaching P3!
    pumpVerifyRound(15000, false, true, gwGot);
    TEST_ASSERT_TRUE(gwGot);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaJobState::CONFIRMED_UPDATED),
                            static_cast<uint8_t>(campaign.jobs()[0].state));
    TEST_ASSERT_NOT_NULL(campaign.currentActiveJob());
    TEST_ASSERT_EQUAL_UINT64(p4Id, campaign.currentActiveJob()->poleId);
    TEST_ASSERT_EQUAL_UINT32(p3Sess, p3Nvs.loadPendingSession()); // Still retained at P3!
    TEST_ASSERT_FALSE(p3.isOtaVerifyConfirmed());

    // Attempt 3: P3 retries INSTALLED_VERIFIED; Gateway handles duplicate idempotently
    // (must NOT skip P4!) and re-sends ACK; simulate NVS clear failure at P3 first!
    p3Nvs.failClear = true;
    pumpVerifyRound(20000, false, false, gwGot);
    TEST_ASSERT_TRUE(gwGot);
    TEST_ASSERT_NOT_NULL(campaign.currentActiveJob());
    TEST_ASSERT_EQUAL_UINT64(p4Id, campaign.currentActiveJob()->poleId);
    TEST_ASSERT_EQUAL_UINT32(p4Sess, campaign.currentActiveJob()->sessionId);
    // P3 recorded confirmation and stopped retry, but NVS clear failed so cleanup stays pending!
    TEST_ASSERT_TRUE(p3.isOtaVerifyConfirmed());
    TEST_ASSERT_TRUE(p3.isOtaNvsCleanupPending());
    TEST_ASSERT_EQUAL_UINT32(1, p3.otaNvsClearFailCount());
    TEST_ASSERT_EQUAL_UINT32(p3Sess, p3.pendingOtaSessionId());
    TEST_ASSERT_EQUAL_UINT32(p3Sess, p3Nvs.loadPendingSession());

    // No further INSTALLED_VERIFIED retries once Gateway ACK was received
    const uint32_t attemptsAtAck = p3.otaVerifyAttemptCount();
    p3.tick(26000);
    TEST_ASSERT_EQUAL_UINT32(attemptsAtAck, p3.otaVerifyAttemptCount());
    TEST_ASSERT_TRUE(p3.isOtaNvsCleanupPending()); // Still failing while failClear == true

    // Simulate Pole reboot before NVS clear succeeded -> still recovers & Gateway ACKs idempotently!
    p3Nvs.failClear = false;
    pole::PoleMeshNode p3AfterFailReboot(p3Id);
    p3AfterFailReboot.setNonceStore(&p3Nonce);
    p3AfterFailReboot.setOtaSessionStore(&p3Nvs);
    TEST_ASSERT_TRUE(p3AfterFailReboot.setSecurityKeyHex(kAesKeyHex, 3));
    p3AfterFailReboot.setPendingOtaVerifySession(p3Nvs.loadPendingSession());
    p3AfterFailReboot.onReceivePacket(p2BeaconForP3, -67, 8.0f, 30000);
    p3AfterFailReboot.tick(30000);

    while (p3AfterFailReboot.popTxPacket(tx)) {
        if (tx.nextHopId == p2Id) p2.onReceivePacket(tx, -67, 8.0f, 30010);
    }
    while (p2.popTxPacket(tx)) {
        if (tx.nextHopId == p1Id) p1.onReceivePacket(tx, -66, 8.5f, 30020);
    }
    while (p1.popTxPacket(tx)) {
        if (tx.nextHopId == mesh::kGatewayNodeId && tx.msgType == mesh::MeshMsgType::OTA_STATUS) {
            ota::OtaStatusPlain st;
            TEST_ASSERT_TRUE(ota::openOtaStatus(gwCodec, tx.payload, tx.payloadLen,
                                                tx.originId, tx.finalDestId, st));
            std::string dupEv;
            TEST_ASSERT_TRUE(campaign.handlePoleStatus(st, 30030, dupEv));
            // Duplicate confirmation must NOT re-emit summary event or skip P4
            TEST_ASSERT_TRUE(dupEv.empty());
            TEST_ASSERT_EQUAL_UINT64(p4Id, campaign.currentActiveJob()->poleId);

            auto ack2 = buildGwOtaVerifyAckPacket(gwCodec, routeP3, st.poleId, st.sessionId);
            p1.onReceivePacket(ack2, -65, 9.0f, 30040);
            mesh::MeshPacket down;
            while (p1.popTxPacket(down)) {
                if (down.nextHopId == p2Id) p2.onReceivePacket(down, -66, 8.5f, 30050);
            }
            while (p2.popTxPacket(down)) {
                if (down.nextHopId == p3Id) p3AfterFailReboot.onReceivePacket(down, -67, 8.0f, 30060);
            }
        }
    }

    TEST_ASSERT_EQUAL_UINT32(0, p3Nvs.loadPendingSession());
    TEST_ASSERT_FALSE(p3AfterFailReboot.hasPendingOtaVerify());
    TEST_ASSERT_FALSE(p3AfterFailReboot.isOtaNvsCleanupPending());
    TEST_ASSERT_TRUE(p3AfterFailReboot.isOtaVerifyConfirmed());
}

void test_ota_verify_ack_rejects_wrong_pole_wrong_session_and_invalid_auth() {
    const uint64_t poleId      = 0x555555555555ULL;
    const uint64_t otherPoleId = 0x666666666666ULL;
    const uint32_t activeSess  = 333;

    MockOtaNvsStore nvs;
    nvs.storedSession = activeSess;

    security::MemoryNonceStore poleNonce, gwNonce, wrongNonce;
    pole::PoleMeshNode pole(poleId);
    pole.setNonceStore(&poleNonce);
    pole.setOtaSessionStore(&nvs);
    TEST_ASSERT_TRUE(pole.provisionNewMeshKeyHex(kAesKeyHex, 2));
    pole.setPendingOtaVerifySession(activeSess);

    security::SecureMeshCodec gwCodec;
    gwCodec.setNonceStore(&gwNonce);
    TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kAesKeyHex, mesh::kGatewayNodeId));

    security::SecureMeshCodec wrongKeyCodec;
    wrongKeyCodec.setNonceStore(&wrongNonce);
    TEST_ASSERT_TRUE(wrongKeyCodec.provisionNewKeyHex("FFEEDDCCBBAA99887766554433221100", mesh::kGatewayNodeId));

    // 1. Wrong Pole ID inside payload (while routed to poleId) -> rejected
    {
        ota::OtaVerifyAckPlain badTarget{otherPoleId, activeSess,
                                         static_cast<uint8_t>(ota::OtaVerifyAckStatus::CONFIRMED)};
        uint8_t sealed[64];
        uint8_t sealedLen = 0;
        TEST_ASSERT_TRUE(ota::sealOtaVerifyAck(gwCodec, badTarget, mesh::kGatewayNodeId, poleId,
                                               sealed, sizeof(sealed), sealedLen));
        mesh::MeshPacket pkt{};
        pkt.msgType = mesh::MeshMsgType::OTA_VERIFY_ACK;
        pkt.originId = mesh::kGatewayNodeId; pkt.finalDestId = poleId;
        pkt.prevHopId = mesh::kGatewayNodeId; pkt.nextHopId = poleId;
        pkt.packetId = 9001; pkt.maxHops = mesh::kMaxMeshHops;
        std::memcpy(pkt.payload, sealed, sealedLen);
        pkt.payloadLen = sealedLen;
        pole.onReceivePacket(pkt, -60, 9.0f, 1000);
        TEST_ASSERT_EQUAL_UINT32(1, pole.securityRejectCount());
        TEST_ASSERT_EQUAL_UINT32(activeSess, nvs.loadPendingSession());
        TEST_ASSERT_TRUE(pole.hasPendingOtaVerify());
    }

    // 2. Wrong OTA Session ID -> rejected
    {
        auto wrongSessPkt = buildGwOtaVerifyAckPacket(gwCodec, {poleId}, poleId, activeSess + 99);
        pole.onReceivePacket(wrongSessPkt, -60, 9.0f, 1100);
        TEST_ASSERT_EQUAL_UINT32(2, pole.securityRejectCount());
        TEST_ASSERT_EQUAL_UINT32(activeSess, nvs.loadPendingSession());
        TEST_ASSERT_TRUE(pole.hasPendingOtaVerify());
    }

    // 3. Invalid authentication (wrong AES key) -> rejected
    {
        auto badKeyPkt = buildGwOtaVerifyAckPacket(wrongKeyCodec, {poleId}, poleId, activeSess);
        pole.onReceivePacket(badKeyPkt, -60, 9.0f, 1200);
        TEST_ASSERT_EQUAL_UINT32(3, pole.securityRejectCount());
        TEST_ASSERT_EQUAL_UINT32(activeSess, nvs.loadPendingSession());
        TEST_ASSERT_TRUE(pole.hasPendingOtaVerify());
    }

    // 4. Tampered ciphertext/tag -> rejected
    {
        auto tampered = buildGwOtaVerifyAckPacket(gwCodec, {poleId}, poleId, activeSess);
        tampered.payload[tampered.payloadLen - 1] ^= 0xFF;
        pole.onReceivePacket(tampered, -60, 9.0f, 1300);
        TEST_ASSERT_EQUAL_UINT32(4, pole.securityRejectCount());
        TEST_ASSERT_EQUAL_UINT32(activeSess, nvs.loadPendingSession());
        TEST_ASSERT_TRUE(pole.hasPendingOtaVerify());
    }

    // 5. Unauthorized non-Gateway sender -> rejected
    {
        security::MemoryNonceStore otherNonce;
        security::SecureMeshCodec otherPoleCodec;
        otherPoleCodec.setNonceStore(&otherNonce);
        TEST_ASSERT_TRUE(otherPoleCodec.provisionNewKeyHex(kAesKeyHex, otherPoleId));

        ota::OtaVerifyAckPlain ack{poleId, activeSess,
                                   static_cast<uint8_t>(ota::OtaVerifyAckStatus::CONFIRMED)};
        uint8_t sealed[64];
        uint8_t sealedLen = 0;
        TEST_ASSERT_TRUE(ota::sealOtaVerifyAck(otherPoleCodec, ack, otherPoleId, poleId,
                                               sealed, sizeof(sealed), sealedLen));
        mesh::MeshPacket spoof{};
        spoof.msgType = mesh::MeshMsgType::OTA_VERIFY_ACK;
        spoof.originId = otherPoleId; spoof.finalDestId = poleId;
        spoof.prevHopId = otherPoleId; spoof.nextHopId = poleId;
        spoof.packetId = 9005; spoof.maxHops = mesh::kMaxMeshHops;
        std::memcpy(spoof.payload, sealed, sealedLen);
        spoof.payloadLen = sealedLen;
        pole.onReceivePacket(spoof, -60, 9.0f, 1400);
        TEST_ASSERT_EQUAL_UINT32(5, pole.securityRejectCount());
        TEST_ASSERT_EQUAL_UINT32(activeSess, nvs.loadPendingSession());
        TEST_ASSERT_TRUE(pole.hasPendingOtaVerify());
    }

    // 6. Invalid ACK status code -> rejected
    {
        auto badStatus = buildGwOtaVerifyAckPacket(gwCodec, {poleId}, poleId, activeSess, 0);
        pole.onReceivePacket(badStatus, -60, 9.0f, 1500);
        TEST_ASSERT_EQUAL_UINT32(6, pole.securityRejectCount());
        TEST_ASSERT_EQUAL_UINT32(activeSess, nvs.loadPendingSession());
        TEST_ASSERT_TRUE(pole.hasPendingOtaVerify());
    }

    // 7. Finally, valid Gateway ACK succeeds and clears NVS
    {
        auto validPkt = buildGwOtaVerifyAckPacket(gwCodec, {poleId}, poleId, activeSess);
        pole.onReceivePacket(validPkt, -60, 9.0f, 1600);
        TEST_ASSERT_EQUAL_UINT32(6, pole.securityRejectCount());
        TEST_ASSERT_EQUAL_UINT32(0, nvs.loadPendingSession());
        TEST_ASSERT_FALSE(pole.hasPendingOtaVerify());
        TEST_ASSERT_TRUE(pole.isOtaVerifyConfirmed());
    }
}

int main(int argc, char** argv) {
    UNITY_BEGIN();
    RUN_TEST(test_sha256_and_esp_chip_header_validation);
    RUN_TEST(test_telegram_ota_menu_auth_and_url_validation);
    RUN_TEST(test_indirect_3hop_pole_ota_missing_chunk_recovery_and_reboot_verify);
    RUN_TEST(test_corrupted_ota_rejected_and_all_pole_campaign_handles_unreachable);
    RUN_TEST(test_ota_nvs_persistence_no_parent_queue_full_and_controlled_retry);
    RUN_TEST(test_ota_lost_status_lost_ack_idempotent_multi_pole_and_nvs_clear_failure);
    RUN_TEST(test_ota_verify_ack_rejects_wrong_pole_wrong_session_and_invalid_auth);
    return UNITY_END();
}
