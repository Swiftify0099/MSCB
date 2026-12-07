# MSCB SMART STREET LIGHT SYSTEM — FULL ROOT-CAUSE AUDIT, MESH COMMUNICATION REPAIR & REQUIREMENT COMPLETION REPORT

## Verification Status Legend

Every technical statement in this report is classified under one of these explicit evidence categories:

- **SOURCE BUG CONFIRMED:** Defect directly verified in baseline commit `72639ca0d1279851eaaea43880077083476a32f0` or `sandeepmistry/LoRa 0.8.0` source.
- **SOURCE FIX IMPLEMENTED:** Code fix written to repository files (`shared/`, `gateway/`, `pole/`) and mirrored to `MSCB_Arduino_IDE/`.
- **NATIVE TEST VERIFIED:** Deterministically verified on host using `pio test -e native` (Unity suites, mocked radio/bus/filesystem/GPIO).
- **FIRMWARE BUILD VERIFIED:** Cross-compiled cleanly for ESP32 / ESP32-S3 targets via PlatformIO and/or `arduino-cli` without errors (with Gateway Arduino profile tagged PROVISIONAL pending physical board check).
- **PHYSICAL HARDWARE VERIFIED:** Observed on powered physical ESP32-S3 Gateway + ESP32 Pole + SX1278 RA-02 hardware (**None in this session**, per Phase 0 safety constraints).
- **NOT YET VERIFIED:** Physical RF link, real board pinout/wiring, mains-isolated ZMPT101B waveform calibration, physical relay contact switching/lamp current, and real Wi-Fi/Telegram TLS over-the-air end-to-end bench verification.

---

## 1. Exact Branch and Commit Baseline

- **Repository:** `Swiftify0099/MSCB`
- **Branch:** `fix/command-ack-and-pole-mgmt`
- **Baseline HEAD SHA:** `72639ca0d1279851eaaea43880077083476a32f0` (`72639ca feat: initialize modular MSCB gateway and pole firmware with mesh and telegram integration`)
- **Workspace Constraints Observed:** No `git reset`, `git clean`, `git checkout`, rebase, force-push, commit, push, board flash, NVS/LittleFS erase, GPIO pin reassignment, RF constant changes, relay load energization, or secret printing performed.

---

## 2. Preserved User Changes

1. **Pre-existing uncommitted working-tree change preserved:**
   - `MSCB_Arduino_IDE/Pole/MSCB_Pole/MSCB_Pole.ino`: pre-existing removal of hardcoded fallback key (`"1234567890abcdef1234567890abcdef"` -> `""` in `#define MSCB_MESH_AES_KEY_HEX`) matching `pole/src/main.cpp` was preserved when syncing `MSCB_Pole.ino`.
2. **Untracked/gitignored local secret files untouched and never read or exposed:**
   - `gateway/include/secrets.h`
   - `pole/include/pole_secrets.h`
   - `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/secrets.h`
   - `MSCB_Arduino_IDE/Pole/MSCB_Pole/pole_secrets.h`
3. **Owner-locked hardware GPIO pins and LoRa RF constants preserved verbatim:**
   - Gateway ESP32-S3 RA-02 SPI pins (`NSS=10, RST=14, DIO0=2, SCK=12, MISO=13, MOSI=11`)
   - Pole ESP32 DevKit V1 RA-02 SPI pins (`NSS=5, RST=14, DIO0=2, SCK=18, MISO=19, MOSI=23`)
   - Pole Relay (`GPIO26`, `ACTIVE_HIGH`, safe OFF init, readback check)
   - Three-phase ZMPT101B ADCs (`R=GPIO34, Y=GPIO35, B=GPIO32`, `UNCALIBRATED` default)
   - Locked LoRa RF (`433000000 Hz`, `SF7`, `BW 125000 Hz`, `CR 4/5`, `20 dBm`, `sync 0x12`, `preamble 8`, explicit header, CRC enabled)

---

## 3. Full Requirement Traceability Matrix

