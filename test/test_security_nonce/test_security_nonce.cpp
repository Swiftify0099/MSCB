#include <unity.h>

#include <cstring>
#include <set>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#endif

#include "mesh_protocol.h"
#include "nonce_manager.h"
#include "ota_protocol.h"
#include "secure_mesh.h"

using namespace mscb;

void setUp() {}
void tearDown() {}

namespace {
constexpr char kKey1Hex[] = "00112233445566778899AABBCCDDEEFF";
constexpr char kKey2Hex[] = "FFEEDDCCBBAA99887766554433221100";

uint64_t readU48Le(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 6; ++i) {
        v |= (static_cast<uint64_t>(p[i]) << (8 * i));
    }
    return v;
}

std::string ivToHex(const uint8_t iv[security::kGcmIvBytes]) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(security::kGcmIvBytes * 2);
    for (size_t i = 0; i < security::kGcmIvBytes; ++i) {
        out.push_back(kHex[(iv[i] >> 4) & 0x0F]);
        out.push_back(kHex[iv[i] & 0x0F]);
    }
    return out;
}
} // namespace

void test_sequential_encryptions_and_all_7_message_types_share_central_allocator() {
    security::MemoryNonceStore store;
    security::SecureMeshCodec codec;
    codec.setNonceStore(&store);
    codec.setNonceBlockSize(16);
    TEST_ASSERT_TRUE(codec.provisionNewKeyHex(kKey1Hex, mesh::kGatewayNodeId));

    std::set<std::string> seenIvs;
    uint8_t buf[128];
    uint8_t len = 0;
    const uint64_t poleId = 0x112233445566ULL;

    auto recordAndCheck = [&](uint64_t expectedCtr) {
        TEST_ASSERT_EQUAL_UINT64(mesh::kGatewayNodeId, readU48Le(buf));
        TEST_ASSERT_EQUAL_UINT64(expectedCtr, readU48Le(buf + 6));
        const std::string hex = ivToHex(buf);
        TEST_ASSERT_TRUE(seenIvs.insert(hex).second);
    };

    // 1. RELAY_CMD -> counter 1
    TEST_ASSERT_TRUE(codec.sealRelayCommand({poleId, 1, 1, 1, 0}, mesh::kGatewayNodeId, poleId, buf, sizeof(buf), len));
    recordAndCheck(1);

    // 2. RELAY_ACK (with Gateway as sender for allocator monotonicity check) -> counter 2
    TEST_ASSERT_TRUE(codec.sealRelayAck({mesh::kGatewayNodeId, 1, 1, 0, 1, 1, 0}, mesh::kGatewayNodeId, poleId, buf, sizeof(buf), len));
    recordAndCheck(2);

    // 3. SCHEDULE_SET -> counter 3
    TEST_ASSERT_TRUE(codec.sealScheduleSet({poleId, 1, 1, 18, 0, 6, 0}, mesh::kGatewayNodeId, poleId, buf, sizeof(buf), len));
    recordAndCheck(3);

    // 4. SCHEDULE_ACK -> counter 4
    TEST_ASSERT_TRUE(codec.sealScheduleAck({mesh::kGatewayNodeId, 1, 0, 1, 18, 0, 6, 0}, mesh::kGatewayNodeId, poleId, buf, sizeof(buf), len));
    recordAndCheck(4);

    // 5. OTA_META -> counter 5
    TEST_ASSERT_TRUE(ota::sealOtaMeta(codec, {poleId, 100, 128, 2, 64, {0}}, mesh::kGatewayNodeId, poleId, buf, sizeof(buf), len));
    recordAndCheck(5);

    // 6. OTA_STATUS -> counter 6
    TEST_ASSERT_TRUE(ota::sealOtaStatus(codec, {mesh::kGatewayNodeId, 100, 4, 0, 2, 2, 1}, mesh::kGatewayNodeId, poleId, buf, sizeof(buf), len));
    recordAndCheck(6);

    // 7. OTA_VERIFY_ACK -> counter 7
    TEST_ASSERT_TRUE(ota::sealOtaVerifyAck(codec, {poleId, 100, 1}, mesh::kGatewayNodeId, poleId, buf, sizeof(buf), len));
    recordAndCheck(7);

    // Untrusted/mismatched originId must be rejected on every seal*() path
    TEST_ASSERT_FALSE(codec.sealRelayCommand({poleId, 2, 2, 1, 0}, poleId, poleId, buf, sizeof(buf), len));
    TEST_ASSERT_FALSE(ota::sealOtaMeta(codec, {poleId, 100, 128, 2, 64, {0}}, poleId, poleId, buf, sizeof(buf), len));
    TEST_ASSERT_FALSE(ota::sealOtaStatus(codec, {poleId, 100, 4, 0, 2, 2, 1}, poleId, mesh::kGatewayNodeId, buf, sizeof(buf), len));
    TEST_ASSERT_FALSE(ota::sealOtaVerifyAck(codec, {poleId, 100, 1}, poleId, poleId, buf, sizeof(buf), len));
}

