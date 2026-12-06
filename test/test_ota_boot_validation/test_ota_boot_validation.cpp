#include <unity.h>

#include <cstring>
#include <string>
#include <vector>

#include "nonce_manager.h"
#include "ota_boot_validator.h"
#include "ota_protocol.h"
#include "pole_mesh_node.h"
#include "secure_mesh.h"

using namespace mscb;

void setUp() {}
void tearDown() {}

namespace {
constexpr char kAesKeyHex[] = "00112233445566778899AABBCCDDEEFF";
constexpr uint32_t kApp0Addr = 0x010000UL;
constexpr uint32_t kApp1Addr = 0x150000UL;

class MockOtaBootPlatform final : public ota::IOtaBootPlatform {
public:
    ota::OtaRunningPartitionInfo runningInfo{
        true, kApp0Addr, 0x10, "app0", true, "5.0.0-phase5"
    };
    ota::OtaPartitionImageState partitionState = ota::OtaPartitionImageState::VALID;
    uint32_t lastInvalidAddr = 0;
    bool rollbackPossible = true;
    bool failMarkValid = false;
    bool leavePendingAfterMarkValid = false;
    bool failRollback = false;
    int32_t forcedErrCode = -1;

    uint32_t markValidCalls = 0;
    uint32_t rollbackCalls = 0;
    bool rebootTriggered = false;

    bool getRunningPartitionInfo(ota::OtaRunningPartitionInfo& outInfo) const override {
        outInfo = runningInfo;
        return runningInfo.valid;
    }

    ota::OtaPartitionImageState getRunningPartitionState() const override {
        return partitionState;
    }

    uint32_t getLastInvalidPartitionAddress() const override {
        return lastInvalidAddr;
    }

    bool isRollbackPossible() const override {
        return rollbackPossible;
    }

    bool markAppValidCancelRollback(int32_t& outErrCode) override {
        ++markValidCalls;
        if (failMarkValid) {
            outErrCode = forcedErrCode;
            return false;
        }
        if (!leavePendingAfterMarkValid) {
            partitionState = ota::OtaPartitionImageState::VALID;
        }
        outErrCode = 0;
        return !leavePendingAfterMarkValid;
    }

    bool markAppInvalidRollbackAndReboot(int32_t& outErrCode) override {
        ++rollbackCalls;
        if (!rollbackPossible || failRollback) {
            outErrCode = forcedErrCode;
            return false;
        }
        partitionState = ota::OtaPartitionImageState::INVALID;
        lastInvalidAddr = runningInfo.address;
        rebootTriggered = true;
        outErrCode = 0;
        return true;
    }

    // Simulates ESP-IDF bootloader behavior when a reset/power-loss occurs
    // while the active OTA slot is still in PENDING_VERIFY.
    void simulatePowerLossBeforeValidation(uint32_t fallbackAddr, const char* fallbackLabel) {
        if (partitionState == ota::OtaPartitionImageState::PENDING_VERIFY) {
            lastInvalidAddr = runningInfo.address;
            runningInfo.address = fallbackAddr;
            runningInfo.label = fallbackLabel;
            partitionState = ota::OtaPartitionImageState::VALID;
        }
    }
};

class MockBootOtaSessionStore final : public pole::IPoleOtaSessionStore {
public:
    uint32_t pendingSession = 0;
    uint32_t pendingTargetPart = 0;
    uint32_t rolledBackSession = 0;
    bool failSave = false;
    bool failClear = false;
    uint32_t clearCalls = 0;

    bool savePendingSession(uint32_t sessionId) override {
        if (failSave || sessionId == 0) return false;
        pendingSession = sessionId;
        return true;
    }

    uint32_t loadPendingSession() override {
        return pendingSession;
    }

    bool clearPendingSession() override {
        ++clearCalls;
        if (failClear) return false;
        pendingSession = 0;
        return true;
    }

    bool savePendingTargetPartition(uint32_t addr) override {
        if (failSave) return false;
        pendingTargetPart = addr;
        return true;
    }

    uint32_t loadPendingTargetPartition() override {
        return pendingTargetPart;
    }

    bool clearPendingTargetPartition() override {
        if (failClear) return false;
        pendingTargetPart = 0;
        return true;
    }

