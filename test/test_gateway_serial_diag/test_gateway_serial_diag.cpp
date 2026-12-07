#include <unity.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "command_manager.h"
#include "config_store.h"
#include "gateway_app.h"
#include "mesh_protocol.h"
#include "nonce_manager.h"
#include "ota_boot_validator.h"
#include "pole_mesh_node.h"
#include "pole_registry.h"
#include "secure_mesh.h"

using namespace mscb;

void setUp() {}
void tearDown() {}

namespace {

constexpr char kTestAesKeyHex[] = "00112233445566778899AABBCCDDEEFF";

class MockBootPlatform final : public ota::IOtaBootPlatform {
public:
    ota::OtaRunningPartitionInfo running{true, 0x150000UL, 0x11, "app1", true, "5.0.0-phase5"};
    ota::OtaPartitionImageState imgState = ota::OtaPartitionImageState::VALID;
    bool rollbackPossible = false;
    bool failRollback = false;
    uint32_t markValidCalls = 0;
    uint32_t rollbackCalls = 0;

    bool getRunningPartitionInfo(ota::OtaRunningPartitionInfo& outInfo) const override {
        outInfo = running;
        return running.valid;
    }
    ota::OtaPartitionImageState getRunningPartitionState() const override {
        return imgState;
    }
    uint32_t getLastInvalidPartitionAddress() const override {
        return 0;
    }
    bool isRollbackPossible() const override {
        return rollbackPossible;
    }
    bool markAppValidCancelRollback(int32_t& outErrCode) override {
        ++markValidCalls;
        imgState = ota::OtaPartitionImageState::VALID;
        outErrCode = 0;
        return true;
    }
    bool markAppInvalidRollbackAndReboot(int32_t& outErrCode) override {
        ++rollbackCalls;
        if (!rollbackPossible || failRollback) {
            outErrCode = -1;
            return false;
        }
        outErrCode = 0;
        return true;
    }
};

struct ConsoleCapture {
    std::vector<std::string> lines;
    GatewayRuntimeDiagSnapshot diagSnap;
    std::vector<PoleCommandRecord> latestPerPole;
    uint32_t diagCallbackCalls = 0;
    bool simulateShowConfig = true;

    static void onOutput(const std::string& line, void* ctx) {
        static_cast<ConsoleCapture*>(ctx)->lines.push_back(line);
    }

    static void onShowConfigDiag(void* ctx) {
        auto* self = static_cast<ConsoleCapture*>(ctx);
        ++self->diagCallbackCalls;
        if (!self->simulateShowConfig) {
            return;
        }
        self->lines.push_back(formatGatewayConfigLine(self->diagSnap));
        self->lines.push_back(formatGatewayMeshDiagLine(self->diagSnap));
        for (const auto& cmd : self->latestPerPole) {
            self->lines.push_back(formatGatewayCmdLine(cmd.targetPoleId,
                                                       cmd.commandId,
                                                       cmd.seq,
                                                       CommandManager::statusToString(cmd.status),
                                                       cmd.attemptCount,
                                                       cmd.maxAttempts,
                                                       cmd.attemptCount,
                                                       0,
                                                       cmd.status == CommandStatus::TIMEOUT ? 1U : 0U,
                                                       cmd.detail));
        }
    }

    std::string joined() const {
        std::string all;
        for (const auto& l : lines) {
            all += l;
            all += '\n';
        }
        return all;
    }
};

} // namespace

// Tests 1, 2, 3, 4:
// - SHOW_CONFIG parser accepts LF
// - SHOW_CONFIG parser accepts CRLF
// - Empty / whitespace-only lines are ignored
// - Partial commands are not prematurely executed
void test_serial_parser_lf_crlf_empty_and_partial() {
    GatewayConfig cfg;
    cfg.gatewayId = "MSCB-GW-TEST";
    cfg.meshAesKeyHex = kTestAesKeyHex;

    ConsoleCapture cap;
    GatewaySerialConsole console;
    console.setConfig(&cfg);
    console.setOutputCallback(&ConsoleCapture::onOutput, &cap);
    console.setShowConfigDiagCallback(&ConsoleCapture::onShowConfigDiag, &cap);

    // 4. Partial command without terminator must NOT execute
    const char partial1[] = "SHOW_CON";
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(console.pollBytes(partial1, std::strlen(partial1))));
    TEST_ASSERT_EQUAL_UINT32(0, console.commandsProcessed());
    TEST_ASSERT_EQUAL_UINT32(0, console.showConfigCount());
    TEST_ASSERT_EQUAL_UINT32(0, cap.diagCallbackCalls);
    TEST_ASSERT_EQUAL_UINT32(8, static_cast<uint32_t>(console.parser().bufferedLength()));

    // Finish partial command with LF (\n) -> executes once
    const char partial2[] = "FIG\n";
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(console.pollBytes(partial2, std::strlen(partial2))));
    TEST_ASSERT_EQUAL_UINT32(1, console.commandsProcessed());
    TEST_ASSERT_EQUAL_UINT32(1, console.showConfigCount());
    TEST_ASSERT_EQUAL_UINT32(1, cap.diagCallbackCalls);
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(console.parser().bufferedLength()));

    // 3. Empty lines & whitespace-only lines (LF and CRLF) must be ignored
    const char emptyInputs[] = "\n\r\n   \n\t\r\n  \t \r\n";
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(console.pollBytes(emptyInputs, std::strlen(emptyInputs))));
    TEST_ASSERT_EQUAL_UINT32(1, console.commandsProcessed());
    TEST_ASSERT_EQUAL_UINT32(1, console.showConfigCount());

    // 1. Complete SHOW_CONFIG with LF
    const char lfCmd[] = "SHOW_CONFIG\n";
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(console.pollBytes(lfCmd, std::strlen(lfCmd))));
    TEST_ASSERT_EQUAL_UINT32(2, console.showConfigCount());

    // 2. Complete SHOW_CONFIG with CRLF (Both NL & CR)
    const char crlfCmd[] = "  SHOW_CONFIG  \r\n";
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(console.pollBytes(crlfCmd, std::strlen(crlfCmd))));
    TEST_ASSERT_EQUAL_UINT32(3, console.showConfigCount());
    TEST_ASSERT_EQUAL_UINT32(3, cap.diagCallbackCalls);

    const std::string out = cap.joined();
    TEST_ASSERT_TRUE(out.find("[SerialParser] Complete command received: cmd=SHOW_CONFIG") != std::string::npos);
}