void test_shared_key_sender_identities_48bit_never_collide() {
    // Include Gateway (1), a Pole whose lower 32 bits == 1 (0xCAFE00000001),
    // and two Poles sharing identical lower 32 bits (0xAAAA11223344 vs 0xBBBB11223344).
    const uint64_t ids[] = {
        mesh::kGatewayNodeId,
        0xCAFE00000001ULL,
        0xAAAA11223344ULL,
        0xBBBB11223344ULL
    };

    std::set<std::string> allIvs;
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
        security::MemoryNonceStore store;
        security::SecureMeshCodec codec;
        codec.setNonceStore(&store);
        TEST_ASSERT_TRUE(codec.provisionNewKeyHex(kKey1Hex, ids[i]));

        for (int n = 0; n < 5; ++n) {
            uint8_t sealed[64];
            uint8_t len = 0;
            TEST_ASSERT_TRUE(codec.sealRelayCommand({0x9999ULL, static_cast<uint32_t>(n + 1), static_cast<uint32_t>(n + 1), 1, 0},
                                                    ids[i], 0x9999ULL, sealed, sizeof(sealed), len));
            TEST_ASSERT_EQUAL_UINT64(ids[i], readU48Le(sealed));
            TEST_ASSERT_EQUAL_UINT64(static_cast<uint64_t>(n + 1), readU48Le(sealed + 6));
            TEST_ASSERT_TRUE(allIvs.insert(ivToHex(sealed)).second);
        }
    }
    TEST_ASSERT_EQUAL_UINT32(20, static_cast<uint32_t>(allIvs.size()));
}