    bool saveRolledBackSession(uint32_t sessionId) override {
        if (failSave) return false;
        rolledBackSession = sessionId;
        return true;
    }

    uint32_t loadRolledBackSession() override {
        return rolledBackSession;
    }

    bool clearRolledBackSession() override {
        if (failClear) return false;
        rolledBackSession = 0;
        return true;
    }
};

void preRollbackHook(uint32_t sessionId, void* ctx) {
    auto* store = static_cast<MockBootOtaSessionStore*>(ctx);
    if (store && sessionId != 0) {
        store->saveRolledBackSession(sessionId);
        store->clearPendingSession();
        store->clearPendingTargetPartition();
    }
}

ota::OtaLocalHealthChecks makeHealthyChecks() {
    ota::OtaLocalHealthChecks c;
    c.runningPartitionValid = true;
    c.appDescReadable       = true;
    c.sessionMatchesTarget  = true;
    c.nvsAccessible         = true;
    c.identityValid         = true;
    c.configValid           = true;
    c.securityRequired      = true;
    c.meshKeyLoaded         = true;
    c.nonceManagerReady     = true;
    c.radioRequired         = true;
    c.radioInitialized      = true;
    c.storageHealthy        = true;
    c.meshInitialized       = true;
    c.servicesInitialized   = true;
    return c;
}

mesh::MeshPacket makeGwBeacon(uint32_t pktId = 1) {
    mesh::MeshPacket pkt{};
    pkt.msgType   = mesh::MeshMsgType::GATEWAY_BEACON;
    pkt.originId  = mesh::kGatewayNodeId;
    pkt.prevHopId = mesh::kGatewayNodeId;
    pkt.packetId  = pktId;
    mesh::GatewayBeaconPayload bp{1};
    TEST_ASSERT_TRUE(mesh::encodeGatewayBeacon(bp, pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
    return pkt;
}

mesh::MeshPacket makeGwVerifyAck(security::SecureMeshCodec& gwCodec,
                                 uint64_t poleId,
                                 uint32_t sessionId,
                                 uint32_t pktId,
                                 uint8_t ackStatus = static_cast<uint8_t>(ota::OtaVerifyAckStatus::CONFIRMED)) {
    ota::OtaVerifyAckPlain ack{poleId, sessionId, ackStatus};
    uint8_t sealed[64];
    uint8_t sealedLen = 0;
    TEST_ASSERT_TRUE(ota::sealOtaVerifyAck(gwCodec, ack, mesh::kGatewayNodeId, poleId,
                                           sealed, sizeof(sealed), sealedLen));
    mesh::MeshPacket pkt{};
    pkt.msgType     = mesh::MeshMsgType::OTA_VERIFY_ACK;
    pkt.originId    = mesh::kGatewayNodeId;
    pkt.finalDestId = poleId;
    pkt.prevHopId   = mesh::kGatewayNodeId;
    pkt.nextHopId   = poleId;
    pkt.packetId    = pktId;
    pkt.maxHops     = mesh::kMaxMeshHops;
    std::memcpy(pkt.payload, sealed, sealedLen);
    pkt.payloadLen = sealedLen;
    return pkt;
}
} // namespace

// Scenarios 1, 2, 3, 19:
// - Normal boot of already-valid image does NOT repeatedly call mark-valid.
// - Trial boot enters PENDING_VERIFICATION -> LOCAL_HEALTH_RUNNING -> LOCAL_HEALTH_PASSED
//   -> APP_MARKED_VALID -> GW_CONFIRM_PENDING.
// - Repeated boot after marking valid does NOT re-call mark-valid.
void test_normal_boot_trial_boot_and_no_repeated_mark_valid() {
    MockOtaBootPlatform plat;
    plat.partitionState = ota::OtaPartitionImageState::VALID;

    ota::OtaBootValidator val(&plat);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::NORMAL_VALID_BOOT),
                            static_cast<uint8_t>(val.begin(100, 0, 0, 0)));
    TEST_ASSERT_EQUAL_UINT32(0, plat.markValidCalls);
    TEST_ASSERT_EQUAL_UINT32(0, plat.rollbackCalls);
    TEST_ASSERT_TRUE(val.isAppValidForMessaging());
    TEST_ASSERT_FALSE(val.canSendInstalledVerified());