// Test 5:
// Serial input buffer remains bounded, discards overflow safely without executing truncated command,
// and recovers cleanly on subsequent valid SHOW_CONFIG.
void test_serial_parser_buffer_bounded_and_overflow_safe() {
    GatewayConfig cfg;
    cfg.gatewayId = "MSCB-GW-OVF";

    ConsoleCapture cap;
    GatewaySerialConsole console;
    console.setConfig(&cfg);
    console.setOutputCallback(&ConsoleCapture::onOutput, &cap);
    console.setShowConfigDiagCallback(&ConsoleCapture::onShowConfigDiag, &cap);

    std::string prefix = "SHOW_CONFIG";
    console.pollBytes(prefix.data(), prefix.size());
    for (size_t i = 0; i < 600; ++i) {
        console.pollChar('A');
        TEST_ASSERT_TRUE(console.parser().bufferedLength() <= SerialLineParser::kMaxLineBytes);
    }
    TEST_ASSERT_TRUE(console.parser().isOverflowed());
    TEST_ASSERT_EQUAL_UINT32(0, console.commandsProcessed());

    // Terminate oversized line -> rejected as LINE_OVERFLOW, never executed as SHOW_CONFIG
    TEST_ASSERT_FALSE(console.pollChar('\n'));
    TEST_ASSERT_EQUAL_UINT32(1, console.overflowCount());
    TEST_ASSERT_EQUAL_UINT32(0, console.commandsProcessed());
    TEST_ASSERT_EQUAL_UINT32(0, console.showConfigCount());
    TEST_ASSERT_FALSE(console.parser().isOverflowed());
    TEST_ASSERT_EQUAL_UINT32(0, static_cast<uint32_t>(console.parser().bufferedLength()));
    TEST_ASSERT_TRUE(cap.joined().find("[SerialParser] ERROR:") != std::string::npos);

    // Subsequent valid command works cleanly
    const char validCmd[] = "SHOW_CONFIG\r\n";
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(console.pollBytes(validCmd, std::strlen(validCmd))));
    TEST_ASSERT_EQUAL_UINT32(1, console.showConfigCount());
}