void test_reboot_and_power_loss_block_reservation_never_reuses_nonces() {
    security::MemoryNonceStore store;
    const uint64_t poleId = 0x123456789ABCULL;
    std::set<std::string> seenIvs;

    // Boot 1: reserve [1..64], consume 1..5, then reboot
    {
        security::SecureMeshCodec c;
        c.setNonceStore(&store);
        c.setNonceBlockSize(64);
        TEST_ASSERT_TRUE(c.provisionNewKeyHex(kKey1Hex, poleId));
        for (int i = 0; i < 5; ++i) {
            uint8_t sealed[64];
            uint8_t len = 0;
            TEST_ASSERT_TRUE(c.sealRelayAck({poleId, 1, 1, 0, 1, 1, 1}, poleId, mesh::kGatewayNodeId, sealed, sizeof(sealed), len));
            TEST_ASSERT_EQUAL_UINT64(static_cast<uint64_t>(i + 1), readU48Le(sealed + 6));
            TEST_ASSERT_TRUE(seenIvs.insert(ivToHex(sealed)).second);
        }
    }

    // Boot 2: power loss immediately after reservation [65..128] (0 encryptions issued)
    {
        security::SecureMeshCodec c;
        c.setNonceStore(&store);
        c.setNonceBlockSize(64);
        TEST_ASSERT_TRUE(c.activateExistingKeyHex(kKey1Hex, poleId));
        TEST_ASSERT_EQUAL_UINT64(65, c.nonceManager().nextCounter());
        TEST_ASSERT_EQUAL_UINT64(128, c.nonceManager().reservedHighWater());
    }

    // Boot 3: must reserve [129..192], consume 129..135, then power loss
    {
        security::SecureMeshCodec c;
        c.setNonceStore(&store);
        c.setNonceBlockSize(64);
        TEST_ASSERT_TRUE(c.activateExistingKeyHex(kKey1Hex, poleId));
        TEST_ASSERT_EQUAL_UINT64(129, c.nonceManager().nextCounter());
        for (int i = 0; i < 7; ++i) {
            uint8_t sealed[64];
            uint8_t len = 0;
            TEST_ASSERT_TRUE(ota::sealOtaStatus(c, {poleId, 100, 4, 0, 2, 2, 1},
                                                poleId, mesh::kGatewayNodeId, sealed, sizeof(sealed), len));
            TEST_ASSERT_EQUAL_UINT64(static_cast<uint64_t>(129 + i), readU48Le(sealed + 6));
            TEST_ASSERT_TRUE(seenIvs.insert(ivToHex(sealed)).second);
        }
    }

    // Boot 4: must reserve [193..256]
    {
        security::SecureMeshCodec c;
        c.setNonceStore(&store);
        c.setNonceBlockSize(64);
        TEST_ASSERT_TRUE(c.activateExistingKeyHex(kKey1Hex, poleId));
        uint8_t sealed[64];
        uint8_t len = 0;
        TEST_ASSERT_TRUE(c.sealScheduleAck({poleId, 1, 0, 1, 18, 0, 6, 0},
                                           poleId, mesh::kGatewayNodeId, sealed, sizeof(sealed), len));
        TEST_ASSERT_EQUAL_UINT64(193, readU48Le(sealed + 6));
        TEST_ASSERT_TRUE(seenIvs.insert(ivToHex(sealed)).second);
    }
}

void test_nvs_write_failure_and_readback_mismatch_fail_closed() {
    security::MemoryNonceStore store;
    security::SecureMeshCodec codec;
    codec.setNonceStore(&store);
    codec.setNonceBlockSize(4);
    TEST_ASSERT_TRUE(codec.provisionNewKeyHex(kKey1Hex, mesh::kGatewayNodeId));

    // Exhaust first block [1..4]
    uint8_t sealed[64];
    uint8_t len = 0;
    for (int i = 1; i <= 4; ++i) {
        TEST_ASSERT_TRUE(codec.sealRelayCommand({0x22ULL, 1, static_cast<uint32_t>(i), 1, 0},
                                                mesh::kGatewayNodeId, 0x22ULL, sealed, sizeof(sealed), len));
    }

    // 1. NVS write failure when reserving block [5..8] -> must NOT issue counter 5
    store.failWrite = true;
    TEST_ASSERT_FALSE(codec.sealRelayCommand({0x22ULL, 2, 5, 1, 0},
                                             mesh::kGatewayNodeId, 0x22ULL, sealed, sizeof(sealed), len));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::NonceManagerStatus::WRITE_FAILED),
                            static_cast<uint8_t>(codec.nonceStatus()));
    TEST_ASSERT_FALSE(codec.isKeyConfigured());

    // Recover write capability, reserve [5..8] via reboot, then inject readback mismatch on [9..12]
    store.failWrite = false;
    TEST_ASSERT_TRUE(codec.activateExistingKeyHex(kKey1Hex, mesh::kGatewayNodeId));
    for (int i = 5; i <= 8; ++i) {
        TEST_ASSERT_TRUE(codec.sealRelayCommand({0x22ULL, 3, static_cast<uint32_t>(i), 1, 0},
                                                mesh::kGatewayNodeId, 0x22ULL, sealed, sizeof(sealed), len));
    }
    store.corruptReadback = true;
    TEST_ASSERT_FALSE(codec.sealRelayCommand({0x22ULL, 4, 9, 1, 0},
                                             mesh::kGatewayNodeId, 0x22ULL, sealed, sizeof(sealed), len));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::NonceManagerStatus::READBACK_MISMATCH),
                            static_cast<uint8_t>(codec.nonceStatus()));
    TEST_ASSERT_FALSE(codec.isKeyConfigured());
}