| Requirement | Source Implementation | Verified Behavior (Before Audit / Baseline) | Missing / Defective Behavior Found | Root Cause | Files Changed | Test / Build Evidence | Hardware Verification Still Required |
|---|---|---|---|---|---|---|---|
| **Gateway TX -> Pole RX & SX1278 Diagnostics** | `shared/include/sx1278_rx_diag.h`, `shared/src/sx1278_rx_diag.cpp`, `shared/include/arduino_lora_rx_bus.h`, `shared/src/mesh_protocol.cpp`, `pole/src/main.cpp`, `gateway/src/lora_radio.cpp` | Outer framing constants verified: `43B` header + `4B` GatewayBeacon payload + `2B` CRC16 = `49B`, `kProtocolVersion=2`, `kPacketMagic=0x4D53`. | Idle `LoRa.parsePacket()` silently kicked SX1278 out of `MODE_RX_CONTINUOUS (0x85)` into `RX_SINGLE (0x86)`, wiped `FIFO_ADDR_PTR=0`, and cleared `PAYLOAD_CRC_ERROR (0x20)` before caller inspection; post-RX `idle()` left chip in `STDBY` (`0x81`) without immediate `receive()`; decode errors lacked version/magic/length/CRC/SPI/FIFO stage separation & SX1278 register snapshots (`rssi=-164` unflagged as `REG_PKT_RSSI_VALUE==0`). | `sandeepmistry/LoRa 0.8.0` `LoRa.cpp:219-262` side effects + raw `LoRa.parsePacket()` polling + boolean-only `decodePacket()`. | `sx1278_rx_diag.h/.cpp`, `arduino_lora_rx_bus.h`, `mesh_protocol.h/.cpp`, `pole_mesh_node.h/.cpp`, `pole/src/main.cpp`, `lora_radio.h/.cpp`, `gateway_mesh.h/.cpp`, `config_store.h/.cpp`, `gateway_app.cpp` (+ Arduino mirror) | **NATIVE TEST VERIFIED** (`test_phase2_sx1278_rx_diag_and_framing_stages`, `test_beacon_rx_diag` 9/9); **FIRMWARE BUILD VERIFIED** (`pio`, `arduino-cli`). | Verify physical jumper wires, 3.3V RA-02 rail stability, common GND, 433 MHz antenna, actual live RX registers over Serial (`SHOW_LORA_DIAG`). |
| **Active-Only Mesh Parent Eligibility & Forwarding** | `pole/src/pole_mesh_node.cpp`, `shared/src/link_quality.cpp` | Direct Gateway Beacon selection, hysteresis (`15`), hop penalty (`10`), `MIN_VIABLE=20` worked for Gateway Beacons. | `POLE_BEACON` RX handler ignored `bp.regState`; PENDING & DELETED Poles emitted `POLE_BEACON`, joined `NeighborTable`, and forwarded upstream/downstream traffic; `NeighborTable::observeBeacon` only checked 1-hop loop (`senderParentId == selfId`). | Missing `regState == ACTIVE` gates on beacon RX, beacon TX, `forwardUpstream()`, `forwardDownstream()`, and missing ancestor loop traversal in `observeBeacon()`. | `link_quality.h/.cpp`, `pole_mesh_node.h/.cpp` (+ Arduino mirror) | **NATIVE TEST VERIFIED** (`test_phase3_active_only_parent_eligibility_forwarding_and_cycles`, updated `test_phase2`, `test_discovery_regression`). | Live multi-Pole physical RF test proving child drops deleted/pending parent and fails over. |
| **End-to-End `ROUTE_ASSIGN` Confirmation & Queue Hardening** | `shared/include/mesh_protocol.h/.cpp`, `shared/include/gateway_reliability.h/.cpp`, `gateway/src/gateway_mesh.cpp`, `pole/src/pole_mesh_node.cpp`, `gateway/src/gateway_app.cpp` | `ROUTE_ASSIGN` carried `regState`, `assignedParentId`, `epoch`. | No `ROUTE_ASSIGN_ACK` from destination Pole; `enqueue()` return value ignored; `buildRouteAssignPacket()` failure after `popNextReady()` dropped entry silently; no persistence of unresolved `ROUTE_ASSIGN`; Telegram claimed Pole joined based on Registry + local TX alone; `dispatchPendingRouteAssigns` always preempted commands. | Missing `ROUTE_ASSIGN_ACK` message type, unchecked queue return values, destructive pop before build, no persisted unresolved flag. | `mesh_protocol.h/.cpp`, `pole_mesh_node.h/.cpp`, `gateway_reliability.h/.cpp`, `pole_registry.h/.cpp`, `pole_registry_store.h/.cpp`, `gateway_mesh.h/.cpp`, `gateway_app.cpp`, `telegram_service.cpp` (+ Arduino mirror) | **NATIVE TEST VERIFIED** (`test_phase4_route_assign_ack_and_pending_queue_hardening`, `test_phase2`). | Live bench RF test showing `ROUTE_ASSIGN_ACK` arriving back at Gateway across direct & multi-hop routes. |
| **Telegram Pending & Redetect Notice Delivery Reliability** | `shared/include/pole_registry.h/.cpp`, `gateway/include/pole_registry_store.h/.cpp`, `gateway/src/gateway_mesh.cpp`, `gateway/src/telegram_service.cpp`, `gateway/src/telegram_router.cpp` | `DiscoveryOutcome` detected `NEW_PENDING` & `REDETECTED_DELETED` without duplicate Pole records. | `markPendingNotified(true)` / `markRedetectNotified(true)` ran when calling in-memory `enqueueNotice()` before Telegram API TX; `TelegramService::step()` returned early when Wi-Fi/API was down (leaving notices stuck in `noticeQueue_` un-updated); `noticeRetries_` dropped permanently after 3 failed retries. | Notification marked delivered on RAM queue push rather than API success, early return in `TelegramService::step()`, and finite 3-retry eviction. | `pole_registry.h/.cpp`, `pole_registry_store.h/.cpp`, `gateway_mesh.cpp`, `telegram_service.h/.cpp`, `telegram_router.cpp` (+ Arduino mirror) | **NATIVE TEST VERIFIED** (`test_phase5_pending_notice_delivery_state_separation`, `test_discovery_regression`). | Bench test disconnecting Wi-Fi/Router during Pole discovery, then reconnecting to confirm single Telegram alert arrival. |
| **Relay Command Queue Capacity, Supersession & ACK Verification** | `shared/include/command_manager.h/.cpp`, `gateway/src/gateway_mesh.cpp`, `gateway/src/gateway_app.cpp` | AES-128-GCM auth, monotonic SEQ, `CommandManager` supersession, GPIO26 readback check existed. | `CommandManager::trimHistoryIfNeeded()` erased `records_.begin()` even when active (`QUEUED` / `RETRY_PENDING` / `SENT_AWAITING_ACK`) once `> 64` entries accumulated, silently dropping live commands; active queue full error not surfaced cleanly. | Single mixed `records_` vector for active & completed items. | `command_manager.h/.cpp`, `gateway_mesh.cpp`, `gateway_app.cpp` (+ Arduino mirror) | **NATIVE TEST VERIFIED** (`test_phase6_command_manager_active_queue_and_history_separation`, `test_relay_command_reliability` 10/10, `test_phase3` 4/4, `test_m1_reboot_resync` 3/3). | Live multi-hop ON/OFF switch verification and multimeter/load observation (under qualified supervision). |
| **Heartbeat, Offline/Recovery Alerts** | `pole/src/pole_mesh_node.cpp`, `shared/src/offline_monitor.cpp`, `gateway/src/pole_registry_store.cpp` | Periodic Heartbeat, child-health tracking (`kMaxTrackedChildren=16`), grace on parent loss, single offline/recovery transition alerts, prior-heartbeat gate. | Verified intact; no structural bug found in core state machine (`4/4` `test_phase4` passing). | N/A | None required beyond Active-only parent forwarding fix (`pole_mesh_node.cpp`). | **NATIVE TEST VERIFIED** (`test_phase4` 4/4, `test_three_phase_and_reliability` 5/5). | Extended bench soak test for 2-hop/3-hop heartbeat & offline alert timing. |
| **Three-Phase ZMPT101B Telemetry** | `pole/src/zmpt_sensor.cpp`, `shared/src/mesh_protocol.cpp`, `shared/src/pole_registry.cpp` | Non-blocking interleaved ADC1 sampling (`R=34, Y=35, B=32`), default `UNCALIBRATED`, 34B legacy & 49B v1 extension heartbeat, independent storage. | No source defect found; sensors intentionally remain `UNCALIBRATED` until electrician-supervised RMS calibration. | N/A | None required. | **NATIVE TEST VERIFIED** (`test_phase4`, `test_three_phase_and_reliability`). | Electrical verification of isolated 0–3.3V conditioning and per-phase R/Y/B calibration constants. |
| **Time Sync, Schedule & Power-Failure Recovery** | `pole/src/pole_mesh_node.cpp`, `pole/src/pole_scheduler.cpp`, `pole/src/main.cpp` | NTP gate (`timeValid`), schedule SEQ monotonicity, encrypted `SCHEDULE_ACK`, NVS persistence of state/SEQ/schedule/desiredRelay. | **SOURCE BUG CONFIRMED:** `PoleMeshNode::restorePersistedState()` ignored return value of `relay_.applyCommand(...)`, masking boot GPIO readback / config failure. | Discarded `RelayApplyResult` inside `restorePersistedState()`. | `pole_mesh_node.h/.cpp`, `pole/src/main.cpp` (+ Arduino mirror) | **NATIVE TEST VERIFIED** (`test_phase9_boot_relay_restore_failure_keeps_unknown`, `test_phase4`). | Power-cycle Pole NVS test checking restored `DesiredRelay`, `RelayBootRestore`, schedule & SEQ. |
| **Telegram Menus, Wi-Fi, Pagination & UTF-8 Marathi Support** | `shared/src/telegram_paginator.cpp`, `gateway/src/telegram_router.cpp`, `gateway/src/telegram_service.cpp`, `shared/src/pole_registry.cpp` | 100-button cap, callback dedup (`24`), Wi-Fi update queue, secret redaction implemented. | **SOURCE BUG CONFIRMED:** `splitMessageText()` split at raw byte offsets (could split multi-byte UTF-8 Devanagari mid-character and search up to `pos + limit`); `char lbl[64]` buffers in `telegram_router.cpp` and `OutboundNotice::text[256]` truncated UTF-8 Marathi names mid-codepoint; `kMaxPoleNameLen=32` checked raw bytes instead of UTF-8 characters. | Byte-indexed splitting & fixed narrow `char` arrays instead of UTF-8 boundary-aware helpers. | `telegram_paginator.h/.cpp`, `pole_registry.h/.cpp`, `telegram_router.cpp`, `telegram_service.h/.cpp` (+ Arduino mirror) | **NATIVE TEST VERIFIED** (`test_phase10_utf8_marathi_splitting_and_registry_limits`, `test_phase1` 5/5). | Live Telegram test with real Marathi Pole names, menu callbacks, and Wi-Fi credential change. |
| **OTA & Physical Board Profile** | `shared/src/ota_protocol.cpp`, `shared/src/ota_boot_validator.cpp`, `gateway/src/gateway_ota.cpp`, `pole/src/pole_ota_receiver.cpp` | Magic/chipId/SHA-256 validation, boot validation, rollback detection, multi-hop OTA chunking verified. | Physical Gateway ESP32-S3 flash/PSRAM variant (`N8` vs `N16R8`) still unconfirmed; default Arduino `esp32:esp32:esp32s3` 4MB/1.2MB partition overflows (`1,827,424 B > 1,310,720 B`), requiring an 8MB/16MB partition once confirmed. | Unconfirmed physical hardware module variant (`HW-01`). | None (OTA code intact; blocker documented). | **NATIVE TEST VERIFIED** (`test_phase5` 7/7, `test_ota_boot_validation` 6/6, `test_ota_chunk_reliability` 6/6); **FIRMWARE BUILD VERIFIED** (`pio` & `arduino-cli` PROVISIONAL `8M/default_8MB`). | Inspect physical ESP32-S3-WROOM shield markings & `esptool flash_id`, then test actual HTTP + LoRa OTA rollouts. |