// Tests 6, 7, 8, 9:
// - SHOW_CONFIG is serviced during LOCAL_HEALTH_FAILED
// - SHOW_CONFIG is serviced during ROLLBACK_FAILED
// - OTA boot validation remains enforced (never marks failed firmware valid)
// - Fatal boot state does not run normal Wi-Fi/Telegram/LoRa/relay-command services
// - Exercises actual executeGatewayLoopIteration loop ordering & Serial parser
void test_gateway_loop_services_show_config_while_halted_in_ota_failure() {
    struct LoopHarness {
        ota::OtaBootValidator validator;
        GatewaySerialConsole console;
        ConsoleCapture cap;
        std::string rxStream;
        std::vector<std::string> callOrder;
        uint32_t normalServiceRuns = 0;
        uint32_t haltLogCount = 0;
        bool forceHealthyChecks = false;
        bool observedLocalHealthFailedDuringRollbackHook = false;
    } h;

    GatewayConfig cfg;
    cfg.gatewayId = "MSCB-GW-OTA";
    cfg.meshAesKeyHex = kTestAesKeyHex;
    h.console.setConfig(&cfg);
    h.console.setOutputCallback(&ConsoleCapture::onOutput, &h.cap);
    h.console.setShowConfigDiagCallback(&ConsoleCapture::onShowConfigDiag, &h.cap);
    h.cap.diagSnap.gatewayId = cfg.gatewayId;
    h.cap.diagSnap.firmwareVersion = "5.0.0-phase5";
    h.cap.diagSnap.configStoreOk = true;
    h.cap.diagSnap.poleRegistryOk = true;
    h.cap.diagSnap.loraState = "INIT_FAILED";
    h.cap.diagSnap.loraDetail = "Radio Init Failed";
    h.cap.diagSnap.loraReady = false;
    h.cap.diagSnap.keyPresent = true;
    h.cap.diagSnap.keyFingerprint = security::computeKeyFingerprintFromHex(kTestAesKeyHex);

    GatewayLoopHooks hooks;
    hooks.ctx = &h;
    hooks.pollSerial = [](void* ctx) {
        auto* self = static_cast<LoopHarness*>(ctx);
        self->callOrder.push_back("pollSerial");
        if (!self->rxStream.empty()) {
            self->console.pollBytes(self->rxStream.data(), self->rxStream.size());
            self->rxStream.clear();
        }
    };
    hooks.evaluateBootValidation = [](void* ctx) {
        auto* self = static_cast<LoopHarness*>(ctx);
        self->callOrder.push_back("evaluateBoot");
        ota::OtaLocalHealthChecks checks;
        checks.runningPartitionValid = true;
        checks.appDescReadable       = true;
        checks.sessionMatchesTarget  = true;
        checks.nvsAccessible         = true;
        checks.identityValid         = true;
        checks.configValid           = true;
        checks.securityRequired      = true;
        checks.meshKeyLoaded         = true;
        checks.nonceManagerReady     = true;
        checks.radioRequired         = true;
        checks.radioInitialized      = self->forceHealthyChecks;
        checks.storageHealthy        = true;
        checks.meshInitialized       = true;
        checks.servicesInitialized   = true;
        if (!checks.allRequiredPassed()) {
            checks.fatalInitError = true;
            checks.fatalReason    = checks.describeFailure();
        }
        self->validator.evaluate(checks, 500);
    };
    hooks.onBootHalted = [](ota::OtaBootState st, const std::string&, void* ctx) {
        auto* self = static_cast<LoopHarness*>(ctx);
        self->callOrder.push_back("onBootHalted");
        if (st == ota::OtaBootState::LOCAL_HEALTH_FAILED ||
            st == ota::OtaBootState::ROLLBACK_FAILED ||
            st == ota::OtaBootState::ROLLBACK_REQUESTED) {
            ++self->haltLogCount;
        }
    };
    hooks.runNormalServices = [](void* ctx) {
        auto* self = static_cast<LoopHarness*>(ctx);
        self->callOrder.push_back("runNormalServices");
        ++self->normalServiceRuns;
    };

    // Case A: Trial boot fails LoRa check -> rollback impossible -> ROLLBACK_FAILED.
    // Loop must STILL service SHOW_CONFIG, keep markValidCalls == 0, and NEVER run normal services.
    {
        MockBootPlatform plat;
        plat.imgState = ota::OtaPartitionImageState::PENDING_VERIFY;
        plat.rollbackPossible = false;
        h.validator.setPlatform(&plat);
        h.validator.begin(100, 1, 0x150000UL, 0);

        h.rxStream = "SHOW_CONFIG\r\n";
        const bool ranNormal = executeGatewayLoopIteration(h.validator, hooks);
        TEST_ASSERT_FALSE(ranNormal);
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::ROLLBACK_FAILED),
                                static_cast<uint8_t>(h.validator.state()));
        TEST_ASSERT_EQUAL_UINT32(0, plat.markValidCalls);
        TEST_ASSERT_FALSE(h.validator.isAppValidForMessaging());
        TEST_ASSERT_EQUAL_UINT32(0, h.normalServiceRuns);
        TEST_ASSERT_EQUAL_UINT32(1, h.console.showConfigCount());
        TEST_ASSERT_EQUAL_UINT32(1, h.haltLogCount);
        TEST_ASSERT_EQUAL_UINT32(3, static_cast<uint32_t>(h.callOrder.size()));
        TEST_ASSERT_EQUAL_STRING("pollSerial", h.callOrder[0].c_str());
        TEST_ASSERT_EQUAL_STRING("evaluateBoot", h.callOrder[1].c_str());
        TEST_ASSERT_EQUAL_STRING("onBootHalted", h.callOrder[2].c_str());

        // Second loop iteration during ROLLBACK_FAILED also services SHOW_CONFIG without running normal services
        h.rxStream = "SHOW_CONFIG\n";
        TEST_ASSERT_FALSE(executeGatewayLoopIteration(h.validator, hooks));
        TEST_ASSERT_EQUAL_UINT32(2, h.console.showConfigCount());
        TEST_ASSERT_EQUAL_UINT32(0, h.normalServiceRuns);
    }

    // Case B: Direct LOCAL_HEALTH_FAILED state (pre-rollback / halted validation state)
    // Verify executeGatewayLoopIteration services SHOW_CONFIG and blocks normal services.
    {
        MockBootPlatform plat;
        plat.imgState = ota::OtaPartitionImageState::PENDING_VERIFY;
        plat.rollbackPossible = true;
        h.validator.setPlatform(&plat);
        struct PreRbCtx {
            LoopHarness* h;
            GatewayLoopHooks* hooks;
        } preCtx{&h, &hooks};
        h.validator.setPreRollbackCallback(
            [](uint32_t, void* ctx) {
                auto* c = static_cast<PreRbCtx*>(ctx);
                // Confirm OTA boot validator detected failure without marking valid
                c->h->observedLocalHealthFailedDuringRollbackHook =
                    !c->h->validator.isLocalValidationComplete() &&
                    (c->h->validator.markValidCallCount() == 0);
            },
            &preCtx);

        ota::OtaLocalHealthChecks badChecks;
        badChecks.fatalInitError = true;
        badChecks.fatalReason = "Simulated fatal local health failure";
        h.validator.begin(100, 2, 0x150000UL, 0);
        h.validator.evaluate(badChecks, 200);
        TEST_ASSERT_TRUE(h.observedLocalHealthFailedDuringRollbackHook);

        // Also test a validator in PENDING_VERIFY whose local health checks are still running (LOCAL_HEALTH_RUNNING)
        // and then fatal-fail with rollback impossible (ROLLBACK_FAILED): in both states,
        // executeGatewayLoopIteration services SHOW_CONFIG and blocks normal services.
        MockBootPlatform pendingPlat;
        pendingPlat.imgState = ota::OtaPartitionImageState::PENDING_VERIFY;
        pendingPlat.rollbackPossible = false;
        ota::OtaBootValidator localFailVal(&pendingPlat);
        localFailVal.begin(100, 2, 0x150000UL, 0);
        ota::OtaLocalHealthChecks incompleteChecks;
        localFailVal.evaluate(incompleteChecks, 200);
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::LOCAL_HEALTH_RUNNING),
                                static_cast<uint8_t>(localFailVal.state()));
        TEST_ASSERT_FALSE(localFailVal.isLocalValidationComplete());

        const uint32_t beforeShow = h.console.showConfigCount();
        h.rxStream = "SHOW_CONFIG\n";
        GatewayLoopHooks haltedHooks = hooks;
        haltedHooks.evaluateBootValidation = nullptr;
        TEST_ASSERT_FALSE(executeGatewayLoopIteration(localFailVal, haltedHooks));
        TEST_ASSERT_EQUAL_UINT32(beforeShow + 1, h.console.showConfigCount());
        TEST_ASSERT_EQUAL_UINT32(0, h.normalServiceRuns);

        localFailVal.evaluate(badChecks, 250);
        TEST_ASSERT_FALSE(localFailVal.isLocalValidationComplete());
        h.rxStream = "SHOW_CONFIG\n";
        TEST_ASSERT_FALSE(executeGatewayLoopIteration(localFailVal, haltedHooks));
        TEST_ASSERT_EQUAL_UINT32(beforeShow + 2, h.console.showConfigCount());
        TEST_ASSERT_EQUAL_UINT32(0, h.normalServiceRuns);

        h.validator.setPreRollbackCallback(nullptr, nullptr);
    }

    // Case C: Explicit check when validator is in LOCAL_HEALTH_FAILED (pre-evaluate / halted state)
    // by driving OtaBootValidator into ROLLBACK_REQUESTED and verifying normal services stay blocked.
    {
        MockBootPlatform plat;
        plat.imgState = ota::OtaPartitionImageState::PENDING_VERIFY;
        plat.rollbackPossible = true;
        ota::OtaBootValidator rbVal(&plat);
        rbVal.begin(100, 3, 0x150000UL, 0);
        ota::OtaLocalHealthChecks badChecks;
        badChecks.fatalInitError = true;
        badChecks.fatalReason = "Radio init failed";
        TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ota::OtaBootState::ROLLBACK_REQUESTED),
                                static_cast<uint8_t>(rbVal.evaluate(badChecks, 200)));
        TEST_ASSERT_EQUAL_UINT32(0, plat.markValidCalls);
        TEST_ASSERT_EQUAL_UINT32(1, plat.rollbackCalls);

        const uint32_t beforeShow = h.console.showConfigCount();
        h.rxStream = "SHOW_CONFIG\r\n";
        GatewayLoopHooks haltedHooks = hooks;
        haltedHooks.evaluateBootValidation = nullptr;
        TEST_ASSERT_FALSE(executeGatewayLoopIteration(rbVal, haltedHooks));
        TEST_ASSERT_EQUAL_UINT32(beforeShow + 1, h.console.showConfigCount());
        TEST_ASSERT_EQUAL_UINT32(0, h.normalServiceRuns);
    }

    // Case D: Normal valid boot runs pollSerial -> evaluateBoot -> runNormalServices!
    {
        MockBootPlatform plat;
        plat.imgState = ota::OtaPartitionImageState::VALID;
        h.validator.setPlatform(&plat);
        h.validator.begin(100, 0, 0, 0);
        h.forceHealthyChecks = true;
        h.callOrder.clear();
        h.rxStream = "SHOW_CONFIG\n";
        TEST_ASSERT_TRUE(executeGatewayLoopIteration(h.validator, hooks));
        TEST_ASSERT_EQUAL_UINT32(1, h.normalServiceRuns);
        TEST_ASSERT_EQUAL_UINT32(3, static_cast<uint32_t>(h.callOrder.size()));
        TEST_ASSERT_EQUAL_STRING("pollSerial", h.callOrder[0].c_str());
        TEST_ASSERT_EQUAL_STRING("evaluateBoot", h.callOrder[1].c_str());
        TEST_ASSERT_EQUAL_STRING("runNormalServices", h.callOrder[2].c_str());
    }
}