void test_corrupt_missing_key_mismatch_and_rotation_recovery() {
    security::MemoryNonceStore store;
    const uint64_t gw = mesh::kGatewayNodeId;

    // 1. Missing counter state with existing key -> MUST NOT reset to 0/1
    {
        security::SecureMeshCodec codec;
        codec.setNonceStore(&store);
        TEST_ASSERT_FALSE(codec.activateExistingKeyHex(kKey1Hex, gw));
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::NonceManagerStatus::MISSING_STATE_FOR_EXISTING_KEY),
                                static_cast<uint8_t>(codec.nonceStatus()));
        TEST_ASSERT_FALSE(codec.isKeyConfigured());
        // Re-provisioning the SAME key when state is missing must ALSO fail closed
        TEST_ASSERT_FALSE(codec.provisionNewKeyHex(kKey1Hex, gw, kKey1Hex));
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::NonceManagerStatus::SAME_KEY_REPROVISION_BLOCKED),
                                static_cast<uint8_t>(codec.nonceStatus()));
    }

    // 2. Initial valid provisioning of K1 -> encrypt 3 messages
    {
        security::SecureMeshCodec codec;
        codec.setNonceStore(&store);
        codec.setNonceBlockSize(16);
        TEST_ASSERT_TRUE(codec.provisionNewKeyHex(kKey1Hex, gw));
        uint8_t sealed[64];
        uint8_t len = 0;
        for (int i = 0; i < 3; ++i) {
            TEST_ASSERT_TRUE(codec.sealRelayCommand({0x22ULL, 1, 1, 1, 0}, gw, 0x22ULL, sealed, sizeof(sealed), len));
        }
    }

    // 3. Key identity mismatch (activate K2 against K1's stored digest) -> rejected
    {
        security::SecureMeshCodec codec;
        codec.setNonceStore(&store);
        TEST_ASSERT_FALSE(codec.activateExistingKeyHex(kKey2Hex, gw));
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::NonceManagerStatus::KEY_IDENTITY_MISMATCH),
                                static_cast<uint8_t>(codec.nonceStatus()));
    }

    // 4. Re-provisioning SAME key K1 while K1 state is healthy does NOT reset counter (advances above 16)
    {
        security::SecureMeshCodec codec;
        codec.setNonceStore(&store);
        codec.setNonceBlockSize(16);
        TEST_ASSERT_TRUE(codec.provisionNewKeyHex(kKey1Hex, gw, kKey1Hex));
        TEST_ASSERT_EQUAL_UINT64(17, codec.nonceManager().nextCounter());
    }

    // 5. Corrupted persistent counter state -> fails closed
    store.corruptSlot(1);
    {
        security::SecureMeshCodec codec;
        codec.setNonceStore(&store);
        TEST_ASSERT_FALSE(codec.activateExistingKeyHex(kKey1Hex, gw));
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::NonceManagerStatus::CORRUPT_STATE),
                                static_cast<uint8_t>(codec.nonceStatus()));
        TEST_ASSERT_FALSE(codec.isKeyConfigured());
    }

    // 6. Legitimate new-key rotation (K2 != K1) establishes a clean new nonce namespace starting at 1
    {
        security::SecureMeshCodec codec;
        codec.setNonceStore(&store);
        codec.setNonceBlockSize(16);
        TEST_ASSERT_TRUE(codec.provisionNewKeyHex(kKey2Hex, gw, kKey1Hex));
        TEST_ASSERT_TRUE(codec.isKeyConfigured());
        TEST_ASSERT_EQUAL_UINT64(1, codec.nonceManager().nextCounter());

        uint8_t sealed[64];
        uint8_t len = 0;
        TEST_ASSERT_TRUE(codec.sealRelayCommand({0x22ULL, 1, 1, 1, 0}, gw, 0x22ULL, sealed, sizeof(sealed), len));
        TEST_ASSERT_EQUAL_UINT64(1, readU48Le(sealed + 6));
    }

    // Subsequent reboot with K2 cleanly continues above 16
    {
        security::SecureMeshCodec codec;
        codec.setNonceStore(&store);
        codec.setNonceBlockSize(16);
        TEST_ASSERT_TRUE(codec.activateExistingKeyHex(kKey2Hex, gw));
        TEST_ASSERT_EQUAL_UINT64(17, codec.nonceManager().nextCounter());
    }
}