---

## 4. Gateway TX -> Pole RX Root Cause

### Confirmed Software Defects (SOURCE BUG CONFIRMED -> SOURCE FIX IMPLEMENTED)
1. **`sandeepmistry/LoRa` `0.8.0` `parsePacket()` Side Effects (`LoRa.cpp:219–262`):**
   - When `pole/src/main.cpp` (and `gateway/src/lora_radio.cpp`) called `LoRa.parsePacket()` on every loop while idle (`REG_IRQ_FLAGS` had no `RX_DONE`), `LoRa.parsePacket()` saw `readRegister(REG_OP_MODE) != 0x86`, overwrote `REG_FIFO_ADDR_PTR = 0`, and switched `REG_OP_MODE` from `MODE_RX_CONTINUOUS (0x85)` into `MODE_RX_SINGLE (0x86)`. In `RX_SINGLE`, the SX1278 stops listening after one preamble timeout and drops to `STDBY (0x81)`, creating RX blind gaps between loops.
   - When a packet *did* arrive (`IRQ_RX_DONE`), `LoRa.parsePacket()` executed `idle()` (dropping SX1278 into `STDBY 0x81`), and `pole/src/main.cpp` did NOT call `LoRa.receive()` at the end of the RX loop (`gateway/src/lora_radio.cpp` also omitted `LoRa.receive()` in `receiveFrame()`).
   - `LoRa.parsePacket()` cleared `REG_IRQ_FLAGS` before returning `0` on `IRQ_PAYLOAD_CRC_ERROR (0x20)`, silently discarding hardware CRC errors without incrementing any counter.
