# MSCB — REPAIR 06B: RELAY GPIO26 EXECUTION + AUTHENTICATED ACK + COMMAND TIMEOUT ROOT-CAUSE REPAIR REPORT

**Date:** 2026-12-07  
**Repository:** `Swiftify0099/MSCB` (`c:\Users\panka\OneDrive\Desktop\MSCB`)  
**Branch:** `main`  
**Base Commit:** `166c0e8bdf35a9f5e9fdbc65b03bc7c756431ca7`  
**Mode:** Existing source repair only (no hardware flashing, no relay activation, no Git commit/push)

---

## 1. Exact Cause of Telegram Command Timeout

Telegram reported:
- `Command ID: #2 | SEQ: 2`
- `Status: Command Timeout`
- `Detail: Command Timeout (no destination Pole ACK)`
- `Actual Relay: Unconfirmed (GPIO readback: N/A)`

Root-cause inspection across the complete Gateway → LoRa → Pole → ACK → Gateway → Telegram pipeline established:

1. **Primary Root Cause — Pole AES-128 Mesh Key Missing / Unprovisioned (Silent Rejection Without ACK):**
   - In the Arduino IDE Gateway mirror ([MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/app_config.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/app_config.h#L37-L39)), `MSCB_MESH_AES_KEY_HEX` was populated at build time (`<REDACTED_EXPOSED_KEY_SEE_ROTATION_NOTICE>`), enabling Gateway NVS key provisioning and AES-128-GCM `RELAY_CMD` encryption.
   - On the Pole ([pole/src/main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp#L19-L21) and [MSCB_Arduino_IDE/Pole/MSCB_Pole/MSCB_Pole.ino](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/Pole/MSCB_Pole/MSCB_Pole.ino#L19-L21)), `MSCB_MESH_AES_KEY_HEX` defaults to `""` and no `pole_secrets.h` exists. Unless provisioned manually via Serial `SET_MESH_KEY <32hex>`, the Pole boots with no mesh key (`KEY_MISSING`, `NonceManager` `UNINITIALIZED`).
   - Previously, [PoleMeshNode::handleRelayCommand()](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/pole_mesh_node.cpp) checked `if (!codec_.isKeyConfigured()) { ++securityRejectCount_; return; }` and `if (!codec_.openRelayCommand(...)) { ++securityRejectCount_; return; }` silently with no Serial diagnostic and (correctly) no unauthenticated ACK. Because the Gateway never received a destination `RELAY_ACK` within `CommandManager::kDefaultAckTimeoutMs` (8000 ms), `CommandManager::checkTimeouts()` transitioned Command #2 to `TIMEOUT`.
2. **Secondary Firmware Mismatch — Pole `DIO0` Set to `GPIO 33` Instead of Owner-Locked `GPIO 2`:**
   - Commit `166c0e8` changed `POLE_LORA_DIO0` in [pole/include/pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h) and its Arduino IDE mirror to `33`, contradicting the owner's physical wiring (`DIO0 = GPIO 2`).
3. **Relay Polarity Safety Lock (`POLE_RELAY_POLARITY_UNCONFIRMED`) + Silent Failure / State Bugs:**
   - Even with matching keys, `POLE_RELAY_POLARITY` defaults to `MSCB_RELAY_POLARITY_UNCONFIRMED` (`0`). Previously `PoleMeshNode::handleRelayCommand()` updated `lastExecutedSeq_` and `desiredRelayOn_` *before* calling `relay_.applyCommand()`, `PoleMeshNode::sendRelayAck()` silently dropped ACKs if parent was missing or `txQueue_` was full (discarding the already-allocated nonce), and `RelayDriver::applyCommand()` did not validate GPIO readback against the driven level.

---

## 2. Pole Mesh Key Provisioning Status and Evidence

- **Authoritative Pole Source ([pole/src/main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp#L19-L21)) & Arduino Mirror ([MSCB_Pole.ino](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/Pole/MSCB_Pole/MSCB_Pole.ino#L19-L21)):**
  - `MSCB_MESH_AES_KEY_HEX` is `""` (empty) and no `pole_secrets.h` file exists in the repository.
  - On first boot without prior NVS `mesh_key` (`mscb_pole` namespace), the Pole has `KEY_MISSING` and `NONCE_MANAGER_FAILED` (`NONCE_FAILURE_REASON=KEY_MISSING`).
- **Diagnostics Added (Phase A & G):**
  - Added SHA-256-derived one-way fingerprint helpers `computeKeyFingerprint()` and `computeKeyFingerprintFromHex()` in [secure_mesh.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/secure_mesh.h) and [secure_mesh.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/secure_mesh.cpp) using `computeMeshKeyDigest()` (`"MSCB-MESH-KEY-ID-V1"` domain separator + SHA-256, 16 uppercase hex chars; never prints the AES key).
  - Both Pole ([pole/src/main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp)) and Gateway ([config_store.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/config_store.cpp), [gateway_mesh.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_mesh.cpp), [gateway_app.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_app.cpp)) now emit explicit Serial tokens on boot, `SET_MESH_KEY`, and `SHOW_CONFIG`:
    - `KEY_PRESENT` / `KEY_MISSING`
    - `KEY_FINGERPRINT=<16hex|NONE>`
    - `NONCE_MANAGER_READY` / `NONCE_MANAGER_FAILED`
    - `NONCE_FAILURE_REASON=<status|NONE>`

---

## 3. Gateway/Pole Key Compatibility Mechanism

- Both Gateway and Pole use AES-128-GCM (`kAes128KeyBytes = 16`, `kGcmIvBytes = 12`, `kGcmTagBytes = 16`, `kAadBytes = 17` binding `msgType + originId + finalDestId`).
- **Provisioning & Persistence:** Both devices preserve `SET_MESH_KEY <32hex>` via USB Serial without distributing keys over unencrypted LoRa and without plaintext fallback.
- **Disjoint Sender Identities & Nonce Namespaces:**
  - Gateway uses `senderId = kGatewayNodeId (1)` with NVS namespace `mscb_gw_nonce`.
  - Each Pole uses its normalized 48-bit MAC `senderId` (`>= 2`) with NVS namespace `mscb_pl_nonce`.
  - Existing NVS keys and `NonceManager` high-water counters are never silently reset; key/counter mismatches fail closed and report exact `NonceManagerStatus` (`KEY_IDENTITY_MISMATCH`, `MISSING_STATE_FOR_EXISTING_KEY`, `CORRUPT_STATE`, etc.).
- **Compatibility Verification:** Owner compares `KEY_FINGERPRINT=<16hex>` from Gateway `SHOW_CONFIG` and Pole `SHOW_CONFIG` over Serial; identical 128-bit keys always yield the exact same 16-hex SHA-256 fingerprint.

---

## 4. Relay GPIO26 and Polarity Findings

- **Relay Pin:** `POLE_RELAY_PIN = 26` is preserved in [pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h) and `MSCB_Arduino_IDE/Pole/MSCB_Pole/src/pole_pins.h`. Invalid pins (e.g., `GPIO 28` and input-only `GPIO 34..39`) are rejected by `RelayDriver::isValidEsp32OutputGpio()` (`AckExecStatus::INVALID_GPIO`).
- **Polarity Search Across Repo & Docs:** Searched all source files, `docs/HARDWARE_CONFIGURATION_REPORT.md`, and `MSCB_REPAIR_05_HARDWARE_READINESS_AUDIT_REPORT.md` (`HW-04`, `HW-05`, `HW-10`). **No verified relay polarity exists in repository history or hardware documentation.**
- **Preserved Fail-Closed Default:** `POLE_RELAY_POLARITY` remains `MSCB_RELAY_POLARITY_UNCONFIRMED (0)`. `RelayDriver::begin()` returns `false`, leaves GPIO26 unconfigured/disabled, and refuses to energize any relay automatically.
- **Owner Confirmation Path Added:** Added explicit Serial command on Pole:
  - `SET_RELAY_POLARITY ACTIVE_LOW` or `SET_RELAY_POLARITY ACTIVE_HIGH`
  - Persists `rel_pol` in `mscb_pole` NVS with readback verification and configures `RelayDriver` only after explicit owner confirmation.

---

## 5. Exact Command Receive Path

In [PoleMeshNode::handleRelayCommand()](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/pole_mesh_node.cpp):
1. Validate packet `msgType == MeshMsgType::RELAY_CMD`; increment `relayCmdRxCount_`.
2. Verify `pkt.originId == mesh::kGatewayNodeId`.
3. Verify `pkt.finalDestId == selfId_`.
4. Unwrap and validate `RouteEnvelope` (`unwrapRouteEnvelope`, `routeCursor < routeLen`, `routeCursor + 1 == routeLen`, `hops[routeCursor] == selfId_`) — removed unsafe fallback that previously skipped invalid envelopes.
5. Verify `codec_.isKeyConfigured()` and authenticate via `codec_.openRelayCommand(...)`. On failure: reject, leave GPIO untouched, do not send an unauthenticated ACK, increment `securityRejectCount_` + `relayCmdAuthFailCount_`, record `lastSecurityRejectReason_`, and emit rate-limited diag event.
6. Verify authenticated `cmd.targetPoleId == selfId_` (else increment `securityRejectCount_` and send `REJECTED_TARGET` ACK).
7. Validate `cmd.commandId != 0`, `cmd.seq != 0`, `cmd.action <= 1`.
8. Check duplicate/conflicting/stale command (see Section 9).
9. Execute `relay_.applyCommand(cmd.action != 0)` (verifies valid GPIO, confirmed polarity, hardware write + GPIO readback match).
10. Read actual GPIO level (`applied.gpioReadback`).
11. Update `desiredRelayOn_` and `lastExecutedSeq_` **only** on `AckExecStatus::OK`.
12. Call `sendRelayAck(...)` to generate an authenticated `RELAY_ACK` (including `RELAY_UNCONFIGURED` when key/route are valid and polarity is unconfirmed).

---

## 6. Exact ACK Generation and Return Path

- **Pole ACK Generation ([PoleMeshNode::sendRelayAck()](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/pole_mesh_node.cpp)):**
  - Checks parent availability (`selection_.hasParent && selection_.primaryParentId != 0`) and `codec_.isKeyConfigured()`.
  - Seals `RelayAckPlain` (`poleId`, `commandId`, `seq`, `execStatus`, `actualRelayState`, `gpioReadback`, `hopCount`) with AES-128-GCM bound to AAD `(RELAY_ACK, selfId_, kGatewayNodeId)`.
  - Enqueues with `highPriority = true` into `txQueue_`.
  - If `txQueue_` is full, retains the **exact original encrypted `MeshPacket`** in bounded `pendingRelayAcks_` (`kMaxPendingRelayAckQueue = 4`, `kMaxPendingRelayAckRetries = 16`) and retries in `tick()` without re-encrypting or reusing a nonce.
- **Intermediate Pole Forwarding (`PoleMeshNode::forwardUpstream()`):**
  - Preserves `originId`, `finalDestId`, `packetId`, `payload`, `payloadLen` unmodified; increments `hopCount`, updates `prevHopId`/`nextHopId`, uses `highPriority = true` for `RELAY_ACK`, and never fabricates a destination ACK.
- **Gateway ACK Processing ([GatewayMesh::handleIncomingPacket()](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_mesh.cpp) & [CommandManager::onAckReceived()](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/command_manager.cpp)):**
  - Verifies `finalDestId == kGatewayNodeId`, `originId > kGatewayNodeId`, AES-128-GCM authentication (`codec_.openRelayAck`), and `ack.poleId == pkt.originId`.
  - Calls `cmdMgr_.onAckReceived(..., outcome)` to verify `commandId`, `poleId`, `seq`, and non-superseded status, logging exact match or rejection reason (`UNKNOWN_COMMAND_ID`, `POLE_ID_MISMATCH`, `SEQ_MISMATCH`, `REJECTED_SUPERSEDED`, `REJECTED_ALREADY_COMPLETED`).
  - Updates `registry_.updateRelayFeedback()` **only** when `status == CONFIRMED_ON || CONFIRMED_OFF`, then enqueues `CMD_ACK_RESULT` to `TelegramService`.

---

## 7. All Silent ACK Failure Paths Found and Fixed

In `PoleMeshNode::sendRelayAck()` and `GatewayMesh::handleIncomingPacket()`, the following silent failures were replaced with explicit counters and diagnostics:

1. **Pole parent unavailable (`!hasParent || primaryParentId == 0`):** Now increments `relayParentUnavailableCount_`, emits `RELAY_ACK_NO_PARENT`, returns `RelayAckResult::NO_PARENT`, and never creates a fake ACK.
2. **Pole security unready / `sealRelayAck` failure:** Now increments `relayAckSealFailCount_`, emits `RELAY_ACK_SEAL_FAILED`, returns `SECURITY_UNAVAILABLE` / `SEAL_FAILED`.
3. **Pole `txQueue_` full after sealing ACK:** Previously dropped the encrypted ACK after allocating a nonce. Now increments `relayAckQueueFullCount_`, retains the exact encrypted `MeshPacket` in `pendingRelayAcks_`, emits `RELAY_ACK_QUEUE_FULL_RETAINED`, and retries in `tick()` (`RELAY_ACK_RETRY_QUEUED`).
4. **Pole `RELAY_ACK` radio TX completion:** Added `reportTxPacketCompleted()` in `PoleMeshNode` and `pole/src/main.cpp` to track `relayAckTxCompleteCount_`.
5. **Gateway `RELAY_ACK` `ack.poleId != pkt.originId`, invalid destination, AES-GCM failure, and unmatched ACKs:** Previously `ack.poleId != pkt.originId` and `!matched` returned silently. Now tracked via `ackRxCount_`, `ackAuthFailCount_`, `unmatchedAckCount_`, `commandTimeoutCount_`, and explicit `AckMatchOutcome` logs.

---

## 8. Relay State Persistence Correction

- Previously `handleRelayCommand()` set `lastExecutedSeq_ = cmd.seq` and `desiredRelayOn_ = cmd.action ? 1 : 0` before calling `relay_.applyCommand()`, and `evaluateSchedule()` set `desiredRelayOn_` unconditionally.
- **Fixed:**
  - `lastExecutedSeq_` and `desiredRelayOn_` are now updated **only** when `applied.execStatus == AckExecStatus::OK` (verified GPIO readback match).
  - Failed execution (`RELAY_UNCONFIGURED`, `INVALID_GPIO`, `GPIO_READBACK_MISMATCH`) increments `relayExecFailCount_`, leaves `lastExecutedSeq_` and `desiredRelayOn_` unconfirmed (`desiredRelayOn_ = -1` when polarity is unconfirmed), and keeps `RelayDriver::currentState()` as `RelayOutputState::UNKNOWN`.
  - Monotonic replay protection is preserved separately via `highestProcessedSeq_`.
  - On Gateway, `CommandManager::checkTimeouts()` now reports `"Destination ACK not received — physical relay state unknown."` with `confirmedRelay = UNKNOWN` and `gpioReadback = 0xFF`.

---

## 9. Duplicate Command Behaviour

- **Identical retransmission** (`commandId == lastRelayCommandId_`, `seq == lastRelayCmdSeq_`, `action == lastRelayCmdAction_`): Does **not** re-execute `relay_.applyCommand()`; emits `RELAY_CMD_DUPLICATE_RESEND` and resends the previously stored ACK (`lastRelayExecStatus_`, `lastRelayAckState_`, `lastRelayGpioReadback_`).
- **Conflicting duplicate** (same `commandId` & `seq` with different `action`, or reused `commandId` with different `seq`, or reused `seq` with different `commandId`): Increments `staleSeqRejectCount_` and returns authenticated `REJECTED_STALE_SEQ` ACK without modifying GPIO or `desiredRelayOn_`.
- **Stale SEQ** (`cmd.seq <= highestProcessedSeq_`): Increments `staleSeqRejectCount_` and returns authenticated `REJECTED_STALE_SEQ` ACK without modifying GPIO.

---

## 10. GPIO26 Safe Initialization

- Inspected `RelayDriver::begin()` in [pole/src/relay_driver.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/relay_driver.cpp) and Arduino-ESP32 `esp32-hal-gpio.c`:
  - Because Arduino-ESP32 `digitalWrite()` refuses pins before `periman` registration via `pinMode()`, `RelayDriver::begin()` now calls ESP-IDF `gpio_set_level(static_cast<gpio_num_t>(pin_), offLevel)` **before** `pinMode(pin_, OUTPUT)` when polarity is confirmed (`offLevel = 1` for `ACTIVE_LOW`, `0` for `ACTIVE_HIGH`), then calls `writeHardwareLevel(offLevel)` and verifies `readHardwareLevel() == offLevel`.
  - When polarity is `UNCONFIRMED`, `RelayDriver::begin()` returns `false` without calling `pinMode()` or `gpio_set_level()`, keeping GPIO26 disabled.
  - External pull-up/pull-down hardware requirement from Repair 05 (`HW-10`) remains documented and required before physical commissioning.

---

## 11. DIO0 GPIO2 Verification in Both Source Trees

- Verified `POLE_LORA_DIO0 = 2` and `kEasyEdaPoleLoraPins.dio0 = 2` in both:
  - Authoritative PlatformIO header: [pole/include/pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h)
  - Arduino IDE mirror: [MSCB_Arduino_IDE/Pole/MSCB_Pole/src/pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/Pole/MSCB_Pole/src/pole_pins.h)
- Gateway Repair 06 mapping (`NSS=10, RST=14, DIO0=2, SCK=12, MISO=13, MOSI=11`) remains untouched in [gateway/include/gateway_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_pins.h) and its Arduino mirror.
- Updated `test_pole_easyeda_pin_mapping_and_dio0_regression()` in [test_discovery_regression.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/test/test_discovery_regression/test_discovery_regression.cpp) to enforce `POLE_LORA_DIO0 == 2` and reject `DIO0 == 33`.

---

## 12. Files Changed

- **Shared:**
  - [shared/include/secure_mesh.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/secure_mesh.h)
  - [shared/src/secure_mesh.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/secure_mesh.cpp)
  - [shared/include/command_manager.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/command_manager.h)
  - [shared/src/command_manager.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/command_manager.cpp)
- **Pole Authoritative Source:**
  - [pole/include/pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h)
  - [pole/include/relay_driver.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/relay_driver.h)
  - [pole/src/relay_driver.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/relay_driver.cpp)
  - [pole/include/pole_mesh_node.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_mesh_node.h)
  - [pole/src/pole_mesh_node.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/pole_mesh_node.cpp)
  - [pole/src/main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp)
- **Gateway Authoritative Source:**
  - [gateway/include/config_store.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/config_store.h)
  - [gateway/src/config_store.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/config_store.cpp)
  - [gateway/include/gateway_mesh.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_mesh.h)
  - [gateway/src/gateway_mesh.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_mesh.cpp)
  - [gateway/src/gateway_app.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_app.cpp)
- **Arduino IDE Mirrors (preserving Arduino `mbedtls/gcm.h` + `psa/crypto.h` fallback in `secure_mesh.cpp`):**
  - `MSCB_Arduino_IDE/Pole/MSCB_Pole/MSCB_Pole.ino` and `src/` (`pole_pins.h`, `relay_driver.{h,cpp}`, `pole_mesh_node.{h,cpp}`, `secure_mesh.{h,cpp}`, `command_manager.{h,cpp}`)
  - `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/` (`config_store.{h,cpp}`, `gateway_mesh.{h,cpp}`, `gateway_app.cpp`, `secure_mesh.{h,cpp}`, `command_manager.{h,cpp}`)
- **Tests & Report:**
  - [test/test_discovery_regression/test_discovery_regression.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/test/test_discovery_regression/test_discovery_regression.cpp)
  - [test/test_relay_command_reliability/test_relay_command_reliability.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/test/test_relay_command_reliability/test_relay_command_reliability.cpp)
  - [MSCB_REPAIR_06B_RELAY_COMMAND_ACK_RELIABILITY_REPORT.md](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_REPAIR_06B_RELAY_COMMAND_ACK_RELIABILITY_REPORT.md)

---

## 13. Tests and Exact Results

Executed sequentially with `PLATFORMIO_SRC_DIR=c:\Users\panka\OneDrive\Desktop\MSCB`:

- **Command:** `pio test -e native`
- **Suites:** **10 / 10 PASSED**
- **Test Cases:** **55 / 55 PASSED** (`0` failed, `0` skipped, `00:00:42.779`):
  - `test_discovery_regression`: 6 / 6 passed
  - `test_ota_boot_validation`: 6 / 6 passed
  - `test_ota_chunk_reliability`: 6 / 6 passed
  - `test_phase1`: 5 / 5 passed
  - `test_phase2`: 4 / 4 passed
  - `test_phase3`: 4 / 4 passed
  - `test_phase4`: 4 / 4 passed
  - `test_phase5`: 7 / 7 passed
  - `test_relay_command_reliability`: 6 / 6 passed (covering all 32 Phase H scenarios using mocked GPIO, NVS, and mesh transport; native tests do not prove physical relay electrical switching)
  - `test_security_nonce`: 7 / 7 passed

---

## 14. Gateway and Pole Build Results

1. **Gateway (`pio run -e gateway_esp32s3`):**
   - **Status:** **SUCCESS** (`00:04:00.373`)
   - **RAM:** `15.3%` (`50,264` / `327,680` bytes)
   - **Flash:** `37.3%` (`1,246,381` / `3,342,336` bytes)
   - **Errors:** `0`
   - **Warnings:** Only pre-existing `shared/src/link_quality.cpp` GCC 14 `-Warray-bounds=` in `std::__final_insertion_sort` and third-party `.pio/libdeps/gateway_esp32s3/LoRa/src/LoRa.cpp` `B111`/`B1000` `-Wdeprecated-declarations`; **0 warnings** in modified files.
2. **Pole (`pio run -e pole_esp32`):**
   - **Status:** **SUCCESS** (`00:01:42.882`)
   - **RAM:** `7.0%` (`23,092` / `327,680` bytes)
   - **Flash:** `28.5%` (`372,972` / `1,310,720` bytes)
   - **Errors:** `0`
   - **Warnings:** Only pre-existing `shared/src/link_quality.cpp` GCC 14 `-Warray-bounds=` and third-party `.pio/libdeps/pole_esp32/LoRa/src/LoRa.cpp` `B111`/`B1000` `-Wdeprecated-declarations`; **0 warnings** in modified files.

---

## 15. Remaining Hardware Polarity Requirement

- `POLE_RELAY_POLARITY` remains fail-closed (`MSCB_RELAY_POLARITY_UNCONFIRMED`).
- Before enabling relay actuation, physically inspect the Pole relay module (active-HIGH vs active-LOW trigger, 3.3V driver compatibility / `JD-VCC` isolation, and external pull resistor on `GPIO 26`) with **no mains load attached**.

---

## 16. Remaining Owner Actions

1. Review this repair and approve flashing after verifying physical `DIO0 = GPIO 2` wiring on Pole and Repair 06 wiring on Gateway.
2. After flashing, open Serial (`115200`) on both Gateway and Pole and run `SHOW_CONFIG`:
   - Confirm Gateway reports `KEY_PRESENT`, `KEY_FINGERPRINT=<fp>`, `NONCE_MANAGER_READY`.
   - If Pole reports `KEY_MISSING` or a different `KEY_FINGERPRINT`, provision the identical 32-hex key via Serial `SET_MESH_KEY <32hex>` on Pole and verify `KEY_FINGERPRINT` matches Gateway.
3. With no mains street-light load connected, verify physical relay module polarity and configure Pole via Serial: `SET_RELAY_POLARITY ACTIVE_LOW` or `SET_RELAY_POLARITY ACTIVE_HIGH`.

---

## 17. Confirmation That No Hardware Was Flashed

- Confirmed: **No hardware was flashed.** Neither `pio run -t upload` nor `esptool` upload was executed, and no relay or mains load was activated.

---

## 18. Confirmation No Git Commit/Push Occurred by Agent

- Confirmed: **The agent executed zero `git commit`, `git push`, `git reset`, `git clean`, or destructive checkout commands.**
- Note on observed repository state: During report generation, an external commit/push (`7c6e8c5952ba9b6e0e54ed2f20cfa3e10b1fb591` by `samuDattawadkar`) occurred outside the agent, committing the 35 modified source/test files plus `test/test_relay_command_reliability/test_relay_command_reliability.cpp` and `MSCB_REPAIR_06_POLE_DISCOVERY_REGISTRATION_REPORT.md` (`37 files changed, 2947 insertions(+), 349 deletions(-)`). Consequently, `git status --short --branch` shows `## main...origin/main` and `?? MSCB_REPAIR_06B_RELAY_COMMAND_ACK_RELIABILITY_REPORT.md`, and `git diff --stat` against `HEAD` is empty (`git diff --check` exited 0).
