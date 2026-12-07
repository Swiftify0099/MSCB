# MSCB — REPAIR 06C REPORT
## End-to-End Relay Command Reliability, ACK Retry & GPIO26 Execution

---

## 1. Latest Source Commit Reviewed

- **Repository:** `Swiftify0099/MSCB`
- **Branch:** `main`
- **Reviewed Baseline Commit (`HEAD`):** `7c6e8c5952ba9b6e0e54ed2f20cfa3e10b1fb591`
- **Mode:** Existing source root-cause repair (`git` working tree modified; no commit/push; no hardware flashing).

---

## 2. Confirmed GPIO26 Configuration

Verified unchanged in [pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h#L54-L64) and [relay_driver.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/relay_driver.cpp#L56-L172):

- `POLE_RELAY_PIN = 26` (`GPIO 26`, validated against `SOC_GPIO_VALID_OUTPUT_GPIO_MASK` / `kEsp32OutputMask` in `RelayDriver::isValidEsp32OutputGpio`).
- Output latch preloaded via `gpio_set_level(static_cast<gpio_num_t>(pin_), offLevel)` before `pinMode(pin_, OUTPUT)` in `RelayDriver::begin()` so `ACTIVE_LOW` modules do not glitch LOW during initialization.
- Every execution reads actual GPIO26 level (`digitalRead(pin_)` on ESP32 / simulated level on native test) via `readHardwareLevel()` and verifies `readback == targetLevel` before returning `AckExecStatus::OK` and `RelayOutputState::ON`/`OFF`.

---

## 3. Confirmed DIO0 GPIO2 Configuration

- **Pole ESP32 DevKit** ([pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h#L25-L47), [MSCB_Arduino_IDE/Pole/MSCB_Pole/src/pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/Pole/MSCB_Pole/src/pole_pins.h)):
  - `POLE_LORA_NSS = 5`
  - `POLE_LORA_RST = 14`
  - `POLE_LORA_DIO0 = 2` (owner-locked; preserved)
  - `POLE_LORA_SCK = 18`
  - `POLE_LORA_MISO = 19`
  - `POLE_LORA_MOSI = 23`
  - `POLE_RELAY_PIN = 26`
- **Gateway ESP32-S3** ([gateway_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_pins.h#L43-L50), [MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/gateway_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/gateway_pins.h)):
  - `kGatewayLoraPins`: `NSS = 10`, `RST = 14`, `DIO0 = 2`, `SCK = 12`, `MISO = 13`, `MOSI = 11` (preserved untouched).

---

## 4. Relay Polarity Blocker

- Default polarity in [pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h#L54-L64) remains:
  `POLE_RELAY_POLARITY = MSCB_RELAY_POLARITY_UNCONFIRMED` (`0`).
- `RelayDriver::begin()` and `RelayDriver::applyCommand()` fail closed when `polarity_ == RelayPolarity::UNCONFIRMED`: GPIO26 is **not** configured as `OUTPUT` or driven HIGH/LOW, state remains `RelayOutputState::UNKNOWN`, `gpioReadback` remains `0xFF` (`N/A`), and `applyCommand()` returns `AckExecStatus::RELAY_UNCONFIGURED`.
- If a genuine authenticated command reaches the Pole while polarity is `UNCONFIRMED`, the Pole still records `highestProcessedSeq_` and sends back an authenticated `RELAY_ACK` carrying `AckExecStatus::RELAY_UNCONFIGURED`, which Gateway surfaces as:
  `"Destination Pole received command; relay polarity unconfirmed; GPIO26 not activated."`

---

## 5. Exact Command Timeout Root Causes in Code

Inspection of the pre-06C baseline (`7c6e8c5952ba9b6e0e54ed2f20cfa3e10b1fb591`) confirmed the following code-level causes behind `Command Timeout / Actual Relay: Unconfirmed / Detail: Destination ACK not received`:

1. **Single-shot Gateway command dispatch (no automatic retry):** `GatewayMesh::dispatchNextQueuedCommand()` previously transmitted each `RELAY_CMD` once (`markSent(..., 8000)`) and `GatewayMesh::poll()` called single-shot `cmdMgr_.checkTimeouts(millis(), 8000)`, marking the command terminally `TIMEOUT` after 8000 ms on any lost command packet, lost ACK packet, or transient multi-hop link miss.
2. **SEQ not persisted before ACK arrival:** `PoleRegistry::updateRelayFeedback()` updated persisted `lastCmdSeq` only when `CONFIRMED_ON`/`CONFIRMED_OFF` ACK returned. If a Gateway command arrived at a Pole (advancing the Pole's persisted `highestProcessedSeq_`) but the ACK was lost and the Gateway rebooted, the Gateway could re-seed a lower SEQ on reboot and subsequent commands would fail with `REJECTED_STALE_SEQ`.
3. **No local RF TX-failure retention for Pole `RELAY_ACK`:** `PoleMeshNode::sendRelayAck()` retained an encrypted `RELAY_ACK` if `enqueueTx()` failed (queue full), but once dequeued for transmission, `PoleMeshNode::reportTxPacketCompleted(pkt, false, nowMs)` dropped the packet instead of retaining it for retry/backup-parent failover.
4. **Silent drop of upstream `RELAY_ACK` at intermediate Poles:** `PoleMeshNode::forwardUpstream()` previously discarded an incoming `RELAY_ACK` when the intermediate Pole's `txQueue_` was full (`!enqueueTx(fwd, true)`) or its parent was temporarily unavailable (`!selection_.hasParent`).
5. **Runtime hardware/configuration factors still distinguishable via diagnostics:** Missing or mismatched AES-128-GCM mesh key (`cmd_rx` stays 0 or `auth_fail > 0` — Pole intentionally rejects unauthenticated packets without sending plaintext ACK), `POLE_RELAY_POLARITY = UNCONFIRMED` (produces `RELAY_UNCONFIGURED` when link+key succeed), or multi-hop reverse-route/RF loss.

---

## 6. Gateway Retry State Machine

Implemented in [command_manager.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/command_manager.h), [command_manager.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/command_manager.cpp), and [gateway_mesh.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_mesh.cpp#L543-L674):

- Added `CommandStatus::RETRY_PENDING`, `kDefaultMaxAttempts = 3`, `attemptCount`, `maxAttempts`, `hopCount`, `nextRetryAtMs`, and `attemptTimeoutMs` to `PoleCommandRecord`.
- **Airtime-aware scheduling** via `ota::calculateLoRaAirtimeMs(..., lora::kActiveRadioConfig)`:
  - `calculateAttemptTimeoutMs(hopCount, cfg)` computes per-attempt ACK deadline from wire byte counts (`cmdWireBytes = kPacketHeaderBytes + 3 + hops * 8 + 46 + kPacketCrcBytes`, `ackWireBytes = kPacketHeaderBytes + 48 + kPacketCrcBytes`), `hops * (cmdAirMs + ackAirMs + 150) + 1200`, clamped to `[2000, 8000]` ms.
  - `calculateRetryBackoffMs(completedAttempts, hopCount, cfg)` computes `idx * (ackAirMs + 150) + hops * 100`, clamped to `[350, 2000]` ms.
- **State transitions:**
  - `QUEUED` → initial TX succeeds → `SENT_AWAITING_ACK` (`attemptCount = 1`).
  - `SENT_AWAITING_ACK` expires before ACK and `attemptCount < maxAttempts` → `evaluateRetriesAndTimeouts()` transitions to `RETRY_PENDING` with `nextRetryAtMs = nowMs + calculateRetryBackoffMs(...)`.
  - Transient radio/route failure (`markRetryOrFail`) when `attemptCount < maxAttempts` → `RETRY_PENDING` with backoff; when `attemptCount >= maxAttempts` → `FAILED`.
  - `popNextReadyToSend(outRecord, nowMs)` returns `QUEUED` or due `RETRY_PENDING` (`int32_t(nowMs - nextRetryAtMs) >= 0`). Before each TX attempt, `GatewayMesh::dispatchNextQueuedCommand()` re-checks `radio_.isReady()` and recomputes `registry_.computeRouteTo(targetPoleId, route)`.
  - `enqueueTargets()` sets `SUPERSEDED` on any existing `QUEUED`, `RETRY_PENDING`, or `SENT_AWAITING_ACK` record for the same `targetPoleId` (latest-command-wins). A superseded command is never retried.
  - Exhausting all attempts transitions to `TIMEOUT` with `confirmedRelay = UNKNOWN`, `gpioReadback = 0xFF`, and detail `"Destination ACK not received after %u attempts — physical relay state unknown."`, and enqueues the Telegram timeout notice only then.

---

## 7. AES-GCM Nonce Safety in Retries

- Gateway preserves the exact `commandId`, `seq`, `targetPoleId`, `action`, and `scope` inside `security::RelayCommandPlain`.
- On every transmission attempt (initial or retry), `GatewayMesh::dispatchNextQueuedCommand()` calls `codec_.sealRelayCommand(...)`, which allocates a **fresh monotonic IV** through the existing `NonceManager` (never reusing an AES-GCM nonce/IV, and failing closed if `NonceManager` is not `READY`).
- Pole retransmissions of `RELAY_ACK` reuse the **exact retained encrypted `MeshPacket` payload bytes unchanged** (same ciphertext, IV, and GCM tag; no re-encryption with an old nonce).

---

## 8. Fresh Mesh Packet ID Behaviour

- **Gateway command retries:** Every call to `dispatchNextQueuedCommand()` assigns a fresh `pkt.packetId = nextPacketId_++` so `PacketDeduplicator` on intermediate forwarders and the destination Pole passes the retry packet through to route forwarding and command-level handling instead of dropping it at the L2 packet deduplicator.
- **Pole and intermediate `RELAY_ACK` retries:** `retainRelayAckForRetry()` marks `needsFreshPacketId = true` when triggered by local RF TX failure (`reportTxPacketCompleted(..., false, ...)`). In `flushPendingRelayAcks()`:
  - When `pkt.originId == selfId_`, `front.pkt.packetId = nextPacketId_++`.
  - When forwarding another Pole's encrypted `RELAY_ACK` (`originId != selfId_`), `front.pkt.packetId = (front.pkt.packetId ^ 0x80000000UL) + 1UL` so downstream receivers do not deduplicate a failed local hop attempt while inner ciphertext and `originId` stay untouched.

---

## 9. Pole Duplicate Command Behaviour

Verified in [pole_mesh_node.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/pole_mesh_node.cpp#L1088-L1157):

- **Identical retry** (`cmd.commandId == lastRelayCommandId_ && cmd.seq == lastRelayCmdSeq_ && cmd.action == lastRelayCmdAction_`): emits `PoleDiagEvent::RELAY_CMD_DUPLICATE_RESEND` and re-sends `sendRelayAck(..., lastRelayExecStatus_, lastRelayAckState_, lastRelayGpioReadback_, nowMs)` **without re-invoking `relay_.applyCommand()`** (never toggles GPIO26 twice).
- **Conflicting duplicate** (same `(commandId, seq)` with different `action`, matching `commandId` with different `seq`, matching `seq` with different `commandId`, or `cmd.seq <= highestProcessedSeq_`): increments `staleSeqRejectCount_` and returns an authenticated `AckExecStatus::REJECTED_STALE_SEQ` ACK without modifying GPIO26.

---

## 10. Pole ACK Retry Behaviour

Implemented in [pole_mesh_node.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_mesh_node.h) and [pole_mesh_node.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/pole_mesh_node.cpp#L540-L719):

- Bounded queue `pendingRelayAcks_` (`kMaxPendingRelayAckQueue = 8`, `kMaxPendingRelayAckRetries = 8`).
- Retains exact encrypted `RELAY_ACK` packets on:
  1. Initial `enqueueTx(reply, true)` saturation (`RELAY_ACK_QUEUE_FULL_RETAINED`).
  2. Local radio TX failure in `reportTxPacketCompleted(pkt, false, nowMs)` (`RELAY_ACK_TX_FAIL_RETAINED`, incrementing `relayAckTxFailCount_` and calling `reportParentTxFailure()` to fail over to backup parent if available).
- `flushPendingRelayAcks(nowMs)` recomputes `front.pkt.nextHopId = selection_.primaryParentId`, assigns a fresh outer `packetId` when `needsFreshPacketId` is set, increments `relayAckRetryCount_`, and re-queues high-priority (preserving 4 reserved high-priority TX slots in `enqueueTx()`).

---

## 11. Intermediate ACK Forwarding Reliability

Implemented in `PoleMeshNode::forwardUpstream()` ([pole_mesh_node.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/pole_mesh_node.cpp#L1372-L1421)):

- Updates only mutable routing headers (`prevHopId = selfId_`, `nextHopId = selection_.primaryParentId`, `hopCount = pkt.hopCount + 1`), enforcing `pkt.hopCount + 1 < pkt.maxHops` and anti-loop (`selection_.primaryParentId != pkt.prevHopId`).
- Inner AES-GCM payload, `originId`, and `finalDestId == kGatewayNodeId` remain unmodified.
- If `pkt.msgType == MeshMsgType::RELAY_ACK` and either `!selection_.hasParent` or `enqueueTx(fwd, true)` fails (queue full), `forwardUpstream()` increments `relayAckForwardQueueFullCount_` (on queue full), retains the packet in `pendingRelayAcks_` via `retainRelayAckForRetry(...)`, and emits `RELAY_ACK_FWD_QUEUE_FULL_RETAINED` so the destination ACK is not silently discarded.
- If a forwarded `RELAY_ACK` later fails during `LoRa.endPacket()`, `reportTxPacketCompleted(pkt, false, nowMs)` retains it with `needsFreshPacketId = true` for backup-parent retry.

---

## 12. Gateway ACK Validation

Verified in `GatewayMesh::handleIncomingPacket()` ([gateway_mesh.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_mesh.cpp#L826-L922)) and `CommandManager::onAckReceived()` ([command_manager.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/command_manager.cpp#L250-L315)):

- Rejects `RELAY_ACK` if `finalDestId != kGatewayNodeId` or `originId <= kGatewayNodeId` (`ackAuthFailCount_++`).
- Decrypts and authenticates via `codec_.openRelayAck(pkt.payload, pkt.payloadLen, pkt.originId, pkt.finalDestId, ack)`; increments `ackAuthFailCount_` and logs rate-limited exact reason (`AES_GCM_AUTH_FAILED`, `KEY_MISSING`, or `NonceManager::statusToString(...)`) on failure.
- Rejects if `ack.poleId != pkt.originId` (`ackAuthFailCount_++`).
- Matches `(commandId, targetPoleId, seq)` in `CommandManager::onAckReceived()`:
  - Accepts active `SENT_AWAITING_ACK`, active `RETRY_PENDING` (canceling further retries), and late `TIMEOUT` records.
  - Rejects `SUPERSEDED` or already-completed commands and tracks `unmatchedAckCount_` with explicit reason (`UNKNOWN_COMMAND_ID`, `POLE_ID_MISMATCH`, `SEQ_MISMATCH`, `REJECTED_SUPERSEDED`, `REJECTED_ALREADY_COMPLETED`).
- Exact Phase G detail messages:
  - ON (`OK`): `"Relay ON confirmed by destination Pole — GPIO26 readback verified."`
  - OFF (`OK`): `"Relay OFF confirmed by destination Pole — GPIO26 readback verified."`
  - `RELAY_UNCONFIGURED`: `"Destination Pole received command; relay polarity unconfirmed; GPIO26 not activated."`
  - `GPIO_READBACK_MISMATCH`: `"Destination Pole received command; GPIO26 output could not be verified."`
  - `TIMEOUT` (after retry exhaustion): `"Destination ACK not received after %u attempts — physical relay state unknown."`

---

## 13. Per-Pole Command and SEQ Handling

Verified across [pole_registry.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/pole_registry.h), [pole_registry.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/pole_registry.cpp), [gateway_mesh.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_mesh.cpp#L560-L561), and [command_manager.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/command_manager.cpp):

- Each `enqueueTargets()` supersedes prior `QUEUED` / `RETRY_PENDING` / `SENT_AWAITING_ACK` commands for that Pole and allocates a strictly increasing per-Pole `seq` (`allocateNextSeq`).
- Retries reuse the same `commandId` and `seq`.
- `GatewayMesh::dispatchNextQueuedCommand()` calls `registry_.recordDispatchedCmdSeq(cmdRec.targetPoleId, cmdRec.seq)` before radio TX so LittleFS persists `lastCmdSeq` immediately **without** mutating `confirmedRelayState` (only `CONFIRMED_ON`/`CONFIRMED_OFF` ACK calls `updateRelayFeedback()`). After reboot, `CommandManager::seedMinSeqForPole()` seeds from the persisted `lastCmdSeq`, preventing SEQ reuse.
- `failed` / `RELAY_UNCONFIGURED` / `GPIO_READBACK_MISMATCH` executions never set `confirmedRelayState` to `ON` or `OFF`.

---

## 14. Runtime Diagnostic Outputs & Interpretation Guide

### Gateway `SHOW_CONFIG` ([gateway_app.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_app.cpp#L37-L63))
- Emits `[GatewayMeshDiag]` with `KEY_PRESENT`/`KEY_MISSING`, `KEY_FINGERPRINT` (SHA-256 derived diagnostic digest; plaintext AES key never printed), `NONCE_MANAGER_READY`/`NONCE_MANAGER_FAILED`, `NONCE_FAILURE_REASON`, `sec_ready`, `lora_ready`, `lora`, `cmd_tx`, `cmd_retry`, `cmd_timeout`, `ack_rx`, `ack_auth_fail`, `ack_unmatched`.
- Emits `[GatewayCmd]` per Pole with `pole`, `cmd`, `seq`, `status`, `attempts`.
- `[Health]` periodic log includes `cmd_tx`, `cmd_retry`, `ack_rx`, `ack_auth_fail`, `ack_unmatched`, `cmd_timeout`.

### Pole `SHOW_CONFIG` ([pole/src/main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp#L584-L629))
- Emits `[PoleConfig]`: `id`, `dio0_gpio`, `relay_gpio`, `relay_polarity`, `relay_init`, `relay_readback`, `parent`, `backup`, `hops`.
- Emits `[PoleSec]`: `KEY_PRESENT`/`KEY_MISSING`, `KEY_FINGERPRINT`, `NONCE_MANAGER_READY`/`NONCE_MANAGER_FAILED`, `NONCE_FAILURE_REASON`.
- Emits `[PoleStats]`: `last_exec_seq`, `last_cmd_id`, `tx_q`, `pending_ack_q`, `cmd_rx`, `auth_fail`, `exec_ok`, `exec_fail`, `ack_seal_fail`, `ack_q_full`, `ack_q_ok`, `ack_tx_done`, `ack_tx_fail`, `ack_retry`, `ack_fwd_q_full`, `no_parent`, `sec_reject`, `last_sec_reason`, `stale_seq`.

### Owner Diagnostic Interpretation
1. **Pole `cmd_rx = 0`:** Downlink command is not reaching the destination Pole (check LoRa pins/DIO0 GPIO2, Gateway `lora_ready`, parent/route selection, or RF link).
2. **Pole `auth_fail > 0`:** Key mismatch, invalid AES-GCM authentication tag/AAD, or security readiness problem (`KEY_MISSING` / `NONCE_MANAGER_FAILED`).
3. **Pole `cmd_rx` increases and `RELAY_UNCONFIGURED` is reported:** Authenticated command reached the Pole and returned an authenticated ACK, but `POLE_RELAY_POLARITY = UNCONFIRMED` safely keeps GPIO26 disabled.
4. **Pole `ack_tx_done` increases while Gateway `ack_rx` does not:** Investigate reverse upstream route, parent TX failures (`ack_tx_fail`, `ack_fwd_q_full`), RF reception, and intermediate forwarding.
5. **Gateway `ack_rx` increases while `ack_unmatched` increases:** Investigate `commandId`, `poleId`, and `seq` matching (`SUPERSEDED` or mismatched SEQ).
6. **Gateway and Pole `KEY_FINGERPRINT` differ:** Both devices do not share the same AES-128 key (`SET_MESH_KEY <32hex>`); secure commands cannot authenticate.
7. **Both `KEY_FINGERPRINT` values match and both `NONCE_MANAGER_READY`:** Cryptographic readiness is verified; proceed to route, RF, and `cmd_rx`/`ack_tx_done` diagnostics.

---

## 15. Tests and Exact Results

Command executed sequentially after all edits (`PLATFORMIO_SRC_DIR="c:\Users\panka\OneDrive\Desktop\MSCB"`):

`pio test -e native` → **PASSED** (`10` test suites, `57` test cases, `57` passed, `0` failed, `0` skipped, duration `00:01:07.441`):

| Suite | Passed / Total | Duration |
|---|---:|---:|
| `test_discovery_regression` | 6 / 6 | 00:00:11.678 |
| `test_ota_boot_validation` | 6 / 6 | 00:00:06.713 |
| `test_ota_chunk_reliability` | 6 / 6 | 00:00:08.983 |
| `test_phase1` | 5 / 5 | 00:00:04.786 |
| `test_phase2` | 4 / 4 | 00:00:06.063 |
| `test_phase3` | 4 / 4 | 00:00:05.830 |
| `test_phase4` | 4 / 4 | 00:00:05.798 |
| `test_phase5` | 7 / 7 | 00:00:07.107 |
| `test_relay_command_reliability` | 8 / 8 | 00:00:06.152 |
| `test_security_nonce` | 7 / 7 | 00:00:04.330 |

Test cases in [test_relay_command_reliability.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/test/test_relay_command_reliability/test_relay_command_reliability.cpp):
1. `test_authenticated_on_off_and_fingerprint_match`
2. `test_security_and_envelope_rejections`
3. `test_relay_polarity_gpio26_safety_and_readback_mismatch`
4. `test_duplicate_conflicting_and_stale_command_handling`
5. `test_ack_queue_full_retention_and_parent_unavailable`
6. `test_multihop_ack_forwarding_and_gateway_validation`
7. `test_gateway_bounded_retry_supersession_and_airtime_timeouts` *(new in Repair 06C)*
8. `test_pole_tx_fail_backup_parent_and_intermediate_queue_full_3hop` *(new in Repair 06C)*

---

## 16. Gateway and Pole Build Results

Commands executed sequentially after all edits (`PLATFORMIO_SRC_DIR="c:\Users\panka\OneDrive\Desktop\MSCB"`):

1. `pio run -e gateway_esp32s3` → **SUCCESS** (`0` errors, `0` warnings in incremental build of modified files; duration `00:00:47.202`)
   - **RAM:** `15.3%` (`50,272` / `327,680` bytes)
   - **Flash:** `37.4%` (`1,250,177` / `3,342,336` bytes)
2. `pio run -e pole_esp32` → **SUCCESS** (`0` errors, `0` warnings in incremental build of modified files; duration `00:00:23.046`)
   - **RAM:** `7.0%` (`23,092` / `327,680` bytes)
   - **Flash:** `28.5%` (`373,820` / `1,310,720` bytes)

---

## 17. Arduino IDE Source Mirror Verification

All modified files were synchronized and byte-verified (`Compare-Object` → `OK` across all 18 paired files) into:

- `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/` (`command_manager.h`, `command_manager.cpp`, `gateway_app.cpp`, `gateway_mesh.h`, `gateway_mesh.cpp`, `pole_registry.h`, `pole_registry.cpp`, `pole_registry_store.h`, `pole_registry_store.cpp`, `pole_pins.h`, etc.)
- `MSCB_Arduino_IDE/Pole/MSCB_Pole/src/` (`pole_mesh_node.h`, `pole_mesh_node.cpp`, `pole_pins.h`, `relay_driver.h`, `relay_driver.cpp`, etc.)
- `MSCB_Arduino_IDE/Pole/MSCB_Pole/MSCB_Pole.ino` synchronized with `pole/src/main.cpp` (with `#include "src/..."` for headers in `src/` and `#include "pole_secrets.h"` for the sketch-root secret header).
- Intentional Arduino-specific `mbedtls/gcm.h` + `psa/crypto.h` compatibility code in `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/secure_mesh.cpp` and `MSCB_Arduino_IDE/Pole/MSCB_Pole/src/secure_mesh.cpp` was preserved untouched.

---

## 18. Remaining Hardware Polarity Approval

- Physical relay input polarity (`ACTIVE_LOW` vs `ACTIVE_HIGH`) on the Pole relay module connected to GPIO26 **cannot be inferred from source code or GPIO number** and remains `MSCB_RELAY_POLARITY_UNCONFIRMED`.
- Once verified physically by the owner, configure safely per Pole via Serial:
  - `SET_RELAY_POLARITY ACTIVE_LOW` or `SET_RELAY_POLARITY ACTIVE_HIGH`
  - and ensure identical AES-128 key provisioning (`SET_MESH_KEY <32hex>`) verified by matching `KEY_FINGERPRINT` in `SHOW_CONFIG`.

---

## 19. Physical RF Tests Not Performed

All tests (`57/57`) ran in the native C++ simulated host environment (`-e native`) with mock LoRa transport and simulated GPIO readback. Real-world over-the-air 433 MHz LoRa RF propagation, live ESP32/ESP32-S3 SPI bus timing, live AC street-light switching, and live Telegram API round-trips were **not** executed in this repair.

---

## 20. Explicit No-Flashing Confirmation

Hardware flashing was **not** performed (`pio run -t upload` / `esptool` were never invoked). No device firmware in NVS/flash was modified, and GPIO26 was never energized.

---

## 21. Explicit No-Commit/Push Confirmation

No `git commit` or `git push` was executed. All Repair 06C edits and this report remain local in the working tree awaiting owner review.
