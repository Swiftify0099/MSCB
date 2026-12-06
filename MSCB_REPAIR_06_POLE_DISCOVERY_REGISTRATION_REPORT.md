# MSCB — REPAIR 06: GATEWAY–POLE LORA DISCOVERY & AUTO-REGISTRATION REPORT

**Date:** 2026-12-06  
**Repository:** `Swiftify0099/MSCB` (`c:\Users\panka\OneDrive\Desktop\MSCB`)  
**Branch:** `main`  
**Starting Commit Noted in Request:** `20a53c575a363d05517ba0822fa404867f622480` *(External commits `57bf38a` and `166c0e8` occurred outside the agent during execution; the agent performed zero Git commit/push/reset/checkout operations.)*  
**Hardware Flashed:** **NO**  
**Physical RF / Mains / Relay Testing Performed:** **NO**  
**Git Commit / Push Executed by Agent:** **NO**

---

## 1. Exact Root Cause of Pole Detection Failure

1. **Primary Blocker — Gateway LoRa Initialization Blocked by ESP32-S3 GPIO Conflicts:**
   - The previous Gateway mapping (`kSuppliedGatewayLoraPins`: `NSS=5, RST=14, DIO0=2, SCK=18, MISO=19, MOSI=23`) assigned `MOSI` to `GPIO 23` (excluded from `SOC_GPIO_VALID_GPIO_MASK` on ESP32-S3 — non-existent silicon pad) and `MISO` to `GPIO 19` (colliding with ESP32-S3 Native USB `D-` when `ARDUINO_USB_MODE=1`).
   - `LoraRadio::begin()` validated the pins, set `LoraInitStatus::PIN_CONFLICT`, and skipped `SPI.begin()` / `LoRa.begin()`.
   - Because `GatewayMesh::poll()` returns immediately when `!radio_.isReady()`, the Gateway never transmitted `GATEWAY_BEACON` and never polled `radio_.receiveFrame()`, so no Pole could discover the Gateway or submit a `DISCOVERY_REPORT`.
   - Compounding this, `GatewayApp::evaluateGatewayBootValidation()` previously set `checks.radioRequired = (loraRadio_.status() != LoraInitStatus::PIN_CONFLICT)`, which exempted the Gateway's trial-boot health check from requiring an initialized LoRa radio whenever a pin conflict existed.
2. **Secondary Mismatch — Pole `DIO0` Pin Discrepancy (`GPIO 2` vs EasyEDA `GPIO 33`):**
   - `pole/include/pole_pins.h` defaulted `POLE_LORA_DIO0` to `2` instead of the owner-supplied EasyEDA schematic connection `GPIO 33` (and `GPIO 2` on classic ESP32 DevKit is a boot-strapping + onboard LED pin).
3. **Hardening Findings in Discovery, Persistence, and Telemetry:**
   - `GatewayMesh::handleIncomingPacket()` decoded `DISCOVERY_REPORT` without explicitly verifying `rpt.poleId == pkt.originId && rpt.poleId > mesh::kGatewayNodeId`.
   - `GatewayMesh::enqueueNotice()` ignored `xQueueSend()` failure, and `markPendingNotified()` / `markRedetectNotified()` were called before verifying queue insertion succeeded.
   - `PoleRegistryStore` ignored `saveToFlashLocked()` failures on `onDiscoveryReport()`, `registerPendingPole()`, `deletePole()`, `restoreDeletedPole()`, `reregisterDeletedPole()`, and `setPoleSchedule()`, risking reporting volatile changes as permanently saved.
   - `PoleMeshNode::enqueueDiscoveryReport()` used low-priority queue capacity (`kMaxTxQueueSize - 4`), allowing low-priority traffic (`POLE_BEACON` / routine forwards) to fill the non-reserved queue ahead of a pending discovery transition.

---

## 2. Gateway Pin Mapping Before and After