void test_counter_overflow_and_invalid_sender_fail_closed() {
    security::MemoryNonceStore store;
    const uint64_t gw = mesh::kGatewayNodeId;

    // Invalid sender IDs (0 and > 48-bit) rejected
    {
        security::SecureMeshCodec codec;
        codec.setNonceStore(&store);
        TEST_ASSERT_FALSE(codec.provisionNewKeyHex(kKey1Hex, 0));
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::NonceManagerStatus::INVALID_SENDER_ID),
                                static_cast<uint8_t>(codec.nonceStatus()));
        TEST_ASSERT_FALSE(codec.provisionNewKeyHex(kKey1Hex, 0x0001000000000000ULL));
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::NonceManagerStatus::INVALID_SENDER_ID),
                                static_cast<uint8_t>(codec.nonceStatus()));
    }

    // Seed slot near 48-bit ceiling (kMaxNonceCounter - 2)
    uint8_t key[16];
    TEST_ASSERT_TRUE(security::parseHexKey128(kKey1Hex, key));
    security::NonceSlotRecord nearMax{};
    nearMax.senderId = gw;
    security::computeMeshKeyDigest(key, nearMax.keyDigest);
    nearMax.generation = 1;
    nearMax.highWaterCounter = security::kMaxNonceCounter - 2;
    uint8_t wire[security::kNonceRecordBytes];
    TEST_ASSERT_TRUE(security::serializeNonceRecord(nearMax, wire));
    TEST_ASSERT_TRUE(store.writeAndVerifySlot(0, wire, sizeof(wire)));

    security::SecureMeshCodec codec;
    codec.setNonceStore(&store);
    codec.setNonceBlockSize(64);
    TEST_ASSERT_TRUE(codec.activateExistingKeyHex(kKey1Hex, gw));
    TEST_ASSERT_EQUAL_UINT64(security::kMaxNonceCounter - 1, codec.nonceManager().nextCounter());
    TEST_ASSERT_EQUAL_UINT64(security::kMaxNonceCounter, codec.nonceManager().reservedHighWater());

    uint8_t sealed[64];
    uint8_t len = 0;
    TEST_ASSERT_TRUE(codec.sealRelayCommand({0x22ULL, 1, 1, 1, 0}, gw, 0x22ULL, sealed, sizeof(sealed), len));
    TEST_ASSERT_EQUAL_UINT64(security::kMaxNonceCounter - 1, readU48Le(sealed + 6));
    TEST_ASSERT_TRUE(codec.sealRelayCommand({0x22ULL, 2, 2, 1, 0}, gw, 0x22ULL, sealed, sizeof(sealed), len));
    TEST_ASSERT_EQUAL_UINT64(security::kMaxNonceCounter, readU48Le(sealed + 6));

    // Next encryption MUST fail closed with COUNTER_EXHAUSTED
    TEST_ASSERT_FALSE(codec.sealRelayCommand({0x22ULL, 3, 3, 1, 0}, gw, 0x22ULL, sealed, sizeof(sealed), len));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(security::NonceManagerStatus::COUNTER_EXHAUSTED),
                            static_cast<uint8_t>(codec.nonceStatus()));
    TEST_ASSERT_FALSE(codec.isKeyConfigured());
}

