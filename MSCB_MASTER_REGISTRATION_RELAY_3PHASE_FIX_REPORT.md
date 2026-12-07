# MSCB Smart Street Light — Master Hardware + Software Root Cause Fix Report

**Repository:** `Swiftify0099/MSCB`
**Branch:** `fix/command-ack-and-pole-mgmt`
**Baseline Commit:** `1d5fcba` (`Merge remote-tracking branch 'origin/main' into fix/command-ack-and-pole-mgmt`)
**Execution Policy:** Audit-first, source-verified fixes only; zero hardcoded secrets; zero fabricated voltage/ACK/RF/GPIO claims; no physical flashing, load energizing, `git commit`, or `git push`.

---

## 1. Git Baseline and Preserved Existing User Changes

Before editing any file, the repository baseline was inspected:
- Branch: `fix/command-ack-and-pole-mgmt`, tracking `origin/fix/command-ack-and-pole-mgmt`, with `nothing to commit, working tree clean` at commit `1d5fcba`.
- Neither untracked local `gateway/include/secrets.h` nor `pole/include/pole_secrets.h` was present or created.
- Previous work merged into `fix/command-ack-and-pole-mgmt` (Gateway Beacon diagnostics, `GatewayBeaconScheduler`, `SHOW_LORA_DIAG`, `PoleMeshNode::ingestRawFrame()`, OTA boot validation/rollback, `NonceManager`, and command retry/supersession) was preserved intact.
- Baseline verification before edits:
  - `python scripts/check_dual_tree_parity.py`: `82` file pairs (`75` exact matches, `7` known intentional).
  - `pio test -e native`: `13` suites, `76` test cases (`76` succeeded, `0` failed).

---

## 2. Pole Registration Root Cause

Auditing the full registration pipeline from Gateway Beacon transmission to Telegram Pending Poles revealed two distinct software reliability gaps alongside the physical/RF path:

1. **Parentless Blocking Dependency & Discovery TX Drop/Retry Gap:**
   - In `PoleMeshNode` (`pole/src/pole_mesh_node.cpp`), a Pole with `parent=NONE raw_rx=0 dec_ok=0 dec_fail=0 gw_rx=0 disc_q=0` never decoded any valid `GATEWAY_BEACON` (or `POLE_BEACON` from an active parent), so `selection_.hasParent` stayed `false` and `enqueueDiscoveryReport()` exited without queuing a discovery packet (`disc_q=0`).
   - Additionally, whenever a `DISCOVERY_REPORT` was popped and `LoRa.beginPacket()` / `LoRa.endPacket()` failed locally (`ok == false`), `PoleMeshNode::reportTxPacketCompleted()` did **not** re-arm `discoveryPending_`, leaving discovery stalled until the 10-second `discoveryIntervalMs` timer expired.
   - Furthermore, blocking `40 ms` ADC calls inside `pole/src/main.cpp` `loop()` (which would have stretched to `120 ms` across 3 phases) starves SX1278 `LoRa.parsePacket()` (`MODE_RX_SINGLE` has a 100-symbol / ~102 ms window in the bundled `LoRa` library).
2. **Gateway Notice Retry & Immediate `ROUTE_ASSIGN` Drop (`gateway/src/gateway_mesh.cpp`):**
   - `GatewayMesh::handleIncomingPacket()` checked `if (outcome == DiscoveryOutcome::NEW_PENDING && !rec.pendingNotified)`. If `enqueueNotice()` failed on the initial `NEW_PENDING` report (`QUEUE_FULL`), subsequent reports from that still-pending Pole returned `DiscoveryOutcome::UPDATED_PENDING` — so `NEW_PENDING_POLE` was **never retried** for Telegram even though `pendingNotified` remained `false`.
   - `GatewayMesh::sendRouteAssign()` attempted immediate `transmitPacket()` directly during RX handling without checking `txPacer_.canTransmitRadio()`, silently dropping `ROUTE_ASSIGN` whenever the radio pacer guard was active or back-to-back TX collided.

---

## 3. Discovery Chain and Failing Stage

The end-to-end discovery chain audited:
```text
GatewayMesh::sendGatewayBeacon()
  → Gateway LoraRadio::sendFrame() + LoRa.receive()
  → Pole LoRa.parsePacket() -> PoleMeshNode::ingestRawFrame()
  → GatewayBeacon rejection/validation (origin == GATEWAY, nextHop == BROADCAST|self)
  → NeighborTable update -> PoleMeshNode::evaluateParents()
  → PoleMeshNode::enqueueDiscoveryReport()
  → Pole LoRa TX -> reportTxPacketCompleted()
  → Gateway LoraRadio::receiveFrame() -> GatewayMesh::handleIncomingPacket()
  → PoleRegistryStore::onDiscoveryReport() -> /mscb_poles.json
  → GatewayMesh::enqueueNotice() -> TelegramService::dispatchMeshNotices()
  → Telegram Pending Poles menu (TelegramRouter::buildPendingList())
```