Adopted in [gateway_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_pins.h) (`hardware::kGatewayLoraPins`) and [GATEWAY_LORA_PIN_PROPOSAL.md](file:///c:/Users/panka/OneDrive/Desktop/MSCB/GATEWAY_LORA_PIN_PROPOSAL.md):

| SX1278 RA-02 Signal | Previous GPIO (`kSuppliedGatewayLoraPins`) | New GPIO (`kGatewayLoraPins`) | Physical Wire Action Required | ESP32-S3 Verification |
|---|---:|---:|---|---|
| `NSS / CS` | `GPIO 5` | **`GPIO 10`** | **Move GPIO 5 → GPIO 10** | Valid GPIO; native `esp32s3` FSPI `SS` (`pins_arduino.h`) |
| `RESET` | `GPIO 14` | **`GPIO 14`** | Keep on `GPIO 14` | Valid GPIO; outside `22–25` & `26–37` |
| `DIO0` | `GPIO 2` | **`GPIO 2`** | Keep on `GPIO 2` | Valid GPIO (`ADC1_CH1`); **non-strapping on ESP32-S3** |
| `SCK` | `GPIO 18` | **`GPIO 12`** | **Move GPIO 18 → GPIO 12** | Valid GPIO; native `esp32s3` FSPI `SCK` (`pins_arduino.h`) |
| `MISO` | `GPIO 19` *(USB D-)* | **`GPIO 13`** | **Move GPIO 19 → GPIO 13** | Valid GPIO; native `esp32s3` FSPI `MISO` (`pins_arduino.h`) |
| `MOSI` | `GPIO 23` *(unbonded)* | **`GPIO 11`** | **Move GPIO 23 → GPIO 11** | Valid GPIO; native `esp32s3` FSPI `MOSI` (`pins_arduino.h`) |
| `VCC` | `3.3V` | **`3.3V`** | Keep on `3.3V` only | Never connect `5V` |
| `GND` | `GND` | **`Common GND`** | Keep common ground | Common ground |

- `kSuppliedGatewayLoraPins` (`{5, 14, 2, 18, 19, 23}`) is retained solely as a deprecated reference constant so negative regression tests continue asserting that `GPIO 19` and `GPIO 23` are rejected; `LoraRadio::begin()` uses `hardware::kGatewayLoraPins` exclusively.
- Selected board configuration in [platformio.ini](file:///c:/Users/panka/OneDrive/Desktop/MSCB/platformio.ini) (`esp32-s3-devkitc-1`, `ARDUINO_USB_MODE=1`, `default_8MB.csv`, `qio_qspi`) was **not** silently changed.

---

## 3. Pole EasyEDA Mapping and Code Comparison

*(Note: No EasyEDA image/schematic file is stored inside the repository; comparison is against the extracted EasyEDA net connections provided in the Repair 06 specification.)*

| RA-02 Signal | EasyEDA Schematic | Previous `pole_pins.h` | Updated `pole_pins.h` | Status |
|---|---:|---:|---:|---|
| `NSS / CS` | `GPIO 5` | `5` | `5` | Unchanged — matches |
| `RESET` | `GPIO 14` | `14` | `14` | Unchanged — matches |
| `DIO0` | `GPIO 33` | `2` *(mismatch)* | **`33`** | **Updated to GPIO 33** |
| `SCK` | `GPIO 18` | `18` | `18` | Unchanged — matches |
| `MISO` | `GPIO 19` | `19` | `19` | Unchanged — matches |
| `MOSI` | `GPIO 23` | `23` | `23` | Unchanged — matches |
| `VCC` | `3.3V` | `3.3V` | `3.3V` | 3.3V only |
| `GND` | `Common GND` | `GND` | `GND` | Common GND |

- Unused RA-02 `DIO1`–`DIO5` pins remain unassigned.
- [pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h) remains the single authoritative source (`kConfigurablePoleLoraPins`, verified against `kEasyEdaPoleLoraPins` and `validatePoleLoraPins()`).
- `initPoleLora()` in [pole/src/main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp) logs the complete resolved pin map, validates pins, checks `SPI.begin(...)` return value, calls `LoRa.setPins(...)`, checks `LoRa.begin(433000000L)`, applies locked Repair 04A RF settings unchanged, calls `LoRa.receive()`, and returns `true` only when `LoRa.begin()` succeeds.

---

## 4. Gateway Radio Initialization Changes

In [lora_radio.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/lora_radio.cpp) and [gateway_app.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_app.cpp):

1. `LoraRadio::begin()` consumes `hardware::kGatewayLoraPins` (`10, 14, 2, 12, 13, 11`), logs the resolved pin map and validation result (`PASS`/`FAIL`), and refuses SPI/LoRa access if `validateGatewayLoraPins()` fails (`LoraInitStatus::PIN_CONFLICT`).
2. `SPI.begin(pins.sck, pins.miso, pins.mosi, pins.nss)` return status is explicitly checked (`false` → `LoraInitStatus::RADIO_INIT_FAILED`).
3. `LoRa.setPins()` + `LoRa.begin(rf.frequencyHz)` return status is explicitly checked (`false` → `LoraInitStatus::RADIO_INIT_FAILED`); `LoraInitStatus::READY` is set **only** after `LoRa.begin()` succeeds and all locked RF parameters (`433 MHz, SF7, BW 125 kHz, CR 4/5, Preamble 8, CRC ON, TX 20 dBm, Sync 0x12`) are applied.
4. `GatewayMesh::poll()` transmits `GATEWAY_BEACON` and drains `radio_.receiveFrame()` only while `radio_.isReady()` is `true`.
5. `GatewayApp::evaluateGatewayBootValidation()` now sets `checks.radioRequired = true` unconditionally (removing the `!= PIN_CONFLICT` bypass), and `GatewayApp::begin()` / `[Health]` report hardware health accurately as `DEGRADED/BLOCKED` whenever `loraRadio_.isReady()` is `false`, while still not requiring Wi-Fi, Telegram, or Pole connectivity for local radio readiness.

---

## 5. Pole Receive Path Findings

Verified across [pole/src/main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp), [pole_mesh_node.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/pole_mesh_node.cpp), and [mesh_protocol.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/mesh_protocol.cpp):

- `initPoleLora()` puts the SX1278 in continuous RX via `LoRa.receive()`.
- `loop()` drains `LoRa.parsePacket()`, validates framing and CRC16-CCITT via `mesh::decodePacket()`, and invokes `gNode->onReceivePacket(pkt, rssi, snr, now)`.
- `PoleMeshNode::onReceivePacket()` now verifies `GATEWAY_BEACON` has `originId == kGatewayNodeId`, broadcast/self `nextHopId`, and valid `decodeGatewayBeacon()` payload before updating `NeighborTable::observeBeacon()` and calling `evaluateParents(nowMs)`.
- Parent selection sets `selection_.hasParent`, chooses direct Gateway (`hopCount = 1`) or multi-hop Pole parent (`hopCount = senderHopCount + 1`) by `pathScore` + hysteresis, and arms `discoveryPending_ = true` on initial attachment, parent change, or re-attachment after parent loss.

---

## 6. Discovery Report Flow

Verified across [pole_mesh_node.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/pole_mesh_node.cpp) and [gateway_mesh.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_mesh.cpp):

- `DISCOVERY_REPORT` is sent unencrypted (no AES-128-GCM key required during initial discovery).
- `PoleMeshNode::enqueueDiscoveryReport()` sets `originId = selfId_`, `finalDestId = kGatewayNodeId`, `prevHopId = selfId_`, `nextHopId = selection_.primaryParentId`, `hopCount = 0`, `maxHops = kMaxMeshHops`, and uses `enqueueTx(pkt, discoveryPending_)` so pending discovery transitions can use the 4 reserved high-priority slots under low-priority queue congestion while still failing cleanly and retaining `discoveryPending_ = true` for retry if all `32` queue slots are occupied.
- Intermediate Poles in `forwardUpstream()` preserve `originId` and `finalDestId`, update `prevHopId = selfId_`, `nextHopId = selection_.primaryParentId`, increment `hopCount`, and enforce `hopCount + 1 < maxHops` and `PacketDeduplicator`.
- `PoleMeshNode::setBootEpoch()` seeds `nextPacketId_` across reboots so fresh discovery reports are not falsely deduplicated.
- On the Gateway, `GatewayMesh::handleIncomingPacket()` checks `nextHopId`, `dedup_.seenAndRecord()`, `finalDestId == kGatewayNodeId`, `decodeDiscoveryReport()`, and enforces `rpt.poleId == pkt.originId && rpt.poleId > kGatewayNodeId` before calling `registry_.onDiscoveryReport()` and `sendRouteAssign()`.

---

## 7. Registry Persistence Findings

Verified in [pole_registry_store.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/pole_registry_store.cpp) and [pole_registry.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/pole_registry.cpp):

- Previously, `PoleRegistryStore` ignored the `bool` return value of `saveToFlashLocked()` in every mutation method.
- Updated `saveToFlashLocked()` to check `fsMounted_`, `doc.overflowed()`, `LittleFS.open()`, `written > 0` (with `tmp.flush()`), `LittleFS.remove()`, and `LittleFS.rename()`, incrementing `persistFailCount_` and updating `lastPersistOk_` on any failure.
- `registerPendingPole()`, `deletePole()`, `restoreDeletedPole()`, `reregisterDeletedPole()`, and `setPoleSchedule()` now snapshot `registry_.all()` before mutation and **roll back in-memory state and return `false`** if `saveToFlashLocked()` fails, preventing Telegram from reporting a failed save as permanently saved.
- `onDiscoveryReport()`, `updateRelayFeedback()`, `onHeartbeat()`, and `evaluateOffline()` now log explicit errors and update `persistFailCount_` / `lastPersistSucceeded()` on LittleFS failure.
- Duplicate discovery reports update link metrics (`UPDATED_PENDING` / `UPDATED_ACTIVE`) without creating duplicate records, and `DELETED` Poles retain `PoleRegState::DELETED` (`REDETECTED_DELETED`) with `redetectedAfterDelete = true` and are never auto-activated.

---

## 8. Telegram Notification Findings

Verified in [gateway_mesh.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_mesh.cpp), [telegram_service.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/telegram_service.cpp), and [telegram_router.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/telegram_router.cpp):

- `GatewayMesh::enqueueNotice()` now returns `bool` (`xQueueSend(...) == pdTRUE`), tracking `noticeQueueOkCount_` and `noticeQueueFailCount_`.
- `markPendingNotified()` and `markRedetectNotified()` are called only after `enqueueNotice()` succeeds, ensuring a genuine `NEW_PENDING` Pole emits exactly one `MeshNoticeType::NEW_PENDING_POLE` notice without duplicate alerts on subsequent discovery reports.
- `TelegramService::dispatchMeshNotices()` drains `noticeQueue_`, sends `"New Pole Detected (Pending Registration)"` with Hardware ID, hop reachability, recommended parent, RSSI/SNR/link score, and inline `"Review & Register"` (`pv:<id>`) button to `telegramAdminChatId`, and logs `SENT` vs `SEND_FAILED`.
- Pending Poles appear under `cmd:pending:0` (`Pending Poles (N)`) in `TelegramRouter`.

---

## 9. Files Changed

*(Includes PlatformIO sources, synced Arduino IDE sketches excluding `app_config.h` and `secure_mesh.cpp`, docs, and tests.)*

- **Pole Firmware & Sketch:**
  - [pole/include/pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h)
  - [pole/include/pole_mesh_node.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_mesh_node.h)
  - [pole/src/pole_mesh_node.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/pole_mesh_node.cpp)
  - [pole/src/main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp)
  - [MSCB_Arduino_IDE/Pole/MSCB_Pole/src/pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/Pole/MSCB_Pole/src/pole_pins.h)
  - [MSCB_Arduino_IDE/Pole/MSCB_Pole/src/pole_mesh_node.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/Pole/MSCB_Pole/src/pole_mesh_node.h)
  - [MSCB_Arduino_IDE/Pole/MSCB_Pole/src/pole_mesh_node.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/Pole/MSCB_Pole/src/pole_mesh_node.cpp)
  - [MSCB_Arduino_IDE/Pole/MSCB_Pole/MSCB_Pole.ino](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/Pole/MSCB_Pole/MSCB_Pole.ino)
- **Gateway Firmware & Sketch:**
  - [gateway/include/gateway_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_pins.h)
  - [gateway/src/gateway_pins.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_pins.cpp)
  - [gateway/src/lora_radio.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/lora_radio.cpp)
  - [gateway/src/gateway_app.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_app.cpp)
  - [gateway/include/gateway_mesh.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_mesh.h)
  - [gateway/src/gateway_mesh.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_mesh.cpp)
  - [gateway/include/pole_registry_store.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/pole_registry_store.h)
  - [gateway/src/pole_registry_store.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/pole_registry_store.cpp)
  - [gateway/src/telegram_service.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/telegram_service.cpp)
  - Synced counterparts in `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/` (`gateway_pins.h/cpp`, `lora_radio.cpp`, `gateway_app.cpp`, `gateway_mesh.h/cpp`, `pole_registry_store.h/cpp`, `telegram_service.cpp`)
- **Documentation & Tests:**
  - [GATEWAY_LORA_PIN_PROPOSAL.md](file:///c:/Users/panka/OneDrive/Desktop/MSCB/GATEWAY_LORA_PIN_PROPOSAL.md)
  - [MSCB_Arduino_IDE/GATEWAY_BOARD_CONFIGURATION_REQUIRED.md](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/GATEWAY_BOARD_CONFIGURATION_REQUIRED.md)
  - [MSCB_Arduino_IDE/ARDUINO_IDE_UPLOAD_GUIDE.md](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/ARDUINO_IDE_UPLOAD_GUIDE.md)
  - [test/test_discovery_regression/test_discovery_regression.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/test/test_discovery_regression/test_discovery_regression.cpp)
  - [MSCB_REPAIR_06_POLE_DISCOVERY_REGISTRATION_REPORT.md](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_REPAIR_06_POLE_DISCOVERY_REGISTRATION_REPORT.md)

---

## 10. Tests Added

New regression suite [test_discovery_regression.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/test/test_discovery_regression/test_discovery_regression.cpp) (`6` Unity test cases covering all 23 required checks):

1. `test_gateway_candidate_pins_valid_and_legacy_rejected` — Verifies `kGatewayLoraPins` (`10, 14, 2, 12, 13, 11`) passes with zero issues and legacy `kSuppliedGatewayLoraPins` (`GPIO 19`, `GPIO 23`) is rejected.
2. `test_pole_easyeda_pin_mapping_and_dio0_regression` — Verifies `kConfigurablePoleLoraPins` matches `kEasyEdaPoleLoraPins` (`5, 14, 33, 18, 19, 23`) and catches `DIO0=2` mismatch.
3. `test_direct_pole_discovery_registration_and_telegram_notice` — Verifies Gateway Beacon encode/decode, Pole RX, direct parent selection, unencrypted `DISCOVERY_REPORT` queueing, Gateway single `PENDING` record creation, single Telegram notice emission + Pending list visibility, `ROUTE_ASSIGN` delivery, duplicate-report metric update without duplication, and `DELETED` Pole re-detection protection.
4. `test_indirect_2hop_and_3hop_discovery_preserving_origin_and_dest` — Verifies 2-hop and 3-hop indirect discovery preserving `originId` and `finalDestId == kGatewayNodeId`.
5. `test_parent_loss_and_queue_saturation_retry_discovery` — Verifies parent timeout triggers re-discovery upon re-attachment, and full `txQueue_` (`32` items) defers without suppressing retry once queue drains.
6. `test_invalid_packets_rejected_and_gateway_radio_health_required` — Verifies invalid CRC rejection, wrong `finalDestId` rejection, truncated payload rejection, `rpt.poleId != pkt.originId` rejection, and `OtaBootValidator` rollback when `radioRequired=true` and `radioInitialized=false`.

---

## 11. Exact Test & Build Results

Executed sequentially after final source/test edits with `PLATFORMIO_SRC_DIR=C:\Users\panka\OneDrive\Desktop\MSCB`:

| Command | Suites / Target | Result | Details |
|---|---|---|---|
| `pio test -e native` | **9 / 9 suites** | **49 / 49 PASSED** (`0` failed, `0` skipped, `00:00:40.949`) | `test_discovery_regression` (6), `test_ota_boot_validation` (6), `test_ota_chunk_reliability` (6), `test_phase1` (5), `test_phase2` (4), `test_phase3` (4), `test_phase4` (4), `test_phase5` (7), `test_security_nonce` (7) |
| `pio run -e gateway_esp32s3` | `esp32-s3-devkitc-1` | **SUCCESS** (`0` errors, `00:04:20.671`) | RAM: `15.3%` (`50,240` / `327,680` B); Flash: `37.2%` (`1,242,825` / `3,342,336` B); Binary: [`.pio/build/gateway_esp32s3/firmware.bin`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/.pio/build/gateway_esp32s3/firmware.bin) (`1,268,064` B) |
| `pio run -e pole_esp32` | `esp32dev` | **SUCCESS** (`0` errors, `00:02:31.290`) | RAM: `7.0%` (`23,060` / `327,680` B); Flash: `27.8%` (`364,148` / `1,310,720` B); Binary: [`.pio/build/pole_esp32/firmware.bin`](file:///c:/Users/panka/OneDrive/Desktop/MSCB/.pio/build/pole_esp32/firmware.bin) (`375,408` B) |

**Compiler Warnings Observed (both ESP32/ESP32-S3 builds):**
- `shared/src/link_quality.cpp:251:14` (`std::sort` on `const NeighborEntry* list[12]`): pre-existing GCC 14 `-Warray-bounds=` template inlining warning inside `std::__final_insertion_sort` (threshold `16` vs array size `12`, guarded by `count <= 12`).
- `.pio/libdeps/*/LoRa/src/LoRa.cpp:277,283`: third-party library `-Wdeprecated-declarations` warnings for `B111` / `B1000`.
- Zero errors and zero warnings in all modified Gateway/Pole `.cpp`/`.h` files.

---

## 12. Remaining Hardware Wiring Requirements (Owner Reference Tables)

**Physical wiring MUST match both tables below before powering or testing hardware.**

### Gateway Physical Wiring (`DOIT Dual Type-C ESP32-S3` ↔ `SX1278 RA-02`)

| SX1278 RA-02 Pin | Gateway ESP32-S3 GPIO | Wire Action from Previous Setup | Notes |
|---|---:|---|---|
| `NSS / CS` | **`GPIO 10`** | Move `GPIO 5` → `GPIO 10` | Native FSPI `SS` |
| `RESET` | **`GPIO 14`** | Keep `GPIO 14` | — |
| `DIO0` | **`GPIO 2`** | Keep `GPIO 2` | Verify no onboard LED/pull on DOIT PCB |
| `SCK` | **`GPIO 12`** | Move `GPIO 18` → `GPIO 12` | Native FSPI `SCK` |
| `MISO` | **`GPIO 13`** | Move `GPIO 19` → `GPIO 13` | Native FSPI `MISO`; frees USB `D-` |
| `MOSI` | **`GPIO 11`** | Move `GPIO 23` → `GPIO 11` | Native FSPI `MOSI`; replaces invalid `GPIO 23` |
| `VCC` | **`3.3V`** | Keep `3.3V` | **NEVER `5V`**; add `10 uF + 100 nF` decoupling |
| `GND` | **`Common GND`** | Keep `GND` | Common ground |

### Pole Physical Wiring (`ESP32 DevKit V1` ↔ `SX1278 RA-02` per EasyEDA)

| SX1278 RA-02 Pin | Pole ESP32 GPIO | Wire Action | Notes |
|---|---:|---|---|
| `NSS / CS` | **`GPIO 5`** | Verify on `GPIO 5` | Standard VSPI `SS` |
| `RESET` | **`GPIO 14`** | Verify on `GPIO 14` | — |
| `DIO0` | **`GPIO 33`** | Verify on `GPIO 33` *(not `GPIO 2`)* | Matches EasyEDA schematic |
| `SCK` | **`GPIO 18`** | Verify on `GPIO 18` | Standard VSPI `SCK` |
| `MISO` | **`GPIO 19`** | Verify on `GPIO 19` | Standard VSPI `MISO` |
| `MOSI` | **`GPIO 23`** | Verify on `GPIO 23` | Standard VSPI `MOSI` |
| `VCC` | **`3.3V`** | Verify `3.3V` | **NEVER `5V`** |
| `GND` | **`Common GND`** | Verify `GND` | Common ground |
| `DIO1`–`DIO5` | **Unconnected** | Leave unconnected | Unused |

---

## 13. Unverified DOIT Board Pin Exposure & Hardware Blockers

- **DOIT Dual Type-C Header Exposure (`HW-03`):** ESP32-S3 silicon and `variants/esp32s3/pins_arduino.h` confirm `GPIO 2, 10, 11, 12, 13, 14` are valid and conflict-free on the SoC, **but physical pin exposure and absence of any onboard pull resistor/LED on `GPIO 2` (or `10–14`) on the owner's specific DOIT Dual Type-C PCB revision remain unverified without physical board/schematic inspection**.
- **Existing Repair 05 Hardware Blockers Preserved:** `HW-01` (DOIT `N16R8` vs `esp32-s3-devkitc-1` `N8` profile), `HW-04`/`HW-05`/`HW-10` (Pole relay polarity `UNCONFIRMED`, 3.3V driver, boot pull), `HW-06`/`HW-07` (ZMPT101B `UNCALIBRATED` & 5V conditioning), and `HW-08`/`HW-09` (3.3V rail headroom & 433 MHz antenna attachment before any TX) remain in place.

---

## 14. Explicit Hardware Testing Boundary

- All verification in Repair 06 was conducted via **software compilation (`gateway_esp32s3`, `pole_esp32`)** and **native host unit/simulation tests (`pio test -e native`)**.
- **No physical RF communication, live SX1278 SPI transactions, LittleFS flash writes on target silicon, relay switching, or mains testing were performed.**

---

## 15. No-Flash Confirmation

- Confirmed: **No firmware was flashed** to any ESP32 or ESP32-S3 board (`esptool` upload was never invoked).

---

## 16. No-Git-Commit/Push Confirmation

- Confirmed: **The agent executed zero `git commit`, `git push`, `git reset`, `git clean`, or destructive `git checkout`/`restore` commands.** (`git diff --check` passed with zero whitespace/conflict errors.)
