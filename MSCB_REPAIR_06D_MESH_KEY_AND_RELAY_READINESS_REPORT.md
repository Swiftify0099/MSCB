# MSCB — REPAIR 06D: Mesh Key Provisioning, Authenticated Command Diagnostics & GPIO26 Relay Readiness Report

## 1. Current Commit Reviewed

- **Repository:** `Swiftify0099/MSCB`
- **Branch / Base Commit:** `main` at `2c86725317da7cf73908e8f85da5b974e87aa60f`
- **Repair Scope:** Deep audit and targeted source repairs in local working tree only (zero Git commits, zero history rewrites, zero pushes, and zero hardware flashing).

---

## 2. Exact Gateway Key Configuration

- **Compile-time Configuration (`gateway/include/app_config.h` and `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/app_config.h`):**
  - Both PlatformIO and Arduino IDE Gateway headers now default `MSCB_DEFAULT_WIFI_SSID`, `MSCB_DEFAULT_WIFI_PASSWORD`, `MSCB_TELEGRAM_BOT_TOKEN`, `MSCB_TELEGRAM_ADMIN_CHAT_ID`, `MSCB_GATEWAY_ID`, and `MSCB_MESH_AES_KEY_HEX` to safe empty strings (`""`).
  - Optional local compile-time overrides are loaded only via gitignored `secrets.h` (`#if __has_include("../secrets.h")` then `#elif __has_include("secrets.h")` in Arduino IDE mirror; `#if __has_include("secrets.h")` in PlatformIO).
  - Safe placeholder-only templates are provided in `gateway/include/secrets.h.example` and `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/secrets.h.example`.
- **Runtime NVS Provisioning (`gateway/include/config_store.h`, `gateway/src/config_store.cpp`):**
  - Stored under Gateway NVS namespace `mscb_gw_cfg`.
  - `GatewayConfig::hasMeshKey()` validates exact 32-hex key format via `validateMeshKeyHex()` rather than string length alone, and `GatewayConfig::hasCorruptMeshKey` explicitly flags malformed `mesh_key` NVS entries.
  - `ConfigStore::begin()` validates any non-empty build-time `MSCB_MESH_AES_KEY_HEX`, performs NVS write + readback verification, and rejects malformed keys without arming runtime security.
  - `ConfigStore::saveMeshKeyHex()` verifies writable NVS storage before mutating `NonceManager`, verifies readback after writing, leaves `config_` unchanged if write/readback fails, and synchronously invokes `MeshKeySyncCallback` (`GatewayMesh::syncSecurityKeyNow()`) so `SET_MESH_KEY <32hex>` reports live `NonceManager` activation readiness rather than assuming success prematurely.

---

## 3. Exact Pole Key Configuration

- **Compile-time Configuration (`pole/src/main.cpp` and `MSCB_Arduino_IDE/Pole/MSCB_Pole/MSCB_Pole.ino`):**
  - `MSCB_MESH_AES_KEY_HEX` defaults to `""`.
  - Optional local overrides are loaded via gitignored `pole_secrets.h`.
  - Safe empty-default templates are provided in `pole/include/pole_secrets.h.example` and `MSCB_Arduino_IDE/Pole/MSCB_Pole/pole_secrets.h.example`.
- **Runtime NVS Provisioning (`pole/src/main.cpp`, `MSCB_Arduino_IDE/Pole/MSCB_Pole/MSCB_Pole.ino`):**
  - Stored under Pole NVS namespace `kPoleNvsNamespace`.
  - Boot loading detects missing vs corrupted NVS keys (`CORRUPT_KEY_IN_NVS`) cleanly, validates build-time bootstrap keys via fingerprint check and NVS readback verification, and rolls back `gNode->clearSecurityState()` if NVS persistence or readback fails.
  - USB Serial `SET_MESH_KEY <32hex>` rejects non-32-hex keys, verifies writable NVS before activating, rolls back RAM security state if NVS write or readback fails, preserves Pole hardware node IDs derived from eFuse MAC (e.g., `F8E8E5FE8CE0` and `50D3F8F57630`), and uses Pole-specific `NonceManager` NVS namespace (`mscb_pl_nonce`).
  - Explains observed symptom on Poles `F8E8E5FE8CE0` and `50D3F8F57630`: discovery/registration packets are unencrypted so registration succeeded, whereas `RELAY_CMD` requires matching AES-128 key + ready `NonceManager`, causing unprovisioned/mismatched Poles to reject commands silently and Gateway to exhaust its 3 attempts with `Command Timeout`.