    // Trial boot of new OTA image in app1 (PENDING_VERIFY)
    plat.runningInfo.address = kApp1Addr;
    plat.runningInfo.label   = "app1";
    plat.partitionState      = ota::OtaPartitionImageState::PENDING_VERIFY;

    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::TRIAL_BOOT_FIRST_BOOT),
                            static_cast<uint8_t>(val.begin(1000, 301, kApp1Addr, 0)));
    val.enterPendingVerification();
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::PENDING_VERIFICATION),
                            static_cast<uint8_t>(val.state()));
    TEST_ASSERT_FALSE(val.canSendInstalledVerified());

    // While checks are still in progress before timeout, stays LOCAL_HEALTH_RUNNING and does NOT mark valid
    auto partial = makeHealthyChecks();
    partial.radioInitialized = false;
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::LOCAL_HEALTH_RUNNING),
                            static_cast<uint8_t>(val.evaluate(partial, 1500)));
    TEST_ASSERT_EQUAL_UINT32(0, plat.markValidCalls);
    TEST_ASSERT_FALSE(val.canSendInstalledVerified());

    // All required local checks pass -> marks valid once and moves to GW_CONFIRM_PENDING
    const auto st = val.evaluate(makeHealthyChecks(), 2000);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::GW_CONFIRM_PENDING),
                            static_cast<uint8_t>(st));
    TEST_ASSERT_EQUAL_UINT32(1, plat.markValidCalls);
    TEST_ASSERT_EQUAL_UINT32(0, plat.rollbackCalls);
    TEST_ASSERT_TRUE(val.isAppValidForMessaging());
    TEST_ASSERT_TRUE(val.canSendInstalledVerified());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaPartitionImageState::VALID),
                            static_cast<uint8_t>(plat.partitionState));

    // Repeated boot after marking valid (before Gateway ACK) -> GW_CONFIRM_PENDING, zero new mark-valid calls
    plat.markValidCalls = 0;
    ota::OtaBootValidator valReboot(&plat);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::GW_CONFIRM_PENDING),
                            static_cast<uint8_t>(valReboot.begin(100, 301, kApp1Addr, 0)));
    valReboot.evaluate(makeHealthyChecks(), 200);
    TEST_ASSERT_EQUAL_UINT32(0, plat.markValidCalls);
    TEST_ASSERT_TRUE(valReboot.canSendInstalledVerified());
}