2. **Historical Log & `-164 dBm` Investigation:**
   - The owner's historical log (`[PoleLoRa] WARNING: Raw RX frame decode failed (bytes=9, rssi=-164, snr=0.00, total_fail=4)` without `id=%s` prefix) predates commit `72639ca` (where `pole/src/main.cpp:1201` logs `[PoleLoRa] id=%s WARNING:...`).
   - In `sandeepmistry/LoRa` `0.8.0` at `433 MHz` (`RSSI_OFFSET_LF_PORT = 164`), `packetRssi()` returns `readRegister(REG_PKT_RSSI_VALUE) - 164` and `packetSnr()` returns `(int8_t)readRegister(REG_PKT_SNR_VALUE) * 0.25`. Therefore `rssi=-164, snr=0.00` occurs directly when `REG_PKT_RSSI_VALUE == 0x00` and `REG_PKT_SNR_VALUE == 0x00` (e.g., spurious/stale FIFO read or SPI MISO reading zeroes rather than a real RF reception).
3. **Repairs Implemented:**
   - Added portable [`sx1278_rx_diag.h`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/sx1278_rx_diag.h), [`sx1278_rx_diag.cpp`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/sx1278_rx_diag.cpp), and [`arduino_lora_rx_bus.h`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/arduino_lora_rx_bus.h) used identically by [`main.cpp`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp) and [`lora_radio.cpp`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/lora_radio.cpp):
     - Reads `REG_VERSION (0x42)`, `REG_OP_MODE (0x01)`, `REG_IRQ_FLAGS (0x12)`, `REG_RX_NB_BYTES (0x13)`, `REG_FIFO_RX_CURRENT_ADDR (0x10)`, `REG_PKT_RSSI_VALUE (0x1A)`, `REG_PKT_SNR_VALUE (0x19)` BEFORE clearing IRQ flags or calling `parsePacket()`.
     - Rejects SPI faults (`REG_VERSION != 0x12`), captures & counts hardware `PAYLOAD_CRC_ERROR (0x20)` IRQs before clearing only RX IRQ bits, never invokes `LoRa.parsePacket()` when `RX_DONE (0x40)` is absent, restores `MODE_RX_CONTINUOUS (0x85)` on mode drift and immediately after draining FIFO, bounds reads against `available() > 0` and `read() < 0`, and never promotes zero-byte (`parsePacket <= 0`) or truncated SPI/FIFO reads (`bytesActuallyRead < boundedExpectedBytes`) as valid frames.
   - Added [`decodePacketDetailed()`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/mesh_protocol.cpp) + `PacketDecodeStatus` (`NULL_OR_ZERO_LEN`, `TOO_SHORT`, `TOO_LONG`, `INVALID_MAGIC`, `WRONG_PROTOCOL_VERSION`, `WRONG_PAYLOAD_LEN`, `CRC16_FAIL`) and [`getProtocolCompatInfo()`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/mesh_protocol.cpp) (`43B + 4B + 2B = 49B` Gateway Beacon, `kProtocolVersion=2`, `MAX_MSG=0x13`, `HB=34/49B`, `ENV_HDR=3B`, `AES=16/12/16B`).
   - Added all requested Phase 2B/2C/2D fields to [`formatPoleLoraDiagLine()`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/pole_mesh_node.cpp) and [`formatGatewayLoraDiagLine()`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/config_store.cpp) including distinct `wrong_protocol_version_count` and `last_beacon_sequence` / `last_beacon_tx_timestamp` / `last_beacon_tx_status` (`SHOW_LORA_DIAG` / `SHOW_CONFIG`).

---

## 5. Pole Parent-Selection and Multi-Hop Root Cause

- **SOURCE BUG CONFIRMED:** In baseline [`pole_mesh_node.cpp`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/pole_mesh_node.cpp):
  1. `POLE_BEACON` RX ingested any neighbor into `NeighborTable` without checking `bp.regState == RegStateWire::ACTIVE`.
  2. `PoleMeshNode::enqueueBeacon()` transmitted `POLE_BEACON` regardless of `regState_`, allowing PENDING or DELETED Poles to advertise themselves as parents.
  3. `PoleMeshNode::forwardUpstream()` and `forwardDownstream()` forwarded third-party traffic even when `regState_ != RegStateWire::ACTIVE`.
  4. `PoleMeshNode::tick()` stamped `lastBeaconMs_` even while PENDING, delaying first `POLE_BEACON` after activation.
