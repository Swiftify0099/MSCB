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

    pole::PoleMeshNode p1(p1Id);
    pole::PoleMeshNode p2(p2Id);
    pole::PoleMeshNode p3(p3Id);
    pole::MemoryFlashWriter p3Flash;
    p3.otaReceiver().setFlashWriter(&p3Flash);

    p1.setSecurityKeyHex(kAesKeyHex, 1);
    p2.setSecurityKeyHex(kAesKeyHex, 1);
    p3.setSecurityKeyHex(kAesKeyHex, 1);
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
    TEST_ASSERT_TRUE(gwCodec.setKeyHex(kAesKeyHex));
    gwCodec.setNonceState(mesh::kGatewayNodeId, 1);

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

    // P3 recovered missing chunk #3, verified SHA-256, committed flash, and is ready to reboot!
    TEST_ASSERT_TRUE(p3Flash.committed());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(firmware.data(), p3Flash.image().data(), firmware.size());
    TEST_ASSERT_TRUE(p3.shouldRebootForOta());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaJobState::AWAITING_FINAL_VERIFY),
                            static_cast<uint8_t>(job->state));
    // Must NOT mark CONFIRMED_UPDATED before reboot verification!
    TEST_ASSERT_TRUE(campaign.isRunning());

    // 3. Simulate P3 reboot preserving identity, Parent, Schedule, & DesiredRelay, then confirming!
    pole::PoleMeshNode p3Rebooted(p3Id);
    p3Rebooted.setSecurityKeyHex(kAesKeyHex, 2);
    PoleSchedule savedSched{true, 18, 30, 6, 0, 7};
    p3Rebooted.restorePersistedState(mesh::RegStateWire::ACTIVE, 12, 1, savedSched);
    p3Rebooted.setPendingOtaVerifySession(p3.pendingOtaSessionId());

    // Re-attach to P2 & tick -> sends INSTALLED_VERIFIED upstream through P2 -> P1 -> Gateway
    mesh::MeshPacket p2B{};
    p2B.msgType = mesh::MeshMsgType::POLE_BEACON;
    p2B.originId = p2Id; p2B.prevHopId = p2Id; p2B.packetId = 888;
    mesh::PoleBeaconPayload p2bp{p1Id, 2, 85, 1};
    mesh::encodePoleBeacon(p2bp, p2B.payload, sizeof(p2B.payload), p2B.payloadLen);
    p3Rebooted.onReceivePacket(p2B, -67, 8.0f, 10000);
    p3Rebooted.tick(10000);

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
        }
    }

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

int main(int argc, char** argv) {
    UNITY_BEGIN();
    RUN_TEST(test_sha256_and_esp_chip_header_validation);
    RUN_TEST(test_telegram_ota_menu_auth_and_url_validation);
    RUN_TEST(test_indirect_3hop_pole_ota_missing_chunk_recovery_and_reboot_verify);
    RUN_TEST(test_corrupted_ota_rejected_and_all_pole_campaign_handles_unreachable);
    return UNITY_END();
}