// Tests 10, 11, 12:
// - Gateway diagnostic callback works when LoRa is unavailable
// - Gateway diagnostic callback works when Telegram is unavailable
// - Gateway key secrets (Wi-Fi password, Telegram token, AES key, accidental paste) are redacted
void test_gateway_show_config_works_without_lora_or_telegram_and_redacts_secrets() {
    const std::string wifiPass   = "SyntheticTestWifiPass99!";
    const std::string botToken   = "1234567890:AAFakeUnitTestBotTokenDoNotUse00000";
    const std::string aesKeyHex  = "A1B2C3D4E5F60718293A4B5C6D7E8F90";
    const std::string expectedFp = security::computeKeyFingerprintFromHex(aesKeyHex);

    GatewayConfig cfg;
    cfg.gatewayId           = "MSCB-GW-06E";
    cfg.wifiSsid            = "BenchAP";
    cfg.wifiPassword        = wifiPass;
    cfg.telegramBotToken    = botToken;
    cfg.telegramAdminChatId = "9988776655";
    cfg.meshAesKeyHex       = aesKeyHex;

    ConsoleCapture cap;
    cap.diagSnap.gatewayId             = cfg.gatewayId;
    cap.diagSnap.firmwareVersion       = "5.0.0-phase5";
    cap.diagSnap.configStoreOk         = true;
    cap.diagSnap.poleRegistryOk        = true;
    cap.diagSnap.registryActiveCount   = 2;
    cap.diagSnap.registryPendingCount  = 0;
    cap.diagSnap.registryDeletedCount  = 0;
    cap.diagSnap.registryPersistFailCount = 1;
    cap.diagSnap.loraReady             = false;
    cap.diagSnap.loraState             = "PIN_CONFLICT";
    cap.diagSnap.loraDetail            = "GPIO Conflict on ESP32-S3";
    cap.diagSnap.keyPresent            = true;
    cap.diagSnap.keyFingerprint        = expectedFp;
    cap.diagSnap.nonceManagerReady     = true;
    cap.diagSnap.nonceFailureReason    = "NONE";
    cap.diagSnap.secReady              = true;
    cap.diagSnap.otaBootState          = "NORMAL_VALID_BOOT";
    cap.diagSnap.otaImageState         = "VALID";
    cap.diagSnap.otaFailureReason      = "NONE";
    cap.diagSnap.localHealthState      = "DEGRADED";
    cap.diagSnap.telegramServiceOk     = false;
    cap.diagSnap.telegramApiVerified   = false;
    cap.diagSnap.beaconTxCount         = 0;
    cap.diagSnap.discoveryRxCount      = 0;
    cap.diagSnap.discoveryFailCount    = 0;
    cap.diagSnap.newPendingCount       = 0;
    cap.diagSnap.tgNoticeOkCount       = 0;
    cap.diagSnap.tgNoticeFailCount     = 2;
    cap.diagSnap.cmdTxCount            = 3;
    cap.diagSnap.cmdRetryCount         = 2;
    cap.diagSnap.cmdTimeoutCount       = 1;
    cap.diagSnap.ackRxCount            = 0;
    cap.diagSnap.ackAuthFailCount      = 0;
    cap.diagSnap.ackUnmatchedCount     = 0;

    PoleCommandRecord rec;
    rec.commandId    = 7;
    rec.targetPoleId = 0x84C394F57630ULL;
    rec.seq          = 4;
    rec.status       = CommandStatus::TIMEOUT;
    rec.attemptCount = 3;
    rec.maxAttempts  = 3;
    rec.detail       = "Destination ACK not received after 3 attempts";
    cap.latestPerPole.push_back(rec);

    GatewaySerialConsole console;
    console.setConfig(&cfg);
    console.setOutputCallback(&ConsoleCapture::onOutput, &cap);
    console.setShowConfigDiagCallback(&ConsoleCapture::onShowConfigDiag, &cap);

    // Also verify parser diagnostics redact secrets on SET_* and accidental raw secret paste
    const std::string cmds =
        "SET_WIFI BenchAP|" + wifiPass + "\n"
        "SET_TOKEN " + botToken + "\n"
        "SET_MESH_KEY " + aesKeyHex + "\n" +
        aesKeyHex + "\n"
        "SHOW_CONFIG\r\n";
    console.pollBytes(cmds.data(), cmds.size());
    TEST_ASSERT_EQUAL_UINT32(1, cap.diagCallbackCalls);

    const std::string out = cap.joined();
    // Required [GatewayConfig] fields
    TEST_ASSERT_TRUE(out.find("[GatewayConfig]") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("gw_id=MSCB-GW-06E") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("fw=5.0.0-phase5") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("config_store=OK") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("pole_registry=OK") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("lora=PIN_CONFLICT") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("KEY_PRESENT") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("KEY_FINGERPRINT=" + expectedFp) != std::string::npos);
    TEST_ASSERT_TRUE(out.find("NONCE_MANAGER_READY") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("NONCE_FAILURE_REASON=NONE") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("ota_boot_state=NORMAL_VALID_BOOT") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("gw_health=DEGRADED") != std::string::npos);

    // Required [GatewayMeshDiag] fields
    TEST_ASSERT_TRUE(out.find("[GatewayMeshDiag]") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("sec_ready=YES") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("lora_ready=NO") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("beacon_tx=0") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("discovery_rx=0") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("discovery_fail=0") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("new_pending=0") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("reg_persist_fail=1") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("tg_notice_ok=0") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("tg_notice_fail=2") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("cmd_tx=3") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("cmd_retry=2") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("cmd_timeout=1") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("ack_rx=0") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("ack_auth_fail=0") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("ack_unmatched=0") != std::string::npos);

    // Required per-Pole [GatewayCmd] fields
    TEST_ASSERT_TRUE(out.find("[GatewayCmd]") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("pole=84C394F57630") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("cmd=#7") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("seq=4") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("status=Command Timeout") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("attempts=3/3") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("Destination ACK not received after 3 attempts") != std::string::npos);

    // Test 12: Secrets MUST NEVER appear in any output line
    TEST_ASSERT_TRUE(out.find(wifiPass) == std::string::npos);
    TEST_ASSERT_TRUE(out.find(botToken) == std::string::npos);
    TEST_ASSERT_TRUE(out.find(aesKeyHex) == std::string::npos);
    TEST_ASSERT_TRUE(out.find("pass=<configured>") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("tg_token=<configured>") != std::string::npos);
    TEST_ASSERT_TRUE(out.find("mesh_key=<configured>") != std::string::npos);
}