- **SOURCE FIX IMPLEMENTED:**
  - Enforced `regState_ == ACTIVE` on `enqueueBeacon()`, `forwardUpstream()`, and `forwardDownstream()` (while still allowing a `PENDING` Pole to receive Gateway/Active beacons and enqueue its own `DISCOVERY_REPORT`), incremented `forwardedBlockedNonActiveCount_` when blocking, rejected non-`ACTIVE` `POLE_BEACON` frames in `onReceivePacket()` with `ineligibleParentRejectCount_`, added `NeighborTable::removeNeighbor()` + ancestor loop walk in [`link_quality.cpp`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/link_quality.cpp), triggered immediate `evaluateParents()` failover if an active parent transitions non-ACTIVE, and reset `lastBeaconMs_ = 0` upon transition to `ACTIVE`.
- **NATIVE TEST VERIFIED:** Verified by `test_phase3_active_only_parent_eligibility_forwarding_and_cycles` (`test_full_system_repair`) and updated `test_phase2` / `test_discovery_regression`.

---

## 6. Discovery and Registration Root Cause

- Multi-hop discovery requires the intermediate Pole to be `ACTIVE` (registered + activated by `ROUTE_ASSIGN`), whereas direct `PENDING` Poles discover Gateway immediately and upstream `DISCOVERY_REPORT` reaches Gateway without creating duplicate `PoleRecord` entries or auto-activating `DELETED` Poles (`redetectedAfterDelete` preserved).
- Prior tests (`test_phase2`, `test_discovery_regression`, `test_phase3`, `test_relay_command_reliability`) assumed unregistered/PENDING Poles could act as forwarding parents; those 4 test suites were updated and now enforce the Active-only rule while validating multi-hop discovery and relay control.

---

## 7. Route Assignment End-to-End Reliability

- **SOURCE BUG CONFIRMED:** `ROUTE_ASSIGN` was strictly fire-and-forget at Gateway (`gateway_mesh.cpp`), lacked any destination confirmation ACK, ignored `pendingRouteAssigns_.enqueue()` boolean return on queue saturation, dropped entries on `buildRouteAssignPacket()` failure after `popNextReady()`, lost unresolved route assignments on reboot, and emitted Telegram text implying the Pole had joined upon Registry save alone.
- **SOURCE FIX IMPLEMENTED:**
  - Added `MeshMsgType::ROUTE_ASSIGN_ACK (0x13)` and `RouteAssignAckPayload` (`23B`) in [`mesh_protocol.h`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/mesh_protocol.h) & [`mesh_protocol.cpp`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/mesh_protocol.cpp).
  - Pole [`pole_mesh_node.cpp`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/pole_mesh_node.cpp) validates `regState`, applies state, and sends high-priority `ROUTE_ASSIGN_ACK` upstream with `routeEpoch`, `appliedRegState`, `appliedParentId`, `hopCount`, and `routeApplyOk`.
  - Hardened [`PendingRouteAssignQueue`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/gateway_reliability.cpp) with capacity/retry/build-failure/ACK-confirm/timeout counters, `reportBuildFailure()` retention, `trackAwaitingAck()`, `confirmAck()`, and `pollAckTimeouts()` retry (`kMaxAckTimeouts=2`).
  - Added persisted `RouteAssignStatus` lifecycle (`NONE`, `QUEUED`, `LOCAL_TX_OK`, `LOCAL_TX_FAIL`, `DESTINATION_CONFIRMED`, `TIMED_OUT`, `QUEUE_FULL_REJECTED`, `BUILD_FAILED`) + `pendingRouteAssignUnresolved` reboot restoration + fair round-robin scheduling with commands in [`gateway_mesh.cpp`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_mesh.cpp) and accurate Registry vs local-TX vs destination-ACK wording in [`gateway_app.cpp`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_app.cpp).

---

## 8. Telegram Pending Notice Reliability

- **SOURCE BUG CONFIRMED:** [`gateway_mesh.cpp`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_mesh.cpp) called `markPendingNotified()` / `markRedetectNotified()` as soon as FreeRTOS `enqueueNotice()` succeeded; [`telegram_service.cpp`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/telegram_service.cpp) returned early before draining `noticeQueue_` whenever Wi-Fi or Telegram `getMe()` verification was offline, and dropped retries permanently after 3 attempts; `PoleRegistryStore` did not persist notification state.
- **SOURCE FIX IMPLEMENTED:**
  - Separated `pendingNoticeQueued`, `pendingNoticeDeliveryAttempted`, `pendingNoticeDelivered`, `pendingNoticeLastFailure`, `pendingNoticeRetryCount` (and mirroring `redetectNotice*` fields) in [`pole_registry.h`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/pole_registry.h), persisted in `mscb_poles.json` via [`pole_registry_store.cpp`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/pole_registry_store.cpp) (resetting RAM-only `pendingNoticeQueued=false` on boot and re-queueing undelivered Pending/Redetect notices in `GatewayMesh::begin()`).
  - Updated `TelegramService` to drain `noticeQueue_` while Wi-Fi/API is offline (`drainNoticesWhileOffline`), record exact failure reasons (`WIFI_DOWN`, `TELEGRAM_API_UNVERIFIED`, `TELEGRAM_SEND_FAILED`), retry undelivered Pending/Redetect notices indefinitely with capped backoff (`10s -> 20s -> 40s`), deduplicate retries by `(type, poleId)`, and persist `pendingNoticeDelivered=true` ONLY upon confirmed Bot API send without duplicate spam afterward.