// Scenarios 4, 5, 6, 7, 10:
// Failed NVS, failed config, invalid NonceManager, failed LoRa radio, or failed protocol/security
// must reject the new trial firmware and request rollback without marking valid.
void test_local_health_failures_reject_trial_firmware_and_trigger_rollback() {
    auto assertFailureTriggersRollback = [](const ota::OtaLocalHealthChecks& badChecks, uint32_t sessionId) {
        MockOtaBootPlatform plat;
        plat.runningInfo.address = kApp1Addr;
        plat.runningInfo.label   = "app1";
        plat.partitionState      = ota::OtaPartitionImageState::PENDING_VERIFY;

        MockBootOtaSessionStore store;
        store.pendingSession    = sessionId;
        store.pendingTargetPart = kApp1Addr;

        ota::OtaBootValidator val(&plat);
        val.setPreRollbackCallback(&preRollbackHook, &store);
        val.begin(100, sessionId, kApp1Addr, 0);

        ota::OtaLocalHealthChecks checks = badChecks;
        checks.fatalInitError = true;
        checks.fatalReason    = checks.describeFailure();

        const auto st = val.evaluate(checks, 200);
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::ROLLBACK_REQUESTED),
                                static_cast<uint8_t>(st));
        TEST_ASSERT_EQUAL_UINT32(0, plat.markValidCalls);
        TEST_ASSERT_EQUAL_UINT32(1, plat.rollbackCalls);
        TEST_ASSERT_TRUE(plat.rebootTriggered);
        TEST_ASSERT_FALSE(val.isAppValidForMessaging());
        TEST_ASSERT_FALSE(val.canSendInstalledVerified());
        // Pre-rollback hook cleared ota_psess and recorded ota_rbsess
        TEST_ASSERT_EQUAL_UINT32(0, store.loadPendingSession());
        TEST_ASSERT_EQUAL_UINT32(sessionId, store.loadRolledBackSession());
    };

    // 4. Failed NVS initialization
    {
        auto c = makeHealthyChecks();
        c.nvsAccessible = false;
        assertFailureTriggersRollback(c, 401);
    }
    // 5. Failed configuration validation
    {
        auto c = makeHealthyChecks();
        c.configValid = false;
        assertFailureTriggersRollback(c, 402);
    }
    // 6. Invalid NonceManager state (tested with real NonceManager missing/corrupt state)
    {
        security::MemoryNonceStore badNonceStore;
        badNonceStore.corruptSlot(0);
        badNonceStore.corruptSlot(1);
        security::SecureMeshCodec poleCodec;
        poleCodec.setNonceStore(&badNonceStore);
        TEST_ASSERT_FALSE(poleCodec.activateExistingKeyHex(kAesKeyHex, 0x111122223333ULL));
        TEST_ASSERT_NOT_EQUAL(static_cast<uint8_t>(security::NonceManagerStatus::READY),
                              static_cast<uint8_t>(poleCodec.nonceStatus()));

        auto c = makeHealthyChecks();
        c.meshKeyLoaded     = poleCodec.isKeyConfigured();
        c.nonceManagerReady = (poleCodec.nonceStatus() == security::NonceManagerStatus::READY);
        assertFailureTriggersRollback(c, 403);
    }
    // 7. Failed LoRa radio initialization
    {
        auto c = makeHealthyChecks();
        c.radioInitialized = false;
        assertFailureTriggersRollback(c, 404);
    }
    // 10. Failed protocol / mesh / security initialization
    {
        auto c = makeHealthyChecks();
        c.meshInitialized = false;
        assertFailureTriggersRollback(c, 405);
    }

    // Timeout enforcement if an async check hangs past bounded timeout
    {
        MockOtaBootPlatform plat;
        plat.runningInfo.address = kApp1Addr;
        plat.partitionState      = ota::OtaPartitionImageState::PENDING_VERIFY;
        ota::OtaBootValidator val(&plat, ota::OtaBootValidatorConfig{5000});
        val.begin(1000, 406, kApp1Addr, 0);

        auto c = makeHealthyChecks();
        c.radioInitialized = false; // non-fatal while initializing
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::LOCAL_HEALTH_RUNNING),
                                static_cast<uint8_t>(val.evaluate(c, 3000)));
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::ROLLBACK_REQUESTED),
                                static_cast<uint8_t>(val.evaluate(c, 6000)));
        TEST_ASSERT_EQUAL_UINT32(0, plat.markValidCalls);
        TEST_ASSERT_EQUAL_UINT32(1, plat.rollbackCalls);
    }
}