struct WorkerArgs {
    security::SecureMeshCodec* codec;
    int iterations;
    bool allOk;
    std::vector<std::string> ivs;
};

#if defined(_WIN32)
DWORD WINAPI nonceWorker(LPVOID param) {
#else
void* nonceWorker(void* param) {
#endif
    auto* args = static_cast<WorkerArgs*>(param);
    args->allOk = true;
    args->ivs.reserve(args->iterations);
    for (int i = 0; i < args->iterations; ++i) {
        uint8_t iv[security::kGcmIvBytes]{};
        if (!args->codec->allocateNonce(mesh::kGatewayNodeId, iv)) {
            args->allOk = false;
            break;
        }
        args->ivs.push_back(ivToHex(iv));
    }
#if defined(_WIN32)
    return 0;
#else
    return nullptr;
#endif
}

void test_concurrent_allocation_produces_zero_duplicate_nonces() {
    security::MemoryNonceStore store;
    security::SecureMeshCodec codec;
    codec.setNonceStore(&store);
    codec.setNonceBlockSize(8); // Force frequent block reservations under contention
    TEST_ASSERT_TRUE(codec.provisionNewKeyHex(kKey1Hex, mesh::kGatewayNodeId));

    constexpr int kThreads = 4;
    constexpr int kPerThread = 250;
    WorkerArgs args[kThreads];
    for (int i = 0; i < kThreads; ++i) {
        args[i].codec = &codec;
        args[i].iterations = kPerThread;
    }

#if defined(_WIN32)
    HANDLE threads[kThreads]{};
    for (int i = 0; i < kThreads; ++i) {
        threads[i] = CreateThread(nullptr, 0, nonceWorker, &args[i], 0, nullptr);
        TEST_ASSERT_NOT_NULL(threads[i]);
    }
    WaitForMultipleObjects(kThreads, threads, TRUE, INFINITE);
    for (int i = 0; i < kThreads; ++i) {
        CloseHandle(threads[i]);
    }
#else
    pthread_t threads[kThreads]{};
    for (int i = 0; i < kThreads; ++i) {
        TEST_ASSERT_EQUAL_INT(0, pthread_create(&threads[i], nullptr, nonceWorker, &args[i]));
    }
    for (int i = 0; i < kThreads; ++i) {
        pthread_join(threads[i], nullptr);
    }
#endif

    std::set<std::string> uniqueIvs;
    for (int i = 0; i < kThreads; ++i) {
        TEST_ASSERT_TRUE(args[i].allOk);
        TEST_ASSERT_EQUAL_UINT32(kPerThread, static_cast<uint32_t>(args[i].ivs.size()));
        for (const auto& iv : args[i].ivs) {
            TEST_ASSERT_TRUE(uniqueIvs.insert(iv).second);
        }
    }
    TEST_ASSERT_EQUAL_UINT32(kThreads * kPerThread, static_cast<uint32_t>(uniqueIvs.size()));
}

int main(int argc, char** argv) {
    UNITY_BEGIN();
    RUN_TEST(test_sequential_encryptions_and_all_7_message_types_share_central_allocator);
    RUN_TEST(test_shared_key_sender_identities_48bit_never_collide);
    RUN_TEST(test_reboot_and_power_loss_block_reservation_never_reuses_nonces);
    RUN_TEST(test_nvs_write_failure_and_readback_mismatch_fail_closed);
    RUN_TEST(test_corrupt_missing_key_mismatch_and_rotation_recovery);
    RUN_TEST(test_counter_overflow_and_invalid_sender_fail_closed);
    RUN_TEST(test_concurrent_allocation_produces_zero_duplicate_nonces);
    return UNITY_END();
}