---

## 9. Relay Command and ACK Root Cause

- Physical relay failure reports on hardware stem from radio/parent connectivity (`ROUTE_ASSIGN` / `POLE_BEACON` / SX1278 RX state fixes above) combined with NVS/key/polarity prerequisites (`KEY_FINGERPRINT` match + `NonceManager` + owner-locked `ACTIVE_HIGH` GPIO26 readback).
- Gateway now handles route assignment and relay command dispatches in alternating round-robin turns in `GatewayMesh::poll()`, validates `ack.poleId == pkt.originId`, verifies AES-GCM, SEQ monotonicity, and GPIO26 readback before marking `CONFIRMED_ON` / `CONFIRMED_OFF`. **Do not claim lamp illumination solely from GPIO26 readback; relay contacts and mains lamp load require separate physical inspection.**

---

## 10. Command Supersession and Queue-Capacity Findings

- **SOURCE BUG CONFIRMED:** [`CommandManager::trimHistoryIfNeeded()`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/command_manager.cpp) previously erased `records_.begin()` even if it held `QUEUED`, `RETRY_PENDING`, or `SENT_AWAITING_ACK` entries whenever `records_.size() > 64`.
- **SOURCE FIX IMPLEMENTED:** Separated `activeRecords_` (bounded by `kMaxActiveCommands = 64`) from `historyRecords_` (bounded by `kMaxHistoryEntries = 64`). Supersession moves superseded active records to `historyRecords_` without allocating extra active slots; queue overflow rejects excess new targets explicitly (`rejectedQueueFullCount`, `rejectedPoleIds`, user-visible rejection notice in `GatewayMesh::enqueueRelayCommands` & `GatewayApp`) without evicting any active command or mutating SEQ for rejected targets.
- **NATIVE TEST VERIFIED:** Verified by `test_phase6_command_manager_active_queue_and_history_separation`, `test_relay_command_reliability` (`10/10`), and `test_phase3` (`4/4`).

---

## 11. Heartbeat, Offline, and Recovery Root Cause

- Reviewed [`offline_monitor.cpp`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/offline_monitor.cpp), `PoleMeshNode::evaluateChildHealth()`, and `PoleRegistryStore::onHeartbeat()`: default timeouts (`45s` child / `90s` offline with prior-heartbeat guard), parent-failure descendant grace, single-transition offline/recovery notifications, and per-Pole tracking remain intact and pass all tests (`test_phase4` 4/4, `test_three_phase_and_reliability` 5/5). Upstream indirect heartbeats benefit directly from the Active-only forwarding and SX1278 continuous-RX fixes.

---

## 12. R/Y/B Voltage Telemetry Findings

- [`zmpt_sensor.cpp`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/zmpt_sensor.cpp) maintains independent non-blocking interleaved sampling on `R=GPIO34`, `Y=GPIO35`, `B=GPIO32`, keeps all phases `UNCALIBRATED` by default, rejects out-of-range/disconnected windows, encodes both 34B legacy and 49B v1 three-phase heartbeats cleanly, stores each phase independently in `PoleRegistry` / LittleFS, and displays last-known values only as historical for offline poles (`test_phase4` & `test_three_phase_and_reliability`). Physical ADC divider/op-amp clamping (`0–3.3V` max) and AC calibration remain hardware tasks for a qualified electrician.

---

## 13. Time Sync and Power-Failure Restore Findings

- **SOURCE BUG CONFIRMED:** [`PoleMeshNode::restorePersistedState()`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/pole_mesh_node.cpp) discarded the `RelayApplyResult` returned by `relay_.applyCommand(...)`, silently leaving `desiredRelayOn_` set even if GPIO26 readback failed on boot.
- **SOURCE FIX IMPLEMENTED:** Checked `res.execStatus`: on failure, sets `bootRelayRestoreFailed_ = true`, records explicit `bootRelayRestoreReason_` (`GPIO_READBACK_MISMATCH` / `RELAY_UNCONFIGURED` / `INVALID_GPIO`), clears `desiredRelayOn_ = -1` while `relay_.currentState()` remains `UNKNOWN`, and surfaces `relay_boot_restore=FAILED(...)` on boot banner and `SHOW_CONFIG` in [`pole/src/main.cpp`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp).
- **NATIVE TEST VERIFIED:** Verified by `test_phase9_boot_relay_restore_failure_keeps_unknown`.

---

## 14. OTA Readiness

- OTA chunking, SHA-256 verification, ESP chip-ID checking, `OtaBootValidator` rollback handling, and Telegram OTA menus remain verified (`test_phase5` 7/7, `test_ota_boot_validation` 6/6, `test_ota_chunk_reliability` 6/6).
- **Blocker (`HW-01`):** Gateway physical ESP32-S3-WROOM variant (`N8` vs `N16R8`) is unconfirmed; DO NOT upload with guessed flash/PSRAM profile. Default Arduino `esp32:esp32:esp32s3` 4MB/1.2MB partition overflows Gateway sketch text (`1,827,424 B > 1,310,720 B`), whereas 8MB/3MB partition (`FlashSize=8M,PartitionScheme=default_8MB`, PROVISIONAL) compiles cleanly (`54%` flash).

---

## 15. Native Test Output