// Scenarios 8, 9, 13, 14, 15, 16, 17, 18:
// - Missing Parent / missing Gateway does NOT reject locally healthy firmware.
// - No INSTALLED_VERIFIED is sent before local validation passes.
// - Successful local validation preserves ota_psess.
// - Missing/lost Gateway ACK does NOT roll back healthy firmware and retries cleanly.
// - Invalid/mismatched ACK does NOT clear ota_psess; valid authenticated ACK clears ota_psess.
void test_offline_pole_lifecycle_ack_gating_and_retry_without_false_rollback() {
    const uint64_t poleId = 0x555500000001ULL;
    const uint32_t sessionId = 501;

    MockOtaBootPlatform plat;
    plat.runningInfo.address = kApp1Addr;
    plat.runningInfo.label   = "app1";
    plat.partitionState      = ota::OtaPartitionImageState::PENDING_VERIFY;

    MockBootOtaSessionStore otaStore;
    otaStore.pendingSession    = sessionId;
    otaStore.pendingTargetPart = kApp1Addr;

    security::MemoryNonceStore poleNonce, gwNonce, rogueNonce;
    security::SecureMeshCodec gwCodec, rogueCodec;
    gwCodec.setNonceStore(&gwNonce);
    rogueCodec.setNonceStore(&rogueNonce);
    TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kAesKeyHex, mesh::kGatewayNodeId));
    TEST_ASSERT_TRUE(rogueCodec.provisionNewKeyHex("FFEEDDCCBBAA99887766554433221100", mesh::kGatewayNodeId));

    pole::PoleMeshNode poleNode(poleId);
    poleNode.setNonceStore(&poleNonce);
    poleNode.setOtaSessionStore(&otaStore);
    TEST_ASSERT_TRUE(poleNode.provisionNewMeshKeyHex(kAesKeyHex, 2));
    poleNode.setPersistedRegState(mesh::RegStateWire::ACTIVE);
    poleNode.setPendingOtaVerifySession(otaStore.loadPendingSession());

    ota::OtaBootValidator val(&plat);
    val.begin(100, otaStore.loadPendingSession(), otaStore.loadPendingTargetPartition(), 0);
    poleNode.setOtaBootValidator(&val);

    // 13. Attach Parent BEFORE local validation passes -> Pole MUST NOT send INSTALLED_VERIFIED yet!
    poleNode.onReceivePacket(makeGwBeacon(1), -60, 9.0f, 200);
    TEST_ASSERT_TRUE(poleNode.hasParent());
    poleNode.tick(250);
    mesh::MeshPacket tx;
    while (poleNode.popTxPacket(tx)) {
        TEST_ASSERT_NOT_EQUAL(static_cast<uint8_t>(mesh::MeshMsgType::OTA_STATUS),
                              static_cast<uint8_t>(tx.msgType));
    }
    TEST_ASSERT_EQUAL_UINT32(0, poleNode.otaVerifyAttemptCount());

    // 8 & 9. Now detach Parent (no Parent, no Gateway connectivity) and run local health checks ->
    // healthy firmware MUST still pass local checks and be marked valid!
    pole::PoleMeshNode isolatedPole(poleId);
    security::MemoryNonceStore isoNonce;
    isolatedPole.setNonceStore(&isoNonce);
    isolatedPole.setOtaSessionStore(&otaStore);
    TEST_ASSERT_TRUE(isolatedPole.provisionNewMeshKeyHex(kAesKeyHex, 2));

    ota::OtaBootValidator isoVal(&plat);
    isoVal.begin(100, sessionId, kApp1Addr, 0);
    isolatedPole.setOtaBootValidator(&isoVal);
    isolatedPole.setPendingOtaVerifySession(sessionId);
    TEST_ASSERT_FALSE(isolatedPole.hasParent());

    const auto isoState = isoVal.evaluate(makeHealthyChecks(), 500);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::GW_CONFIRM_PENDING),
                            static_cast<uint8_t>(isoState));
    TEST_ASSERT_EQUAL_UINT32(1, plat.markValidCalls);
    TEST_ASSERT_EQUAL_UINT32(0, plat.rollbackCalls);
    // 14. ota_psess preserved after local validation passes
    TEST_ASSERT_EQUAL_UINT32(sessionId, otaStore.loadPendingSession());

    // 15. Missing Gateway ACK over extended uptime does NOT roll back healthy firmware
    isolatedPole.tick(5000);
    isolatedPole.tick(30000);
    isolatedPole.tick(90000);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::GW_CONFIRM_PENDING),
                            static_cast<uint8_t>(isoVal.state()));
    TEST_ASSERT_EQUAL_UINT32(0, plat.rollbackCalls);
    TEST_ASSERT_EQUAL_UINT32(sessionId, otaStore.loadPendingSession());

    // 16. Now Parent appears on isolatedPole -> controlled retry emits INSTALLED_VERIFIED
    isolatedPole.onReceivePacket(makeGwBeacon(2), -60, 9.0f, 95000);
    isolatedPole.tick(95000);
    TEST_ASSERT_EQUAL_UINT32(1, isolatedPole.otaVerifyAttemptCount());
    bool gotStatus = false;
    while (isolatedPole.popTxPacket(tx)) {
        if (tx.msgType == mesh::MeshMsgType::OTA_STATUS) {
            ota::OtaStatusPlain st;
            TEST_ASSERT_TRUE(ota::openOtaStatus(gwCodec, tx.payload, tx.payloadLen,
                                                tx.originId, tx.finalDestId, st));
            TEST_ASSERT_EQUAL_UINT32(sessionId, st.sessionId);
            TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaPoleStatusCode::INSTALLED_VERIFIED),
                                    st.statusCode);
            gotStatus = true;
        }
    }
    TEST_ASSERT_TRUE(gotStatus);

    // Lost ACK -> 5s later retries INSTALLED_VERIFIED
    isolatedPole.tick(100000);
    TEST_ASSERT_EQUAL_UINT32(2, isolatedPole.otaVerifyAttemptCount());
    while (isolatedPole.popTxPacket(tx)) {}

    // 18. Invalid / mismatched ACKs do NOT clear ota_psess
    isolatedPole.onReceivePacket(makeGwVerifyAck(rogueCodec, poleId, sessionId, 10), -60, 9.0f, 100100);
    isolatedPole.onReceivePacket(makeGwVerifyAck(gwCodec, poleId, sessionId + 99, 11), -60, 9.0f, 100200);
    isolatedPole.onReceivePacket(makeGwVerifyAck(gwCodec, poleId + 1, sessionId, 12), -60, 9.0f, 100300);
    TEST_ASSERT_EQUAL_UINT32(sessionId, otaStore.loadPendingSession());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::GW_CONFIRM_PENDING),
                            static_cast<uint8_t>(isoVal.state()));

    // 17. Valid authenticated ACK clears ota_psess and completes GW_CONFIRM_ACKNOWLEDGED
    isolatedPole.onReceivePacket(makeGwVerifyAck(gwCodec, poleId, sessionId, 13), -60, 9.0f, 100400);
    TEST_ASSERT_EQUAL_UINT32(0, otaStore.loadPendingSession());
    TEST_ASSERT_EQUAL_UINT32(0, otaStore.loadPendingTargetPartition());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::GW_CONFIRM_ACKNOWLEDGED),
                            static_cast<uint8_t>(isoVal.state()));
}