// Tests 13 & 14:
// - Pole identity remains stable across packets/ticks/reboots
// - Two physical Pole IDs (84C394F57630 and 50D3F8F57630) maintain completely independent diagnostic records
void test_pole_identity_stability_and_independent_two_pole_diagnostics() {
    constexpr uint64_t kPoleMacA = 0x84C394F57630ULL;
    constexpr uint64_t kPoleMacB = 0x50D3F8F57630ULL;

    const uint64_t idA = mesh::normalizePoleIdFromMac(kPoleMacA);
    const uint64_t idB = mesh::normalizePoleIdFromMac(kPoleMacB);
    TEST_ASSERT_EQUAL_UINT64(kPoleMacA, idA);
    TEST_ASSERT_EQUAL_UINT64(kPoleMacB, idB);
    TEST_ASSERT_NOT_EQUAL(idA, idB);

    security::MemoryNonceStore gwNonce, nonceA, nonceB;
    security::SecureMeshCodec gwCodec;
    gwCodec.setNonceStore(&gwNonce);
    TEST_ASSERT_TRUE(gwCodec.provisionNewKeyHex(kTestAesKeyHex, mesh::kGatewayNodeId));

    pole::PoleMeshNode poleA(idA);
    pole::PoleMeshNode poleB(idB);
    poleA.setNonceStore(&nonceA);
    poleB.setNonceStore(&nonceB);
    TEST_ASSERT_TRUE(poleA.provisionNewMeshKeyHex(kTestAesKeyHex, 1));
    TEST_ASSERT_TRUE(poleB.provisionNewMeshKeyHex(kTestAesKeyHex, 1));

    TEST_ASSERT_EQUAL_STRING("84C394F57630", poleA.selfIdHex().c_str());
    TEST_ASSERT_EQUAL_STRING("50D3F8F57630", poleB.selfIdHex().c_str());

    // Attach both to Gateway beacon
    mesh::MeshPacket gwB{};
    gwB.msgType = mesh::MeshMsgType::GATEWAY_BEACON;
    gwB.originId = mesh::kGatewayNodeId;
    gwB.finalDestId = mesh::kBroadcastNodeId;
    gwB.prevHopId = mesh::kGatewayNodeId;
    gwB.nextHopId = mesh::kBroadcastNodeId;
    gwB.packetId = 1;
    gwB.maxHops = 1;
    mesh::GatewayBeaconPayload gbp{1};
    mesh::encodeGatewayBeacon(gbp, gwB.payload, sizeof(gwB.payload), gwB.payloadLen);
    poleA.onReceivePacket(gwB, -60, 9.0f, 1000);
    poleB.onReceivePacket(gwB, -64, 8.0f, 1000);
    poleA.tick(1100);
    poleB.tick(1100);

    // Identity stays invariant after network ticks and packet processing
    TEST_ASSERT_EQUAL_STRING("84C394F57630", poleA.selfIdHex().c_str());
    TEST_ASSERT_EQUAL_STRING("50D3F8F57630", poleB.selfIdHex().c_str());

    // Confirm Pole A (ACTIVE_HIGH) vs Pole B (explicit UNCONFIRMED) execute independently
    poleA.relay().setConfig(26, pole::RelayPolarity::ACTIVE_HIGH);
    poleB.relay().setConfig(26, pole::RelayPolarity::UNCONFIRMED);
    TEST_ASSERT_TRUE(poleA.relay().begin());
    TEST_ASSERT_FALSE(poleB.relay().begin()); // Explicit UNCONFIRMED keeps GPIO26 disabled

    PoleRegistry reg;
    mesh::DiscoveryReportPayload rptA{};
    rptA.poleId = idA; rptA.selectedParentId = mesh::kGatewayNodeId; rptA.hopCount = 1; rptA.parentLinkScore = 95;
    mesh::DiscoveryReportPayload rptB{};
    rptB.poleId = idB; rptB.selectedParentId = mesh::kGatewayNodeId; rptB.hopCount = 1; rptB.parentLinkScore = 90;
    reg.onDiscoveryReport(rptA, 1000);
    reg.onDiscoveryReport(rptB, 1000);
    std::string err;
    TEST_ASSERT_TRUE(reg.registerPendingPole(idA, "PoleA", "Zone1", mesh::kGatewayNodeId, 10, err));
    TEST_ASSERT_TRUE(reg.registerPendingPole(idB, "PoleB", "Zone2", mesh::kGatewayNodeId, 10, err));

    CommandManager cmdMgr;
    const auto batch = cmdMgr.enqueueTargets({{idA, "PoleA"}, {idB, "PoleB"}}, 1, CommandScope::ALL, 2000);
    TEST_ASSERT_EQUAL_UINT32(2, static_cast<uint32_t>(batch.queuedCount));

    PoleCommandRecord recA, recB;
    TEST_ASSERT_TRUE(cmdMgr.popNextReadyToSend(recA, 2010));
    TEST_ASSERT_TRUE(cmdMgr.markSent(recA.commandId, 2010, 1, 4000));
    TEST_ASSERT_TRUE(cmdMgr.popNextReadyToSend(recB, 2020));
    TEST_ASSERT_TRUE(cmdMgr.markSent(recB.commandId, 2020, 1, 4000));

    // Deliver command for Pole A ONLY -> Pole B stats remain 0!
    auto buildCmd = [&](const PoleCommandRecord& r, uint32_t pktId) {
        security::RelayCommandPlain plain{r.targetPoleId, r.commandId, r.seq, r.action, 0};
        uint8_t sealed[64];
        uint8_t sealedLen = 0;
        TEST_ASSERT_TRUE(gwCodec.sealRelayCommand(plain, mesh::kGatewayNodeId, r.targetPoleId, sealed, sizeof(sealed), sealedLen));
        mesh::MeshPacket pkt{};
        pkt.msgType = mesh::MeshMsgType::RELAY_CMD;
        pkt.originId = mesh::kGatewayNodeId;
        pkt.finalDestId = r.targetPoleId;
        pkt.prevHopId = mesh::kGatewayNodeId;
        pkt.nextHopId = r.targetPoleId;
        pkt.packetId = pktId;
        pkt.maxHops = mesh::kMaxMeshHops;
        TEST_ASSERT_TRUE(mesh::wrapRouteEnvelope({r.targetPoleId}, sealed, sealedLen, pkt.payload, sizeof(pkt.payload), pkt.payloadLen));
        return pkt;
    };

    poleA.onReceivePacket(buildCmd(recA, 101), -60, 9.0f, 2050);
    TEST_ASSERT_EQUAL_UINT32(1, poleA.relayCmdRxCount());
    TEST_ASSERT_EQUAL_UINT32(1, poleA.relayExecSuccessCount());
    TEST_ASSERT_EQUAL_UINT32(0, poleB.relayCmdRxCount());
    TEST_ASSERT_EQUAL_UINT32(0, poleB.relayExecSuccessCount());

    // Deliver command for Pole B -> UNCONFIRMED fails safely without affecting Pole A
    poleB.onReceivePacket(buildCmd(recB, 102), -64, 8.0f, 2060);
    TEST_ASSERT_EQUAL_UINT32(1, poleB.relayCmdRxCount());
    TEST_ASSERT_EQUAL_UINT32(0, poleB.relayExecSuccessCount());
    TEST_ASSERT_EQUAL_UINT32(1, poleB.relayExecFailCount());
    TEST_ASSERT_EQUAL_UINT32(1, poleA.relayExecSuccessCount());
    TEST_ASSERT_EQUAL_UINT32(0, poleA.relayExecFailCount());

    // Complete ACK for A (CONFIRMED_ON) and ACK for B (FAILED: RELAY_UNCONFIGURED) in CommandManager
    mesh::MeshPacket tx;
    while (poleA.popTxPacket(tx)) {
        if (tx.msgType == mesh::MeshMsgType::RELAY_ACK) {
            security::RelayAckPlain ackA;
            TEST_ASSERT_TRUE(gwCodec.openRelayAck(tx.payload, tx.payloadLen, tx.originId, tx.finalDestId, ackA));
            PoleCommandRecord updA;
            AckMatchOutcome outA;
            TEST_ASSERT_TRUE(cmdMgr.onAckReceived(ackA, 2100, updA, outA));
            TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::CONFIRMED_ON), static_cast<uint8_t>(updA.status));
        }
    }
    while (poleB.popTxPacket(tx)) {
        if (tx.msgType == mesh::MeshMsgType::RELAY_ACK) {
            security::RelayAckPlain ackB;
            TEST_ASSERT_TRUE(gwCodec.openRelayAck(tx.payload, tx.payloadLen, tx.originId, tx.finalDestId, ackB));
            PoleCommandRecord updB;
            AckMatchOutcome outB;
            TEST_ASSERT_TRUE(cmdMgr.onAckReceived(ackB, 2110, updB, outB));
            TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::FAILED), static_cast<uint8_t>(updB.status));
        }
    }

    // Verify CommandManager latest-per-Pole keeps two independent diagnostic records
    const auto latest = cmdMgr.snapshotLatestPerPole();
    TEST_ASSERT_EQUAL_UINT32(2, static_cast<uint32_t>(latest.size()));
    bool sawA = false;
    bool sawB = false;
    for (const auto& r : latest) {
        if (r.targetPoleId == idA) {
            sawA = true;
            TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::CONFIRMED_ON), static_cast<uint8_t>(r.status));
        } else if (r.targetPoleId == idB) {
            sawB = true;
            TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(CommandStatus::FAILED), static_cast<uint8_t>(r.status));
        }
    }
    TEST_ASSERT_TRUE(sawA);
    TEST_ASSERT_TRUE(sawB);
}