---

## 4. Secret Exposure Findings (All Values Redacted)

Audit of `2c86725317da7cf73908e8f85da5b974e87aa60f` and working files identified the following exposed credential locations (actual secret strings are intentionally omitted and redacted):

1. `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/app_config.h` (at commit `2c867253`): contained hardcoded Wi-Fi SSID, Wi-Fi WPA password, Telegram Bot Token, Telegram Admin Chat ID, hardcoded Gateway ID, and a 32-hex Mesh AES-128 Key literal. **Repaired:** replaced all secret/credential macros with empty `""` defaults and added `../secrets.h` + `secrets.h` optional include lookup.
2. `MSCB_REPAIR_06B_RELAY_COMMAND_ACK_RELIABILITY_REPORT.md` (line 22): quoted the exposed 32-hex AES-128 key literal in prose. **Repaired:** replaced with `<REDACTED_EXPOSED_KEY_SEE_ROTATION_NOTICE>`.
3. `test/test_gateway_serial_diag/test_gateway_serial_diag.cpp`: untracked test suite in workspace temporarily used legacy credential strings in `test_gateway_show_config_works_without_lora_or_telegram_and_redacts_secrets`. **Repaired:** replaced with purely synthetic unit-test placeholders.
4. `secrets.h.example` and `pole_secrets.h.example` files and `.gitignore`: updated placeholder examples and ensured `.gitignore` ignores `pole_secrets.h` plus explicit secret paths across both PlatformIO and Arduino IDE directories (`pole/include/pole_secrets.h`, `pole/src/pole_secrets.h`, `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/secrets.h`, `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/secrets.h`, `MSCB_Arduino_IDE/Pole/MSCB_Pole/pole_secrets.h`, `MSCB_Arduino_IDE/Pole/MSCB_Pole/src/pole_secrets.h`).
5. Verified across the entire working directory (excluding `.git`, `.pio`, and `.vscode`) that zero exposed secret literals remain (`TOTAL_SECRET_HITS=0`), and Serial output/provision commands only log `<configured>`, `<unset>`, or SHA-256 `KEY_FINGERPRINT` — never raw secrets or keys.

---

## 5. Required Credential Rotation

- **Public Git History Disclosure:** Removing hardcoded credentials from tracked working-tree files does **not** purge them from public Git history on `Swiftify0099/MSCB` (`2c867253` and preceding commits). Git history was intentionally not rewritten during this repair.
- **Mandatory Owner Actions Before Production Use:**
  1. **Telegram Bot Token:** Revoke the previously exposed bot token in `@BotFather` (`/revoke`) and issue a new token.
  2. **Mesh AES-128 Key:** Discard the previously exposed key, generate a fresh 16-byte (32-hex) key outside the repository using a CSPRNG (steps in `MSCB_MESH_KEY_PROVISIONING_GUIDE.md`), and provision that exact new key on Gateway and every Pole (`F8E8E5FE8CE0`, `50D3F8F57630`, and any future units).
  3. **Wi-Fi Password:** Change the WPA/WPA2 passphrase on the deployment Wi-Fi network/router and update Gateway via USB Serial `SET_WIFI <ssid>|<pass>` (or local gitignored `secrets.h`).
  4. **Telegram Admin Chat ID & Gateway ID:** Verify only intended operator chat IDs are provisioned via `SET_ADMIN` and review Gateway ID configuration.

---

## 6. Key Provisioning Flow