// Scenarios 11 & 12:
// - Mark-valid API failure never reports successful installation and never sends INSTALLED_VERIFIED.
// - Rollback API failure never reports successful rollback and enters ROLLBACK_FAILED.
void test_api_failures_for_mark_valid_and_rollback_never_report_success() {
    // 11. markAppValidCancelRollback fails -> must NOT report valid or send INSTALLED_VERIFIED
    {
        MockOtaBootPlatform plat;
        plat.runningInfo.address = kApp1Addr;
        plat.partitionState      = ota::OtaPartitionImageState::PENDING_VERIFY;
        plat.failMarkValid       = true;
        plat.forcedErrCode       = -2;

        ota::OtaBootValidator val(&plat);
        val.begin(100, 601, kApp1Addr, 0);
        const auto st = val.evaluate(makeHealthyChecks(), 200);
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::ROLLBACK_REQUESTED),
                                static_cast<uint8_t>(st));
        TEST_ASSERT_FALSE(val.isAppValidForMessaging());
        TEST_ASSERT_FALSE(val.canSendInstalledVerified());
        TEST_ASSERT_EQUAL_UINT32(1, plat.markValidCalls);
        TEST_ASSERT_EQUAL_UINT32(1, plat.rollbackCalls);
    }

    // 12a. Rollback impossible (no valid passive slot) -> ROLLBACK_FAILED
    {
        MockOtaBootPlatform plat;
        plat.runningInfo.address = kApp1Addr;
        plat.partitionState      = ota::OtaPartitionImageState::PENDING_VERIFY;
        plat.rollbackPossible    = false;

        ota::OtaBootValidator val(&plat);
        val.begin(100, 602, kApp1Addr, 0);
        auto bad = makeHealthyChecks();
        bad.radioInitialized = false;
        bad.fatalInitError   = true;
        const auto st = val.evaluate(bad, 200);
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::ROLLBACK_FAILED),
                                static_cast<uint8_t>(st));
        TEST_ASSERT_FALSE(plat.rebootTriggered);
        TEST_ASSERT_FALSE(val.isAppValidForMessaging());
        TEST_ASSERT_FALSE(val.canSendInstalledVerified());
    }

    // 12b. Rollback API returns error -> ROLLBACK_FAILED
    {
        MockOtaBootPlatform plat;
        plat.runningInfo.address = kApp1Addr;
        plat.partitionState      = ota::OtaPartitionImageState::PENDING_VERIFY;
        plat.rollbackPossible    = true;
        plat.failRollback        = true;
        plat.forcedErrCode       = 0x1505; // ESP_ERR_OTA_ROLLBACK_FAILED

        ota::OtaBootValidator val(&plat);
        val.begin(100, 603, kApp1Addr, 0);
        auto bad = makeHealthyChecks();
        bad.nvsAccessible  = false;
        bad.fatalInitError = true;
        const auto st = val.evaluate(bad, 200);
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::ROLLBACK_FAILED),
                                static_cast<uint8_t>(st));
        TEST_ASSERT_EQUAL_INT32(0x1505, val.lastApiError());
        TEST_ASSERT_FALSE(plat.rebootTriggered);
        TEST_ASSERT_FALSE(val.isAppValidForMessaging());
    }
}