- When hardware telemetry reports `parent=NONE raw_rx=0 dec_ok=0 dec_fail=0 gw_rx=0 disc_q=0`, the **failing stage is RF reception / hardware wiring between Gateway RA-02 and Pole RA-02 (`Pole Raw RX = 0`)**: no raw LoRa frame reached `PoleMeshNode::ingestRawFrame()`. Common physical causes on this hardware include unseated/missing 433 MHz antennas, 3.3V power sag on RA-02 TX bursts, cold solder joints on `NSS/SCK/MISO/MOSI/RST/DIO0`, or gateway `HW-01`/`HW-02` SPI pin conflicts.
- In software, downstream loss vectors existed at **Discovery TX fail recovery** (Pole), **`UPDATED_PENDING` notice retry** (Gateway), **`ROUTE_ASSIGN` pacer drop** (Gateway), and **ADC-induced loop blocking starving `RX_SINGLE`** (Pole).

---

## 4. Registration Fix

1. **Pole Discovery TX Re-Arm (`pole/src/pole_mesh_node.cpp`):** `PoleMeshNode::reportTxPacketCompleted()` now re-arms `discoveryPending_ = true` and `discoveryRetryPending_ = true` whenever an originated `DISCOVERY_REPORT` fails local LoRa TX (`!ok`).
2. **Non-Blocking Loop Preserves LoRa RX Window (`pole/src/main.cpp`):** Replaced blocking ADC sampling in `loop()` with non-blocking `ThreePhaseZmptSampler::poll()`, running only *after* all pending LoRa RX frames have been drained.
3. **Gateway Pending & Redetect Notice Retry (`gateway/src/gateway_mesh.cpp`):** Updated `handleIncomingPacket()` to evaluate `(outcome == DiscoveryOutcome::NEW_PENDING || outcome == DiscoveryOutcome::UPDATED_PENDING) && !rec.pendingNotified`, retrying Telegram queue insertion until `enqueueNotice()` succeeds and `markPendingNotified()` is set. `REDETECTED_DELETED` notices follow the same `!rec.redetectNotified` gating and auto-activation remains strictly blocked.
4. **Telegram Failed Send Retry (`gateway/src/telegram_service.h`, `gateway/src/telegram_service.cpp`):** Extracted `deliverMeshNotice()` and added bounded retry (`noticeRetries_`, 10 s cooldown, max 3 retries) if HTTPS delivery of `NEW_PENDING_POLE` or `REDETECTED_DELETED_POLE` fails transiently.
5. **Deduplicated, Paced `ROUTE_ASSIGN` Queue (`shared/include/gateway_reliability.h`, `gateway/src/gateway_mesh.cpp`):** Added `PendingRouteAssignQueue` (`kMaxEntries = 16`, `kMaxAttempts = 6`, `kRetryGapMs = 250`). `GatewayMesh::sendRouteAssign()` respects `txPacer_.canTransmitRadio()` and queues deferred/failed `ROUTE_ASSIGN` dispatches for retry in `GatewayMesh::poll()`.

---

## 5. Delete and Persistence Root Cause

Deep audit of Telegram delete/restore and flash persistence uncovered four concrete defects:

1. **Silent Action Queue Drops & Premature Confirmation (`gateway/src/telegram_service.cpp`):**
   - `xQueueSend(actionQueue_, &action, 0)` return value was ignored, AND `TelegramRouter::handleIncoming()` confirmation (`"Deleting Pole..."` / `"Queueing..."`) was sent to Telegram **before** attempting `xQueueSend()`. Queue capacity was also only `8`.
   - `xQueueSend(outboundNoticeQueue_, &notice, 0)` in `sendActionNotice()` also ignored queue-full failures.
2. **No Duplicate Callback Protection (`gateway/src/telegram_service.cpp`):** Repeated callback taps or Telegram `callback_query` retries (`query_id`) were not deduplicated.
3. **Unsafe `LittleFS.begin(true)` & Pre-Rename Delete (`gateway/src/pole_registry_store.cpp`):**
   - `PoleRegistryStore::begin()` called `LittleFS.begin(true)`, risking automatic flash formatting and silent erasure of saved Poles on transient mount errors.
   - `saveToFlashLocked()` called `LittleFS.remove("/mscb_poles.json")` *before* `LittleFS.rename("/mscb_poles.tmp", "/mscb_poles.json")` without readback verification or backup retention — leaving a power-loss window where zero registry files remained on flash.