void test_wifi_source_diagnostics_and_clear_commands() {
    TEST_ASSERT_EQUAL_STRING("CLEAR_WIFI", classifySerialCommandVerb("CLEAR_WIFI").c_str());
    TEST_ASSERT_EQUAL_STRING("CLEAR_CONFIG", classifySerialCommandVerb("CLEAR_CONFIG").c_str());

    GatewayConfig cfg{};
    cfg.gatewayId = "GW-AABBCCDDEEFF";
    TEST_ASSERT_EQUAL_STRING("UNSET", cfg.wifiCredSource.c_str());
    const std::string unsetLine = formatProvisionConfigLine(cfg);
    TEST_ASSERT_TRUE(unsetLine.find("ssid=<unset>") != std::string::npos);
    TEST_ASSERT_TRUE(unsetLine.find("wifi_source=UNSET") != std::string::npos);

    cfg.wifiSsid = "OfficeNet";
    cfg.wifiPassword = "SuperSecretPassword123";
    cfg.wifiCredSource = "NVS_PERSISTED";
    const std::string nvsLine = formatProvisionConfigLine(cfg);
    TEST_ASSERT_TRUE(nvsLine.find("ssid=OfficeNet") != std::string::npos);
    TEST_ASSERT_TRUE(nvsLine.find("wifi_source=NVS_PERSISTED") != std::string::npos);
    TEST_ASSERT_TRUE(nvsLine.find("SuperSecretPassword123") == std::string::npos);

    ConsoleCapture cap;
    GatewaySerialConsole console;
    console.setConfig(&cfg);
    console.setOutputCallback(&ConsoleCapture::onOutput, &cap);
    console.dispatchLine("CLEAR_WIFI");
    const std::string joined = cap.joined();
    TEST_ASSERT_TRUE(joined.find("cmd=CLEAR_WIFI") != std::string::npos);
    TEST_ASSERT_TRUE(joined.find("CLEAR_WIFI") != std::string::npos);
    TEST_ASSERT_TRUE(joined.find("CLEAR_CONFIG") != std::string::npos);
}

int main(int argc, char** argv) {
    UNITY_BEGIN();
    RUN_TEST(test_serial_parser_lf_crlf_empty_and_partial);
    RUN_TEST(test_serial_parser_buffer_bounded_and_overflow_safe);
    RUN_TEST(test_gateway_loop_services_show_config_while_halted_in_ota_failure);
    RUN_TEST(test_gateway_show_config_works_without_lora_or_telegram_and_redacts_secrets);
    RUN_TEST(test_pole_identity_stability_and_independent_two_pole_diagnostics);
    RUN_TEST(test_wifi_source_diagnostics_and_clear_commands);
    return UNITY_END();
}