// Scenarios 20 & 21:
// - Power loss / crash during PENDING_VERIFY before validation rolls back to app0.
// - Old image booting again detects target partition mismatch (running=app0 != target=app1),
//   enters ROLLED_BACK_RECOVERY, NEVER sends INSTALLED_VERIFIED, sends ROLLBACK_DETECTED,
//   and Gateway marks the OTA campaign FAILED (never CONFIRMED_UPDATED).
void test_power_loss_and_rollback_boot_never_falsely_confirms_ota() {
    const uint64_t poleId = 0x666600000001ULL;
    const uint32_t sessionId = 701;

    MockOtaBootPlatform plat;
    plat.runningInfo.address = kApp1Addr;
    plat.runningInfo.label   = "app1";
    plat.partitionState      = ota::OtaPartitionImageState::PENDING_VERIFY;

    MockBootOtaSessionStore store;
    store.pendingSession    = sessionId;
    store.pendingTargetPart = kApp1Addr;

    // 21. Trial boot begins on app1, power loss happens BEFORE mark-valid completes!
    ota::OtaBootValidator trialVal(&plat);
    trialVal.begin(100, store.loadPendingSession(), store.loadPendingTargetPartition(), 0);
    TEST_ASSERT_EQUAL_UINT32(0, plat.markValidCalls);

    // Bootloader aborts app1 and falls back to app0!
    plat.simulatePowerLossBeforeValidation(kApp0Addr, "app0");

    // 20. Old image on app0 boots with ota_psess=701 and ota_tpart=app1 still in NVS
    ota::OtaBootValidator recoveryVal(&plat);
    const auto st = recoveryVal.begin(
        100, store.loadPendingSession(), store.loadPendingTargetPartition(), store.loadRolledBackSession());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::ROLLED_BACK_RECOVERY),
                            static_cast<uint8_t>(st));
    TEST_ASSERT_EQUAL_UINT32(sessionId, recoveryVal.rolledBackSessionId());
    TEST_ASSERT_EQUAL_UINT32(0, plat.markValidCalls);
    TEST_ASSERT_FALSE(recoveryVal.canSendInstalledVerified());

    // Pole moves ota_psess -> ota_rbsess and configures PoleMeshNode for rollback report
    store.saveRolledBackSession(recoveryVal.rolledBackSessionId());
    store.clearPendingSession();
    store.clearPendingTargetPartition();

    security::MemoryNonceStore poleNonce, gwNonce;
    security::SecureMeshCodec gwCodec;
    gwCodec.setNonceStore(&gwNonce);
    TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kAesKeyHex, mesh::kGatewayNodeId));

    ota::OtaCampaignManager campaign;
    uint8_t dummySha[ota::kSha256Bytes]{0x22};
    ota::OtaPoleJob jobSpec{poleId, "P6", false};
    TEST_ASSERT_TRUE(campaign.startCampaign({jobSpec}, 128, 2, dummySha, 100));
    // Align campaign session ID with 701 via handlePoleStatus check or use campaign's assigned sessionId:
    // Re-test with campaign's exact sessionId to verify full Gateway campaign FAILED transition:
    const uint32_t campSess = campaign.jobs()[0].sessionId;
    std::string ev;
    TEST_ASSERT_TRUE(campaign.handlePoleStatus(
        {poleId, campSess, static_cast<uint8_t>(ota::OtaPoleStatusCode::READY_TO_REBOOT), 0, 2, 2, 1},
        200, ev));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaJobState::AWAITING_FINAL_VERIFY),
                            static_cast<uint8_t>(campaign.jobs()[0].state));

    pole::PoleMeshNode restoredPole(poleId);
    restoredPole.setNonceStore(&poleNonce);
    restoredPole.setOtaSessionStore(&store);
    TEST_ASSERT_TRUE(restoredPole.provisionNewMeshKeyHex(kAesKeyHex, 3));
    restoredPole.setOtaBootValidator(&recoveryVal);
    restoredPole.setRolledBackOtaSession(campSess);
    restoredPole.onReceivePacket(makeGwBeacon(1), -60, 9.0f, 1000);
    restoredPole.tick(1000);

    bool sawRollbackDetected = false;
    mesh::MeshPacket tx;
    while (restoredPole.popTxPacket(tx)) {
        if (tx.msgType == mesh::MeshMsgType::OTA_STATUS) {
            ota::OtaStatusPlain stPlain;
            TEST_ASSERT_TRUE(ota::openOtaStatus(gwCodec, tx.payload, tx.payloadLen,
                                                tx.originId, tx.finalDestId, stPlain));
            TEST_ASSERT_NOT_EQUAL(static_cast<uint8_t>(ota::OtaPoleStatusCode::INSTALLED_VERIFIED),
                                  stPlain.statusCode);
            TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaPoleStatusCode::ROLLBACK_DETECTED),
                                    stPlain.statusCode);
            TEST_ASSERT_EQUAL_UINT32(campSess, stPlain.sessionId);
            TEST_ASSERT_TRUE(campaign.handlePoleStatus(stPlain, 1100, ev));
            sawRollbackDetected = true;
        }
    }
    TEST_ASSERT_TRUE(sawRollbackDetected);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaJobState::FAILED),
                            static_cast<uint8_t>(campaign.jobs()[0].state));
    TEST_ASSERT_FALSE(campaign.isRunning());
}