Command: `& "$env:USERPROFILE\.platformio\penv\Scripts\pio.exe" test -e native` (executed after final source and test edits):

- **Total Suites:** `15` (`15 PASSED`, `0 ERRORED`)
- **Total Test Cases:** `90 test cases: 90 succeeded in 00:01:45.201` (Exit Code: `0`)
  - `test_beacon_rx_diag` (`9` cases): `PASSED` (`11.531s`)
  - `test_discovery_regression` (`8` cases; updated `test_indirect_2hop_and_3hop_discovery_preserving_origin_and_dest` to activate `P1` & `P2` via `ROUTE_ASSIGN` per Phase 3 Active-only parent rule and assert `PENDING` cannot parent): `PASSED` (`7.999s`)
  - `test_full_system_repair` (`7` new cases covering Phases 2, 3, 4, 5, 6, 9, 10): `PASSED` (`10.387s`)
  - `test_gateway_serial_diag` (`5` cases): `PASSED` (`7.515s`)
  - `test_m1_reboot_resync` (`3` cases): `PASSED` (`4.519s`)
  - `test_ota_boot_validation` (`6` cases): `PASSED` (`6.030s`)
  - `test_ota_chunk_reliability` (`6` cases): `PASSED` (`6.566s`)
  - `test_phase1` (`5` cases): `PASSED` (`4.587s`)
  - `test_phase2` (`4` cases; updated `test_multihop_mesh_3_levels_bidirectional_and_route_recovery` and `test_dedup_and_ttl_loop_prevention` for Phase 3 Active-only parent/forwarder rule): `PASSED` (`6.746s`)
  - `test_phase3` (`4` cases; updated `test_latest_command_supersession_replay_rejection_and_end_to_end_ack` to activate intermediate `P1`/`P2`): `PASSED` (`6.392s`)
  - `test_phase4` (`4` cases): `PASSED` (`7.358s`)
  - `test_phase5` (`7` cases): `PASSED` (`7.041s`)
  - `test_relay_command_reliability` (`10` cases; updated 3 multi-hop tests to activate parent/forwarding nodes per Phase 3 rule): `PASSED` (`6.733s`)
  - `test_security_nonce` (`7` cases): `PASSED` (`4.792s`)
  - `test_three_phase_and_reliability` (`5` cases): `PASSED` (`7.005s`)

---

## 16. PlatformIO Build Output

Executed after final source edits (`MSCB_Arduino_IDE` parity sync afterward modified only Arduino mirror files):

- **`pio run -e pole_esp32`** (`esp32dev`, `espressif32 @ 8.0.0`, `framework-arduinoespressif32 3.3.12`):
  - **Result:** `SUCCESS` (`00:01:44.680`, Exit Code `0`)
  - **RAM:** `7.1%` (`23,276 B` / `327,680 B`)
  - **Flash:** `30.4%` (`398,148 B` / `1,310,720 B`)
- **`pio run -e gateway_esp32s3`** (`esp32-s3-devkitc-1`, `espressif32 @ 8.0.0`, `ArduinoJson 6.x`, `LoRa 0.8.0`, `UniversalTelegramBot 1.3.0`):
  - **Result:** `SUCCESS` (`00:03:57.591`, Exit Code `0`)
  - **RAM:** `15.7%` (`51,368 B` / `327,680 B`)
  - **Flash:** `39.0%` (`1,303,269 B` / `3,342,336 B`)
- **Compiler Warnings:** Zero warnings in any modified/added repository source files; only pre-existing `sandeepmistry/LoRa 0.8.0` `B111`/`B1000` deprecation warnings and GCC 14.2 `-Warray-bounds` on fixed-size stack array sort in pre-existing `NeighborTable::copySortedCandidates`.

---

## 17. Arduino IDE Compile Output

Compiler: `C:\Program Files\Arduino IDE\resources\app\lib\backend\resources\arduino-cli.exe` (`esp32:esp32 @ 4.0.0`, `LoRa @ 0.8.0`, `ArduinoJson @ 7.4.3`, `UniversalTelegramBot @ 1.3.0`):

1. **Pole Sketch (`MSCB_Arduino_IDE\Pole\MSCB_Pole`):**
   - Command: `arduino-cli compile --fqbn esp32:esp32:esp32 "MSCB_Arduino_IDE\Pole\MSCB_Pole"`
   - **Result:** `EXIT 0` (`2m44s`) — Sketch uses `477,625 B` (`36%` of `1,310,720 B`), dynamic memory `24,384 B` (`7%` of `327,680 B`).
2. **Gateway Sketch (`MSCB_Arduino_IDE\Gateway\MSCB_Gateway`):**
   - Default `esp32:esp32:esp32s3` (`4MB`, `1.2MB` app): compiled/assembled C++ cleanly, failed final size check (`1,827,424 B` = `139%` > `1,310,720 B` max).
   - **PROVISIONAL** `esp32:esp32:esp32s3:FlashSize=8M,PartitionScheme=default_8MB`: **EXIT 0** (`2m12s` after warm cache) — Sketch uses `1,827,472 B` (`54%` of `3,342,336 B`), dynamic memory `70,812 B` (`21%` of `327,680 B`). *Do not upload to physical board until physical ESP32-S3-WROOM module flash/PSRAM (`HW-01`) is confirmed.*

---

## 18. Dual-Tree Parity Output

Command: `python scripts/check_dual_tree_parity.py` (executed after final Arduino mirror restoration):