4. **Parent Deletion Without Child Route Validation (`shared/src/pole_registry.cpp`, `gateway/src/telegram_router.cpp`):** `PoleRegistry::deletePole()` allowed soft-deleting an active parent Pole that still had active child/descendant Poles routing through it, breaking `computeRouteTo()`.

---

## 6. Delete/Restore Fix

1. **Crash-Safe Atomic Persistence (`shared/include/gateway_reliability.h`, `shared/src/gateway_reliability.cpp`, `gateway/src/pole_registry_store.cpp`):**
   - Switched to `LittleFS.begin(false)` (auto-format strictly disabled).
   - Implemented `saveAtomicWithBackup()`: writes `/mscb_poles.tmp` -> flush/close -> readback byte-for-byte compare + `validateRegistryJsonPayload()` JSON parse check -> rotates existing `/mscb_poles.json` to `/mscb_poles.bak` -> renames `/mscb_poles.tmp` to `/mscb_poles.json` (with `.bak` rollback attempt on rename failure).
   - Implemented `loadWithBackupFallback()`: loads `/mscb_poles.json`; if primary is corrupt or missing (e.g., interrupted rename), falls back to `/mscb_poles.bak`; preserves corrupt files on flash instead of silently overwriting with an empty registry.
2. **Checked Telegram Queues & Callback Dedup (`gateway/src/telegram_service.cpp`):**
   - Increased `actionQueue_` and `outboundNoticeQueue_` sizes from `8` to `24`.
   - Enqueues into `actionQueue_` with `pdMS_TO_TICKS(50)` **before** sending `"Queueing..."` confirmation; on failure, increments `actionQueueDropCount_`, logs action type + target Pole ID, and returns an explicit error instead of claiming success.
   - Added `CallbackDeduplicator` (`24`-entry `query_id` ring buffer) so duplicate callback queries still answer Telegram's spinner (`answerCallbackQuery`) without re-executing mutations.
3. **Parent-Child Route Integrity (`shared/src/pole_registry.cpp`, `gateway/src/telegram_router.cpp`, `gateway/src/gateway_app.cpp`):**
   - `PoleRegistry::deletePole()` rejects deletion when `getDescendantsOf(poleId, true)` is non-empty (blocking orphan routes without cascade deletion).
   - `TelegramRouter::buildDeleteConfirm()` and the `adc:` callback handler enforce the same active-descendant check and refuse `[Confirm Delete]` if active children exist.
   - `GatewayApp::processPendingTelegramActions()` only sends deletion confirmation after `poleRegistry_.deletePole()` (which persists atomically to flash and rolls back RAM on flash failure) succeeds. Soft-deleted records remain in `PoleRegState::DELETED` for explicit Restore or Re-register (`deletedEpochSec` now cleanly resets to `0` on `restoreDeletedPole()`).

---

## 7. Relay Command Root Cause

1. **Previous Default Polarity Lock (`pole/include/pole_pins.h`, `pole/src/main.cpp`):** `POLE_RELAY_POLARITY` previously defaulted to `MSCB_RELAY_POLARITY_UNCONFIRMED`, keeping `RelayDriver` disabled unless provisioned in NVS.
2. **Silent NVS `ACTIVE_LOW` Override Risk:** `loadSavedConfig()` previously trusted `prefs.getUChar("rel_pol", ...)` unconditionally. A unit holding a prior saved `ACTIVE_LOW` (`2`) in NVS would silently continue running inverted logic even after compiling with `ACTIVE_HIGH`.

---

## 8. GPIO26 ACTIVE_HIGH Verification

1. **Owner-Locked Defaults (`pole/include/pole_pins.h`):**
   - `POLE_RELAY_PIN = 26` (unchanged).
   - `POLE_RELAY_POLARITY = MSCB_RELAY_POLARITY_ACTIVE_HIGH` (`1`).
   - `POLE_RELAY_OWNER_LOCKED_ACTIVE_HIGH = 1`.