Documented end-to-end in [MSCB_MESH_KEY_PROVISIONING_GUIDE.md](file:///C:/Users/panka/OneDrive/Desktop/MSCB/MSCB_MESH_KEY_PROVISIONING_GUIDE.md):

1. Generate a fresh 128-bit (32-hex) AES key outside the repository (PowerShell `.NET RNG`, `openssl rand -hex 16`, or Python `secrets`).
2. Connect each board over USB Serial (`115200` baud, `Newline`) independently: Gateway first, then Pole 1 (`F8E8E5FE8CE0`), then Pole 2 (`50D3F8F57630`).
3. Send `SET_MESH_KEY <YOUR_32_HEX_KEY>` on each device individually.
   - No plaintext AES keys are ever transmitted over LoRa.
   - No default test key or unauthenticated plaintext command/ACK fallback exists.
   - Each device retains its own sender ID and its own NVS nonce namespace (`mscb_gw_nonce` on Gateway; `mscb_pl_nonce` on each Pole).
   - `SET_MESH_KEY` verifies NVS write + readback, runs `NonceManager` key rotation/provisioning rules without silently resetting monotonic nonce counters, and rejects `READY` reporting if write, readback, or `NonceManager` activation fails.
4. Run `SHOW_CONFIG` and `SHOW_RELAY_DIAG` on all three devices, compare `KEY_FINGERPRINT`, reboot via `RST/EN`, and re-run `SHOW_CONFIG` to confirm persistent NVS survival and `NONCE_MANAGER_READY`.

---

## 7. Fingerprint Verification Method

- `mscb::security::computeKeyFingerprintFromHex()` (`shared/src/secure_mesh.cpp`) hashes `"MSCB-MESH-KEY-ID-V1" || AES_KEY` with SHA-256 and formats the first 8 digest bytes as a 16-character uppercase hexadecimal identifier (`KEY_FINGERPRINT`). Missing or invalid hex keys produce `"NONE"`.
- Both `SHOW_CONFIG` and `SHOW_RELAY_DIAG` on Gateway and Poles display:
  - `KEY_PRESENT` or `KEY_MISSING`
  - `KEY_FINGERPRINT=<16_HEX_FP>` (or `NONE`)
  - `NONCE_MANAGER_READY` or `NONCE_MANAGER_FAILED`
  - `NONCE_FAILURE_REASON=<status_or_NONE>`
- **Verification invariant:** Gateway, Pole 1, and Pole 2 must show the exact same 16-hex `KEY_FINGERPRINT` before sending LoRa relay commands. Different keys produce distinct fingerprints; no raw AES key byte is ever printed.

---

## 8. NonceManager Checks

- Verified fail-closed behavior in `shared/src/nonce_manager.cpp`, `gateway/src/config_store.cpp`, `gateway/src/gateway_mesh.cpp`, `pole/src/pole_mesh_node.cpp`, and `pole/src/main.cpp`:
  - Existing monotonic nonce counters are never silently reset to `0`/`1`; block reservation persists high-water marks in dual CRC32-protected NVS slots (`nc_0` / `nc_1`).
  - Attempts to re-provision the **same** key without preserved nonce counter state fail closed with `SAME_KEY_REPROVISION_BLOCKED`, requiring rotation to a fresh 32-hex key.
  - Missing counter state for an existing key returns `MISSING_STATE_FOR_EXISTING_KEY`; key digest mismatch returns `KEY_IDENTITY_MISMATCH`; NVS failures return `NVS_UNAVAILABLE` / `WRITE_FAILED` / `READBACK_MISMATCH`.
  - **Fix applied in `PoleMeshNode`:** `keySupplied_` and `suppliedKeyFingerprint_` are now tracked independently of `NonceManager` readiness, and `clearSecurityState()` resets clean missing state; consequently, a Pole with a valid stored key whose `NonceManager` failed accurately reports `KEY_PRESENT/NONCE_NOT_READY` instead of misreporting `KEY_MISSING`.
  - **Fix applied in Gateway `SET_MESH_KEY`:** synchronously invokes `GatewayMesh::syncSecurityKeyNow()` right after NVS write/readback so immediate Serial confirmation reflects real `NonceManager` readiness (`NONCE_MANAGER_READY` vs `NONCE_MANAGER_FAILED`).

---

## 9. Command Retry Audit

Inspected `shared/include/command_manager.h`, `shared/src/command_manager.cpp`, and `gateway/src/gateway_mesh.cpp`:

1. Initial dispatch via `markSent()` sets `attemptCount = 1` out of `maxAttempts = 3` (1 initial send + up to 2 bounded retries).
2. Local LoRa TX failure does **not** double-count an attempt as both a send and a retry.
3. Lost ACKs schedule retry within the bounded 3-attempt budget once the airtime- and route-aware timeout expires (`gateway_mesh.cpp` / `mesh::estimatePacketAirtimeMs`).
4. Retries keep the original `commandId`, `seq`, `action`, and `targetPoleId`.
5. Each re-sealed attempt allocates a fresh monotonic AES-GCM nonce and a fresh outer `MeshPacket::packetId`.
6. Issuing a newer command supersedes prior in-flight commands for that Pole; superseded commands stop retransmitting.
7. **Fix applied in `shared/src/command_manager.cpp` & `shared/src/pole_registry.cpp`:**
   - `CommandManager::onAckReceived()` rejects late ACKs belonging to an already-`TIMEOUT` older command with `AckMatchOutcome::REJECTED_SUPERSEDED` whenever `r.seq < currentSeqForPole(r.targetPoleId)`.
   - `PoleRegistry::updateRelayFeedback()` rejects stale feedback updates when `seq < rec->lastCmdSeq` so a late ACK cannot overwrite newer confirmed relay state.
8. Valid authenticated ACK cancels all pending retries for that command; exhaustion after all 3 attempts sets status to `TIMEOUT` (`Command Timeout` / `Destination ACK not received after 3 attempts — physical relay state unknown`) without fabricating relay state.

---

## 10. Exact Command Reception & Path Diagnostics

- **Gateway Per-Attempt & Per-ACK Diagnostics (`gateway/src/gateway_mesh.cpp`, `gateway/src/gateway_app.cpp`):**
  - Logs `cmd`, `seq`, `pole`, `attempt`, `hops`, `pkt_id`, `local_tx`, `ack_timeout_ms`, and `retry_sched` for command attempts.
  - Logs `[Mesh] RELAY_ACK rx=1 pole=... origin=... pkt_id=... cmd=#... seq=... hops=... auth=OK pole_match=OK cmd_match=OK seq_match=OK exec=... relay=... readback=... result=...` for valid ACKs, with rate-limited error logs and counters for `ackAuthFailCount`, `ackUnmatchedCount`, and per-Pole `GatewayPoleCmdDiag` (`pole_tx`, `pole_retry`, `pole_ack`, `pole_timeout`, last attempt/ACK fields) surfaced in `SHOW_CONFIG` and `SHOW_RELAY_DIAG`.
- **Pole 15-Stage `RELAY_CMD` Trace (`pole/include/pole_mesh_node.h`, `pole/src/pole_mesh_node.cpp`, `pole/src/main.cpp`):**
  - `RelayCmdDiagTrace` and rate-limited `[PoleCmdDiag]` logs capture: (1) `cmd_rx` count, (2) `origin` check, (3) `dest` check, (4) `route` envelope validation, (5) `KEY_PRESENT`/`KEY_MISSING`, (6) `nonce` status, (7) `auth` (AES-GCM), (8) authenticated `target` Pole ID, (9) `cmd` & `seq`, (10) `decision` (accept / duplicate / stale / reject), (11) `exec` status, (12) `ack_seal`, (13) `ack_q`, (14) `ack_tx`, and (15) `ack_retry`.
  - `SHOW_RELAY_DIAG` prints `[PoleLastCmdDiag]` and an actionable `[PoleDiagHint]`.
  - Preserves core distinctions: failed authentication emits **no** plaintext ACK; valid authentication with `UNCONFIRMED` polarity returns authenticated `RELAY_UNCONFIGURED` ACK; local ACK queue insertion or local TX completion never claims Gateway delivery.

---

## 11. ACK Return Path Audit

Inspected `PoleMeshNode::sendRelayAck()`, `flushPendingRelayAcks()`, `reportTxPacketCompleted()`, `forwardUpstream()`, and Gateway `handleIncomingPacket()`:

- Verified direct 1-hop (`Pole -> Gateway`), 1-intermediate-hop, and 3-hop `RELAY_ACK` forwarding.
- Encrypted AES-GCM `RELAY_ACK` payload and tag are preserved byte-for-byte across intermediate forwarders; retries/failovers only allocate a fresh outer Mesh `packetId` while preserving ciphertext.
- Intermediate nodes never synthesize fake `RELAY_ACK` packets.
- Added loop/echo guard in `flushPendingRelayAcks()` preventing a Pole from selecting the ACK's own `originId` as upstream next-hop.
- Queue saturation retention (`pendingRelayAcks_`), parent-unavailable retention, backup-parent switching, and RF TX failure retention remain intact without silent packet loss.
- **Fixes applied:**
  - `pole/src/main.cpp` and `MSCB_Pole.ino`: now call `gNode->reportTxPacketCompleted(txPkt, false, now)` in both `LoRa.beginPacket()` and `encodePacket()` failure paths so no popped `RELAY_ACK` is ever lost silently.
  - `pole/src/pole_mesh_node.cpp`: fixed unbounded RF retry loop where `reportTxPacketCompleted(..., false)` reset `entry.retryCount = 0`; retry counts are now tracked across both `txQueue_` (`TxQueueItem`) and the recent-popped ring (`recentPoppedAckRetries_`) up to `kMaxPendingRelayAckRetries = 16`.

---

## 12. Relay GPIO26 & Locked Hardware Configuration

All owner-locked hardware GPIO and RF parameters remain unchanged:

- **Pole ESP32 (`pole/include/pole_pins.h`):** `POLE_LORA_NSS = 5`, `POLE_LORA_RST = 14`, `POLE_LORA_DIO0 = 2`, `POLE_LORA_SCK = 18`, `POLE_LORA_MISO = 19`, `POLE_LORA_MOSI = 23`, `POLE_RELAY_PIN = 26`.
- **Gateway ESP32-S3 (`gateway/include/gateway_pins.h`):** `kGatewayLoraPins = {10, 14, 2, 12, 13, 11}` (`NSS=10`, `RST=14`, `DIO0=2`, `SCK=12`, `MISO=13`, `MOSI=11`).
- **LoRa RF Parameters (`shared/include/lora_radio_config.h`):** `433000000L` Hz (`433 MHz`), `SF7`, `125000L` Hz BW (`125 kHz`), `CR 4/5`, `20 dBm`, Sync Word `0x12`, Preamble `8`, CRC `true`.
- Updated stale `DIO0 = GPIO 33` documentation notes in `MSCB_Arduino_IDE/ARDUINO_IDE_UPLOAD_GUIDE.md` and `MSCB_Arduino_IDE/GATEWAY_BOARD_CONFIGURATION_REQUIRED.md` to match the locked `GPIO 2` mapping.

---

## 13. Remaining Relay Polarity Blocker (GPIO26 Intentionally Blocked)

- **Current State:** `POLE_RELAY_POLARITY` remains **`MSCB_RELAY_POLARITY_UNCONFIRMED` (`0`)**.
- **Safety Behavior:** `RelayDriver` refuses to configure GPIO26 as `OUTPUT` or drive the pin; **GPIO26 actuation remains intentionally blocked**.
- **Expected Runtime Behavior After Key Provisioning:** Once matching AES-128 keys are provisioned across Gateway, `F8E8E5FE8CE0`, and `50D3F8F57630`, encrypted `RELAY_CMD` commands will authenticate at the Pole and return an authenticated **`RELAY_UNCONFIGURED` ACK** (`FAILED: RELAY_UNCONFIGURED`), allowing the owner to verify end-to-end encrypted command + ACK delivery cleanly instead of seeing `Command Timeout`.
- **Owner Approval Required to Unblock Actuation:** Relay polarity (`ACTIVE_LOW` vs `ACTIVE_HIGH`) was **not** guessed or inferred. Only after inspecting the exact physical relay module / hardware schematic (or verifying safely with owner hardware confirmation) should the owner explicitly set polarity via `SET_RELAY_POLARITY`.

---

## 14. All Changed & Created Files

Verified from `git status --short --branch` (`## main...origin/main`):

- **Modified tracked files:**
  - `.gitignore`
  - `MSCB_Arduino_IDE/ARDUINO_IDE_UPLOAD_GUIDE.md`
  - `MSCB_Arduino_IDE/GATEWAY_BOARD_CONFIGURATION_REQUIRED.md`
  - `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/secrets.h.example`
  - `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/app_config.h`
  - `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/command_manager.cpp`
  - `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/config_store.cpp`
  - `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/config_store.h`
  - `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/gateway_app.cpp`
  - `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/gateway_app.h`
  - `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/gateway_mesh.cpp`
  - `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/gateway_mesh.h`
  - `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/pole_registry.cpp`
  - `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/telegram_service.cpp`
  - `MSCB_Arduino_IDE/Pole/MSCB_Pole/MSCB_Pole.ino`
  - `MSCB_Arduino_IDE/Pole/MSCB_Pole/pole_secrets.h.example`
  - `MSCB_Arduino_IDE/Pole/MSCB_Pole/src/command_manager.cpp`
  - `MSCB_Arduino_IDE/Pole/MSCB_Pole/src/pole_mesh_node.cpp`
  - `MSCB_Arduino_IDE/Pole/MSCB_Pole/src/pole_mesh_node.h`
  - `MSCB_Arduino_IDE/Pole/MSCB_Pole/src/pole_registry.cpp`
  - `MSCB_REPAIR_06B_RELAY_COMMAND_ACK_RELIABILITY_REPORT.md`
  - `gateway/include/config_store.h`
  - `gateway/include/gateway_app.h`
  - `gateway/include/gateway_mesh.h`
  - `gateway/include/secrets.h.example`
  - `gateway/src/config_store.cpp`
  - `gateway/src/gateway_app.cpp`
  - `gateway/src/gateway_mesh.cpp`
  - `gateway/src/telegram_service.cpp`
  - `pole/include/pole_mesh_node.h`
  - `pole/src/main.cpp`
  - `pole/src/pole_mesh_node.cpp`
  - `shared/src/command_manager.cpp`
  - `shared/src/pole_registry.cpp`
  - `test/test_relay_command_reliability/test_relay_command_reliability.cpp`
- **Created / untracked files in working tree:**
  - `MSCB_MESH_KEY_PROVISIONING_GUIDE.md`
  - `MSCB_REPAIR_06D_MESH_KEY_AND_RELAY_READINESS_REPORT.md`
  - `pole/include/pole_secrets.h.example`
  - `test/test_gateway_serial_diag/test_gateway_serial_diag.cpp` *(workspace suite repaired for valid mock `PENDING_VERIFY` state setup and synthetic non-secret literals)*
  - `MSCB_REPAIR_06E_GATEWAY_SERIAL_DIAGNOSTIC_ACCESS_REPORT.md` *(pre-existing untracked workspace report)*

*(Note: `platformio.ini` was not modified.)*

---

## 15. Native Test Results

Executed `pio test -e native` after all source and test edits:

- **Summary:** **11 suites PASSED — 64 test cases: 64 succeeded in `00:01:05.012` (0 failed, 0 skipped, exit code 0):**
  - `native:test_discovery_regression` — `PASSED` (`00:00:07.676`)
  - `native:test_gateway_serial_diag` — `PASSED` (`00:00:11.010`)
  - `native:test_ota_boot_validation` — `PASSED` (`00:00:03.681`)
  - `native:test_ota_chunk_reliability` — `PASSED` (`00:00:07.111`)
  - `native:test_phase1` — `PASSED` (`00:00:03.614`)
  - `native:test_phase2` — `PASSED` (`00:00:05.496`)
  - `native:test_phase3` — `PASSED` (`00:00:03.562`)
  - `native:test_phase4` — `PASSED` (`00:00:07.584`)
  - `native:test_phase5` — `PASSED` (`00:00:03.750`)
  - `native:test_relay_command_reliability` — `PASSED` (`00:00:07.858`)
  - `native:test_security_nonce` — `PASSED` (`00:00:03.669`)

---

## 16. Gateway Firmware Build

Executed `pio run -e gateway_esp32s3` sequentially after tests:

- **Status:** `SUCCESS` (`00:05:29.195`, exit code `0`, `0` errors)
- **RAM:** `15.4%` (`50360` / `327680` bytes)
- **Flash:** `37.8%` (`1264733` / `3342336` bytes)
- *(Pre-existing GCC 14.2 `-Warray-bounds` inline template note on untouched `shared/src/link_quality.cpp` during `std::sort`; 0 errors in project sources.)*

---

## 17. Pole Firmware Build

Executed `pio run -e pole_esp32` sequentially after Gateway build:

- **Status:** `SUCCESS` (`00:00:41.160` final link completion after resolving a transient missing `FrameworkArduino\ColorFormat.c.o` archiver artifact from the preceding pass; exit code `0`, `0` errors)
- **RAM:** `7.1%` (`23180` / `327680` bytes)
- **Flash:** `29.2%` (`382144` / `1310720` bytes)
- *(Preceding compile pass showed pre-existing GCC 14.2 `-Warray-bounds` note in untouched `shared/src/link_quality.cpp` and `B1000` deprecation notice in external `LoRa` library.)*

---

## 18. Arduino IDE Mirror Parity

Verified via `git diff --no-index --ignore-cr-at-eol`:

- All mirrored headers and implementation files in `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/` and `MSCB_Arduino_IDE/Pole/MSCB_Pole/src/` match `gateway/`, `pole/`, and `shared/` with zero unintended divergence.
- Intentional platform-specific mirror differences preserved cleanly:
  1. `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/app_config.h`: includes `../secrets.h` ahead of `secrets.h` so Arduino sketch-root `secrets.h` is discovered during Arduino IDE builds.
  2. `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/secure_mesh.cpp` and `MSCB_Arduino_IDE/Pole/MSCB_Pole/src/secure_mesh.cpp`: retain `#if __has_include("mbedtls/gcm.h")` / `#elif __has_include("psa/crypto.h")` dual AES-GCM support for Arduino ESP32 Core 2.x vs 3.x compatibility.
  3. `MSCB_Arduino_IDE/Pole/MSCB_Pole/MSCB_Pole.ino`: matches `pole/src/main.cpp` except for `src/` header include prefixes (`src/lora_radio_config.h`, `src/mesh_protocol.h`, `src/pole_mesh_node.h`, `src/pole_pins.h`).
- Note: `arduino-cli` is not installed on this workstation, so `.ino` sketches were verified via source-parity inspection while hardware target compilation was verified via `pio run -e gateway_esp32s3` and `pio run -e pole_esp32`.

---

## 19. Hardware Testing Boundary

- No physical Gateway ESP32-S3 board or Pole ESP32 boards (`F8E8E5FE8CE0`, `50D3F8F57630`), LoRa RA-02 transceivers, or AC/DC relay loads were connected during this audit/repair.
- Live USB Serial provisioning (`SET_MESH_KEY`, `SHOW_CONFIG`, `SHOW_RELAY_DIAG`), real NVS flash contents currently on the owner's boards, RF over-the-air link margin, and physical relay polarity detection remain unverified until executed on actual hardware by the owner.

---

## 20. Explicit No-Flashing Confirmation

- **Confirmed:** Zero flashing, upload, or device-write operations were executed (`pio run -t upload`, `esptool write_flash`, or Arduino IDE Upload were strictly never invoked). GPIO26 actuation remains disabled under `MSCB_RELAY_POLARITY_UNCONFIRMED`.

---

## 21. Explicit No-Commit / No-Push Confirmation

- **Confirmed:** Zero Git commits, zero Git history rewrites, and zero pushes to any remote repository were executed. `HEAD` remains unmodified at `2c86725317da7cf73908e8f85da5b974e87aa60f`.