- `Dual-tree parity check: 94 file pairs inspected`
  - `Exact matches      : 87`
  - `Known intentional  : 7` (`secure_mesh.cpp` x2 Arduino software AES-GCM fallback, `app_config.h` `../secrets.h` lookup, `secrets.h.example` / `pole_secrets.h.example` sketch-root placement, `MSCB_Gateway.ino` / `MSCB_Pole.ino` `[normalized exact match]`)
- **Result:** Exit Code `0`.

---

## 19. Physical Hardware Blockers

The following items **CANNOT** be solved in firmware and must be physically verified by the owner/electrician before claiming field readiness (**NOT YET VERIFIED**):

1. **`HW-01` Gateway ESP32-S3-WROOM Variant:** Inspect module shield markings & run `esptool flash_id` to confirm exact Flash size (`8MB` vs `16MB`) and PSRAM type (`None` vs `OPI PSRAM`) before selecting the Arduino IDE upload board/partition/PSRAM menu.
2. **Gateway ↔ RA-02 Jumper & Power Integrity:** Physically verify continuity & pin mapping (`NSS=10, RST=14, DIO0=2, SCK=12, MISO=13, MOSI=11`), clean `3.3V` supply capable of `>120 mA` peak TX bursts at `20 dBm`, common GND, solder joints, and attached 433 MHz antenna.
3. **Pole ↔ RA-02 Jumper & Power Integrity:** Physically verify continuity (`NSS=5, RST=14, DIO0=2, SCK=18, MISO=19, MOSI=23`), `3.3V` rail stability, common GND, solder joints, and 433 MHz antenna. (If `REG_VERSION != 0x12` or `REG_PKT_RSSI_VALUE == 0x00` / `-164 dBm`, inspect MISO/SCK/NSS wiring & `3.3V` supply first.)
4. **Provisioned Secrets & Matching AES-128 Key:** Confirm `secrets.h` / `pole_secrets.h` or Serial NVS provisioning holds matching `32-hex` AES key (`KEY_FINGERPRINT` must match identically on Gateway and every Pole).
5. **Electrical Safety (ZMPT101B & Mains Relay):** Verify 5V ZMPT modules are never connected directly above `3.3V` into GPIO34/35/32, verify R/Y/B calibration factors with isolated measurements, and verify mains relay contacts & lamp load separately under a qualified electrician.

---

## 20. Exact Next Bench-Test Procedure and Expected Serial Outputs

1. **Pre-Flash Hardware Check (Unpowered):** Verify multimeter continuity for all Gateway and Pole RA-02 pins, 433 MHz antennas attached on both boards, common GND, dedicated `3.3V` rail, and disconnect mains from relay & ZMPT101B during initial LoRa bench testing.
2. **Flash Matching Firmware:** Flash Gateway only *after* confirming `HW-01` flash/PSRAM profile; flash Pole using `esp32dev` / `esp32:esp32:esp32`.
3. **Inspect Boot Banners & Diagnostics via Serial (`115200` baud):**
   - **Gateway Serial (`SHOW_LORA_DIAG` / `SHOW_CONFIG`):**
     - Expect `[LoRa] LoRa.begin() SUCCESS -> Ready: freq=433000000 Hz SF7 BW=125000 Hz CR=4/5 Preamble=8 CRC=ON TX=20 dBm Sync=0x12`
     - Expect `[GatewayLoraDiag] fw_version=5.0.0-phase5 protocol_version=2 ... gateway_lora_ready=YES ... gateway_normal_loop_active=YES ... gw_REG_VERSION=0x12 gw_REG_OP_MODE=0x85`
     - Expect `beacon_tx_ok` incrementing every ~4s and `last_beacon_tx_status=LOCAL_TX_SUCCEEDED`.
   - **Pole Serial (`SHOW_LORA_DIAG` / `SHOW_CONFIG`):**
     - Expect `[PoleLoRa] Ready: freq=433000000 Hz ...`
     - Expect `[PoleLoraDiag] pole_id=... fw_version=5.0.0-phase5 protocol_version=2 ... REG_VERSION=0x12 REG_OP_MODE=0x85 ... packet_decode_ok>=1 gateway_beacon_valid_count>=1 parent=GATEWAY`.
     - If any RX fault persists on bench, `[PoleLoRa]` will identify the exact failing stage (`SPI_VERSION_MISMATCH`, `CRC_ERROR_IRQ`, `TRUNCATED_FIFO_READ`, `WRONG_PROTOCOL_VERSION`, `INVALID_MAGIC`, `WRONG_PAYLOAD_LEN`, or `CRC16_FAIL`) together with raw `REG_VERSION`, `REG_OP_MODE`, `REG_IRQ_FLAGS`, `REG_RX_NB_BYTES`, and `raw_rssi_register`.
4. **End-to-End Discovery -> Route Activation -> Relay Check:**
   - Observe `[Mesh] NEW_PENDING Pole=<ID>` on Gateway -> Telegram alert `New Pole Detected (Pending Registration)` -> Admin taps **Review & Register** -> enters Name/Location/Parent.
   - Observe `[Mesh] ROUTE_ASSIGN_ACK rx: pole=<ID> state=1 ... apply=CONFIRMED` on Gateway -> Telegram `Route Assignment DESTINATION_CONFIRMED`.
   - Provision matching AES-128 key via `SET_MESH_KEY <32hex>` on Gateway and Pole -> compare `KEY_FINGERPRINT` (`SHOW_CONFIG`).
   - Send ON / OFF from Telegram -> verify `Confirmed ON` / `Confirmed OFF` (`GPIO26 readback verified`).