2. **NVS Conflict Guard (`pole/include/relay_driver.h`, `pole/src/relay_driver.cpp`, `pole/src/main.cpp`):**
   - Added `resolveOwnerLockedRelayPolarity(nvsKeyPresent, nvsPolRaw, ownerLockedActiveHigh)`.
   - Reads NVS `rel_pol` before overwriting; if saved `ACTIVE_LOW` (`2`), sets `conflictDetected = true`, refuses `ACTIVE_LOW`, logs `[PoleRelay] CONFLICT DETECTED`, repairs NVS to `ACTIVE_HIGH` with readback check, and tracks conflict state (`nvs_pol_conflict=YES`) in `SHOW_CONFIG` / `SHOW_RELAY_DIAG`.
   - Serial CLI rejects `SET_RELAY_POLARITY ACTIVE_LOW` when `POLE_RELAY_OWNER_LOCKED_ACTIVE_HIGH` is enabled.
3. **Safe Output Initialization & Readback (`pole/src/relay_driver.cpp`):**
   - `RelayDriver::begin()` pre-loads OFF (`0` / `LOW` for `ACTIVE_HIGH`) via `gpio_set_level(pin_, 0)` prior to `pinMode(pin_, OUTPUT)`, writes `LOW`, verifies readback via `digitalRead(pin_)`, and refuses initialization if readback != `LOW`.
   - `RelayDriver::applyCommand()` verifies GPIO readback matches `HIGH` (ON) / `LOW` (OFF), returning `AckExecStatus::GPIO_READBACK_MISMATCH` on mismatch and keeping `RELAY_ACK` honest.

---

## 9. Gateway and Three Pole Key Fingerprint / Nonce Readiness Findings

Verified against `shared/include/secure_mesh.h`, `shared/src/secure_mesh.cpp`, `shared/src/nonce_manager.cpp`, `gateway/src/gateway_app.cpp`, and `pole/src/main.cpp`:
- **No Hardcoded Secrets:** `secrets.h.example` and `pole_secrets.h.example` define `MSCB_MESH_AES_KEY_HEX ""`. Neither real keys nor real Wi-Fi/Telegram credentials exist in tracked source.
- **Fail-Closed Crypto Path:** Both Gateway and Pole require an explicit 32-hex AES-128 key provisioned via NVS (`SET_MESH_KEY <32hex>`) or ignored/local secrets header. There is no plaintext `RELAY_CMD` / `RELAY_ACK` fallback.
- **Readiness Verification Requirements (Per Unit):** On physical deployment, run `SHOW_CONFIG` and `SHOW_RELAY_DIAG` on Gateway **and all three Pole boards** (`Pole 1`, `Pole 2`, `Pole 3`) to confirm:
  1. `KEY_PRESENT` (never `KEY_MISSING` or `CORRUPT_KEY_IN_NVS`).
  2. Identical 16-char `KEY_FINGERPRINT` across Gateway and all 3 Poles (SHA-256 derived, raw key redacted).
  3. `NONCE_MANAGER_READY` and `NONCE_FAILURE_REASON=NONE` (monotonic `boot_epoch` + persistent block-reserved `NonceManager` using unique 48-bit MAC-normalized node IDs).
  4. Physical 3-Pole Individual, Branch, and All ON/OFF control remains **software-verified** (`test_three_phase_and_reliability`) and awaits physical bench test per Section 20.

---

## 10. R/Y/B ADC Pin Mapping

Owner-locked classic ESP32 DevKit V1 (`esp32dev`) ZMPT101B mapping in `pole/include/pole_pins.h`:

| Signal / Module | Function | ESP32 GPIO | ADC / Bus Role | Status |
|---|---|---|---|---|
| **R Phase (ZMPT101B #1)** | `POLE_ZMPT_R_ADC_PIN` | **GPIO 34** | `ADC1_CH6` (input-only) | Owner-locked (backward alias `POLE_ZMPT_ADC_PIN`) |
| **Y Phase (ZMPT101B #2)** | `POLE_ZMPT_Y_ADC_PIN` | **GPIO 35** | `ADC1_CH7` (input-only) | Owner-locked NEW |
| **B Phase (ZMPT101B #3)** | `POLE_ZMPT_B_ADC_PIN` | **GPIO 32** | `ADC1_CH4` (ADC1 input) | Owner-locked NEW |
| Relay Output | `POLE_RELAY_PIN` | GPIO 26 | `OUTPUT` (`ACTIVE_HIGH`) | Unchanged |
| LoRa RA-02 SPI & CTRL | `NSS/RST/DIO0/SCK/MISO/MOSI` | `5/14/2/18/19/23` | VSPI + DIO0 IRQ | Unchanged |

- Startup executes `validatePoleZmptPins(kConfigurablePoleZmptPins)` and `matchesOwnerLockedPoleZmptPins(kConfigurablePoleZmptPins)`, checking ADC1 membership, distinctness across R/Y/B, and non-overlap with LoRa (`5,14,2,18,19,23`) and Relay (`26`).
- `isValidPoleEsp32Gpio(34, true)` and `isValidPoleEsp32Gpio(35, true)` return `false`; `ZmptVoltageSensor::begin()` never configures GPIO 34 or 35 as outputs or assumes internal pull-ups/pull-downs (only calls `pinMode(..., INPUT)` when `gpio < 34`, configures `analogReadResolution(12)` and `analogSetPinAttenuation(adcPin_, ADC_11db)` independently per pin).

---

## 11. Independent Sensor Architecture

Implemented in `pole/include/zmpt_sensor.h` and `pole/src/zmpt_sensor.cpp`:
- Each `ZmptVoltageSensor` channel (`PHASE_R`, `PHASE_Y`, `PHASE_B`) maintains independent `adcPin_`, sample buffer (`buffers_[3][80]`), `calibrationVerified_`, `sensitivity_`, `vref_`, `hasLastValid_`, `lastValidDeciV_`, `lastValidMs_`, and `ZmptMeasurement`.
- Calibration (`POLE_ZMPT_{R,Y,B}_CALIBRATION_VERIFIED`, `POLE_ZMPT_{R,Y,B}_SENSITIVITY`) defaults independently to `0` / `0.0f` for R, Y, and B (legacy `POLE_ZMPT_CALIBRATION_VERIFIED` maps only to R, never copied to Y or B).
- `ZmptMeasurement` captures per-channel `status`, `faultDetail` (`OK`, `INVALID_PIN`, `UNCALIBRATED`, `DISCONNECTED_LOW`, `DISCONNECTED_HIGH`, `FLOATING`, `OUT_OF_RANGE`, `INCOMPLETE_WINDOW`, `INTERRUPTED`), `meanAdcRaw`, `minAdcRaw`, `maxAdcRaw`, `adcRmsVolts`, `voltageDeciV`, `sampleCount`, and `windowDurationMs`.
- RMS calculation per phase: computes sample `mean` -> removes DC bias -> calculates 12-bit RMS (`sqrt(mean((s - mean)^2))`) -> scales `adcVrms = rmsCounts * (vref / 4095.0)` -> multiplies by that channel's verified sensitivity only if `calibrationVerified_ && sensitivity_ > 0.0f` and checks `0 <= V_ac <= 600V`.

---

## 12. Sampling Timing and LoRa Impact

- Implemented `ThreePhaseZmptSampler` non-blocking interleaved scheduler (`kSamplesPerChannel = 80`, `kSampleIntervalUs = 500 us` -> `~2 kHz` per channel across nominal `40 ms` window = 2 full 50 Hz cycles).
- In `pole/src/main.cpp` `loop()`:
  1. All queued LoRa RX packets are drained first (`while (packetSize > 0) ...`).
  2. `gNode->voltageSensors().poll(now, micros(), gNode->hasPendingTx())` executes **at most one interleaved R/Y/B ADC triplet** per tick if `500 us` interval elapsed, yielding whenever `hasPendingTx()` is true.
  3. **Incomplete / Interrupted Rejection:** Requires `collected >= kMinValidSamples (64)` and `durationMs >= kMinWindowMs (28 ms)`, and aborts (`ZmptFaultDetail::INTERRUPTED`) if scheduler gap exceeds `kMaxStepGapUs (5000 us)` (e.g., interrupted by LoRa TX/stall), preserving prior `lastValid` without fabricating current readings.
  4. **Electrical Range Reminder:** `analogSetPinAttenuation(pin, ADC_11db)` configures ESP32 ADC1 up to ~3.3V nominal. **Do NOT assume a 5V-powered ZMPT101B module produces a 3.3V-safe analog waveform**, and do not assume 3.3V module supply works without verifying the op-amp bias/swing on the actual boards with an isolated oscilloscope/DMM before connecting.

---

## 13. Calibration Status per Phase

- **Current Firmware Default Status:**
  - R Phase (GPIO34): **`UNCALIBRATED`** (`POLE_ZMPT_R_CALIBRATION_VERIFIED = 0`, `SENSITIVITY = 0.0f`)
  - Y Phase (GPIO35): **`UNCALIBRATED`** (`POLE_ZMPT_Y_CALIBRATION_VERIFIED = 0`, `SENSITIVITY = 0.0f`)
  - B Phase (GPIO32): **`UNCALIBRATED`** (`POLE_ZMPT_B_CALIBRATION_VERIFIED = 0`, `SENSITIVITY = 0.0f`)
- **Zero Fabrication:** Uncalibrated channels never emit `230.0 V`; disconnected/shorted/floating/out-of-range channels report `DISCONNECTED` (`0` decivolts on the wire) rather than valid `0.0 V`.
- Independent `sensitivity` constants must be determined per board & per phase (`R`, `Y`, `B`) against a known isolated AC reference meter on physical bench hardware before enabling `CALIBRATION_VERIFIED = 1`.

---

## 14. Heartbeat Compatibility and Protocol Extension

Implemented in `shared/include/mesh_protocol.h` and `shared/src/mesh_protocol.cpp`:
- Preserved exact **34-byte prefix** (`kHeartbeatLegacyLen = 34`, well inside `kMaxMeshPayload = 176`), keeping R Phase mapped to bytes `[22..28]`.
- Appended optional **15-byte Version-1 Extension (`kHeartbeatExtV1Version = 1`, total `49` bytes `kHeartbeatExtV1Len`)**:
  - Byte `34`: `extVersion` (`1`)
  - Bytes `[35..41]`: `yVoltageStatus` (1B), `yVoltageDeciV` (2B), `yLastValidVoltAgeSec` (4B)
  - Bytes `[42..48]`: `bVoltageStatus` (1B), `bVoltageDeciV` (2B), `bLastValidVoltAgeSec` (4B)
- `decodeHeartbeat()`:
  - Accepts 34-byte legacy packets (`hasThreePhaseExt = false`), parses R phase cleanly, and leaves Y/B at `UNCALIBRATED` (`0` dV, `age = 0xFFFFFFFF`).
  - Parses Y/B only when `extVersion == 1 && len == 49` with valid status enum bounds (`<= INVALID_PIN`).
  - Safely rejects truncated extensions (e.g., `len == 40`), unknown extension versions (e.g., `extVersion == 99`), or invalid status values by setting `extMalformed = true` and `hasThreePhaseExt = false` without touching R phase.

---

## 15. Gateway Registry and Telegram Three-Phase Display

- **Gateway Registry (`shared/include/pole_registry.h`, `shared/src/pole_registry.cpp`):** Extended `PoleRecord` with `PhaseVoltageTelemetry phaseY`, `PhaseVoltageTelemetry phaseB`, `threePhaseTelemetrySeen`, and `phaseRTelemetry()`, synchronized with existing R fields (`currentVoltage*` / `lastKnownVoltage*`).
- **34-Byte Legacy & Offline Behavior:** When receiving a 34-byte heartbeat, `updateHeartbeatTelemetry()` marks live Y/B `UNCALIBRATED` without copying R into Y/B. When `OfflineMonitor::evaluate()` transitions a Pole to `CONFIRMED_OFFLINE`, live `currentValid` is cleared across **all three phases** (`R`, `Y`, `B`) while each phase retains its own `lastKnown*` history.
- **Persistent Schema (`gateway/src/pole_registry_store.cpp`):** Writes JSON `"version": 3` (`y_lkv_ok`/`y_lkv_dv`/`y_lkv_ts`, `b_lkv_ok`/`b_lkv_dv`/`b_lkv_ts`, `tp_seen`) alongside `lkv_*` for R. Old `version: 2` records load seamlessly with Y/B defaulting to `UNCALIBRATED`. Individual malformed pole entries are skipped without discarding valid entries.
- **Telegram Dashboard (`gateway/src/telegram_router.cpp`):** `buildActiveDetail()` renders independent R (GPIO34), Y (GPIO35), and B (GPIO32) lines using `"%.1f V (Live)"` only when Online + `VALID`, explicit `"Unavailable (...)"` reasons otherwise, and per-phase `"Last: ..."` values.

---

## 16. Native Tests and Results

Command: `& "C:\Users\panka\.platformio\penv\Scripts\pio.exe" test -e native` (executed after final source and test edits):
- **Result: Exit `0` — `14` test suites, `81 / 81` test cases PASSED (`0` failed, `0` skipped) in `00:01:23.530`:**
  - `test_beacon_rx_diag`: `9 / 9` PASSED (`00:00:09.794`)
  - `test_discovery_regression`: `6 / 6` PASSED (`00:00:05.785`)
  - `test_gateway_serial_diag`: `5 / 5` PASSED (`00:00:08.294`)
  - `test_m1_reboot_resync`: `3 / 3` PASSED (`00:00:04.597`)
  - `test_ota_boot_validation`: `6 / 6` PASSED (`00:00:04.973`)
  - `test_ota_chunk_reliability`: `6 / 6` PASSED (`00:00:05.950`)
  - `test_phase1`: `5 / 5` PASSED (`00:00:04.359`)
  - `test_phase2`: `4 / 4` PASSED (`00:00:06.019`)
  - `test_phase3`: `4 / 4` PASSED (`00:00:04.841`)
  - `test_phase4`: `4 / 4` PASSED (`00:00:05.229`)
  - `test_phase5`: `7 / 7` PASSED (`00:00:05.914`)
  - `test_relay_command_reliability`: `10 / 10` PASSED (`00:00:06.407`)
  - `test_security_nonce`: `7 / 7` PASSED (`00:00:04.555`)
  - `test_three_phase_and_reliability` (NEW): `5 / 5` PASSED (`00:00:06.812`) covering Phase 7A-F pin/RF invariants, 3-phase independent calibration/faults/interleaved scheduling, 34B/49B heartbeat & malformed extension handling, parent-child delete block, atomic `.tmp`/`.bak` power-loss/write-fail/corrupt-JSON tests, `CallbackDeduplicator`, `PendingRouteAssignQueue`, NVS `ACTIVE_LOW` conflict rejection, and 3-Pole `ACTIVE_HIGH` command/ACK lifecycle.
- Note on adjusted assertions in existing suites: updated 4 assertions in `test_beacon_rx_diag.cpp`, `test_gateway_serial_diag.cpp`, and `test_relay_command_reliability.cpp` where old tests checked the pre-lock `POLE_RELAY_POLARITY == UNCONFIRMED` default; explicit `UNCONFIRMED` and `ACTIVE_LOW` `RelayDriver` safety tests remain active and passing.

---

## 17. Arduino IDE Parity

All updates (including new `shared/include/gateway_reliability.h` and `shared/src/gateway_reliability.cpp`, plus all modified headers/sources and `MSCB_Pole.ino`) were synchronized to `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/` and `MSCB_Arduino_IDE/Pole/MSCB_Pole/`.
- **`python scripts/check_dual_tree_parity.py`:** Exit `0`, **`86` file pairs inspected**: `79` exact matches, `7` known intentional differences (`secure_mesh.cpp` Arduino fallback, Gateway `app_config.h`, `*.example`, normalized exact-match `.ino` include prefixes).
- **`arduino-cli` Compile Results (`C:\Program Files\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe`):**
  - **Pole (`MSCB_Arduino_IDE\Pole\MSCB_Pole`):** `--fqbn esp32:esp32:esp32:FlashSize=4M,PartitionScheme=default,FlashMode=qio,FlashFreq=80,CPUFreq=240` -> **Exit `0`**: Flash `470,521` / `1,310,720` B (`35%`), RAM `24,312` / `327,680` B (`7%`, `303,368` B free for locals).
  - **Gateway (`MSCB_Arduino_IDE\Gateway\MSCB_Gateway`, documented provisional board profile):** `--fqbn esp32:esp32:esp32s3:FlashSize=8M,PartitionScheme=default_8MB,PSRAM=disabled,USBMode=hwcdc,CDCOnBoot=default --library .pio\libdeps\gateway_esp32s3\ArduinoJson` -> **Exit `0`**: Flash `1,808,536` / `3,342,336` B (`54%`), RAM `70,652` / `327,680` B (`21%`, `257,028` B free for locals). Note: this ESP32-S3 Arduino profile remains **provisional** pending physical verification of the DOIT Gateway module's Flash/PSRAM variant (`GATEWAY_BOARD_CONFIGURATION_REQUIRED.md`).

---

## 18. PlatformIO Build Results

Executed sequentially via `"C:\Users\panka\.platformio\penv\Scripts\pio.exe"` after all edits:
- **`pio run -e pole_esp32` (`esp32dev`, Arduino ESP32 `3.3.12`):** **SUCCESS** (`00:01:46.326`, Exit `0`)
  - RAM: `23,188` / `327,680` B (`7.1%`)
  - Flash: `390,876` / `1,310,720` B (`29.8%`)
- **`pio run -e gateway_esp32s3` (`esp32-s3-devkitc-1`, Arduino ESP32 `3.3.12`):** **SUCCESS** (`00:04:30.465`, Exit `0`)
  - RAM: `51,208` / `327,680` B (`15.6%`)
  - Flash: `1,283,857` / `3,342,336` B (`38.4%`)

---

## 19. Remaining Physical Hardware Checks (NOT YET EXECUTED)

Because no hardware was flashed or powered in this software engineering pass, the following physical checks MUST be completed by the owner/electrician before field deployment:

1. **Gateway ESP32-S3 Board Variant & SPI Wiring (`GATEWAY_BOARD_CONFIGURATION_REQUIRED.md`):** Confirm exact Flash size (`8MB` vs `16MB` / PSRAM) and verify Gateway SX1278 wiring (`NSS=10, RST=14, DIO0=2, SCK=12, MISO=13, MOSI=11`, `3.3V` supply, 433 MHz antenna seated).
2. **Pole LoRa RF Link Bench Check:** With RF power/antenna attached, inspect Gateway `SHOW_LORA_DIAG` and Pole `SHOW_LORA_DIAG` to verify `raw_rx_packet_count > 0`, `gateway_beacon_rx_count > 0`, `parent != NONE`, and `disc_q > 0`.
3. **ZMPT101B Analog Signal & Isolation Verification:**
   - Have a qualified electrician handle hazardous primary mains AC connections.
   - Verify ZMPT101B VCC, DC bias (`~1.65V` mid-rail centered near `2048` 12-bit counts), and peak-to-peak output stay strictly within `0.0V–3.3V` across max expected line voltage before connecting to `GPIO34`, `GPIO35`, `GPIO32` (never connect a `5V` over-swing signal directly to ESP32 ADC1).
4. **Independent Three-Phase Calibration:** Measure known isolated AC voltage on R, Y, and B separately; adjust trimmers or compute individual `POLE_ZMPT_{R,Y,B}_SENSITIVITY` values before setting `POLE_ZMPT_{R,Y,B}_CALIBRATION_VERIFIED = 1`.
5. **Relay Module Electrical Verification:** Confirm relay driver stage safely actuates contactor/relay from `GPIO26` `3.3V` CMOS `HIGH=ON`, `LOW=OFF` without load first, and verify physical contacts separately (GPIO readback alone only verifies the ESP32 GPIO26 pin level).

---

## 20. Manual Test Procedure for All Three Pole Boards

1. **Provisioning & Security Readiness (`Gateway` + `Pole 1`, `Pole 2`, `Pole 3`):**
   - Flash Gateway and each Pole with owner-configured local `secrets.h` / `pole_secrets.h` (or provision over USB serial at `115200` baud).
   - Run `SHOW_CONFIG` on Gateway and every Pole: verify identical 16-char `KEY_FINGERPRINT`, `NONCE_MANAGER_READY`, `relay_gpio=26`, `relay_polarity=ACTIVE_HIGH`, `nvs_pol_conflict=NO` (or resolved `YES` -> repaired `ACTIVE_HIGH`), and `zmpt_pins=34/35/32`.
2. **Pole Registration & Multi-Hop Test:**
   - Power Gateway first (`SHOW_LORA_DIAG` confirms beacon TX). Power Pole 1, Pole 2, Pole 3 without load.
   - Verify `[Mesh] NEW_PENDING` appears in Gateway logs and each Pole's 12-hex ID appears in Telegram **Pending Poles** -> approve all 3 (e.g., direct or via parent).
   - Reboot Gateway -> confirm all 3 Active Poles survive reboot via `/mscb_poles.json` / `.bak`.
3. **Relay Control Across All 3 Poles (Unloaded Bench Check):**
   - From Telegram, execute Individual ON/OFF on Pole 1, Pole 2, Pole 3 -> verify LED/relay response (`GPIO26 HIGH = ON`, `LOW = OFF`) and independent `CONFIRMED_ON` / `CONFIRMED_OFF` ACKs.
   - Test Branch ON/OFF on a parent Pole with a child -> confirm independent per-Pole reporting.
   - Test All ON / All OFF -> confirm all 3 Poles report independently.
4. **Delete / Restore & Parent Guard Test:**
   - Attempt deleting a parent Pole that has an active child -> confirm Telegram blocks deletion with child count explanation.
   - Delete a leaf Pole -> confirm soft-delete moves it to **Deleted Poles**, survives Gateway reboot, and stays `DELETED` if redetected; test **Restore** and **Re-register**.
5. **Three-Phase ZMPT101B Sensor & Loop Timing Test:**
   - Before calibration, confirm `[Pole3Phase]` and Telegram Active Detail report `UNCALIBRATED` (never `230V`).
   - Connect verified isolated R (`GPIO34`), Y (`GPIO35`), B (`GPIO32`) inputs cleanly; disconnect one channel (e.g., Y) and confirm `[Pole3Phase]` reports `DISCONNECTED` on Y only while R and B stay valid and `raw_rx` / LoRa heartbeats suffer zero stalls.
   - Verify calibrated R, Y, B voltages match an external isolated reference meter in both Serial (`[Pole3Phase]`) and Telegram **Monitoring & Control**.