// Gateway local-only health validation: must mark valid without Wi-Fi/Internet/Telegram
// and must reject/rollback on corrupted storage/NonceManager.
void test_gateway_local_boot_validation_independent_of_telegram_and_wifi() {
    MockOtaBootPlatform plat;
    plat.runningInfo.address = kApp1Addr;
    plat.runningInfo.label   = "app1";
    plat.partitionState      = ota::OtaPartitionImageState::PENDING_VERIFY;

    ota::OtaBootValidator gwVal(&plat);
    gwVal.begin(100, 1, kApp1Addr, 0);

    // Gateway offline (no Wi-Fi/Telegram), but local NVS, config, NonceManager, LittleFS,
    // and services initialized -> must mark valid!
    ota::OtaLocalHealthChecks gwChecks = makeHealthyChecks();
    gwChecks.radioRequired  = false; // e.g., pin conflict proposal pending
    gwChecks.radioInitialized = false;
    gwChecks.storageHealthy = true;  // LittleFS registry mounted cleanly

    const auto st = gwVal.evaluate(gwChecks, 300);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::GW_CONFIRM_PENDING),
                            static_cast<uint8_t>(st));
    TEST_ASSERT_EQUAL_UINT32(1, plat.markValidCalls);

    // Gateway trial boot with corrupt LittleFS storage -> must reject & rollback
    MockOtaBootPlatform badPlat;
    badPlat.runningInfo.address = kApp1Addr;
    badPlat.partitionState      = ota::OtaPartitionImageState::PENDING_VERIFY;
    ota::OtaBootValidator badGwVal(&badPlat);
    badGwVal.begin(100, 1, kApp1Addr, 0);

    auto badGwChecks = gwChecks;
    badGwChecks.storageHealthy = false;
    badGwChecks.fatalInitError = true;
    const auto badSt = badGwVal.evaluate(badGwChecks, 300);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::ROLLBACK_REQUESTED),
                            static_cast<uint8_t>(badSt));
    TEST_ASSERT_EQUAL_UINT32(0, badPlat.markValidCalls);
    TEST_ASSERT_EQUAL_UINT32(1, badPlat.rollbackCalls);
}

int main(int argc, char** argv) {
    UNITY_BEGIN();
    RUN_TEST(test_normal_boot_trial_boot_and_no_repeated_mark_valid);
    RUN_TEST(test_local_health_failures_reject_trial_firmware_and_trigger_rollback);
    RUN_TEST(test_offline_pole_lifecycle_ack_gating_and_retry_without_false_rollback);
    RUN_TEST(test_api_failures_for_mark_valid_and_rollback_never_report_success);
    RUN_TEST(test_power_loss_and_rollback_boot_never_falsely_confirms_ota);
    RUN_TEST(test_gateway_local_boot_validation_independent_of_telegram_and_wifi);
    return UNITY_END();
}
