# MSCB — Gateway Beacon -> Pole RX Deep Root-Cause Audit & Fix Report

**Target Repository:** `Swiftify0099/MSCB`  
**Target Remote Branch / Commit:** `origin/main` (`6ba38201cd66dd96d3857a332befa08cb2e7c82e`)  
**Symptom Investigated:** Pole ESP32 DevKit (`SX1278 RA-02`) initializes LoRa (`READY`) cleanly but never receives/accepts a `GATEWAY_BEACON` (`gw_rx=0`, `parent=NONE`, `disc_q=0`).  
**Safety Compliance:** No `git commit`, `push`, reset, or branch switch was performed; no hardware boards were flashed; no NVS/LittleFS/`NonceManager`/AES keys were modified or printed; Relay GPIO 26 remains `UNCONFIRMED` and disabled.

---

## 1. Git State vs `origin/main`

| Reference | SHA | Notes |
|---|---|---|
| Checked-out branch | `fix/command-ack-and-pole-mgmt` | Left checked out without switching branches per Phase 0 rules |
| `HEAD` (pre-edit baseline) | `9d910648c697fb7fb97eb73ec9f89e32d68c1f94` | Byte-for-byte identical tree to `origin/main` (`git diff HEAD origin/main --stat` was empty prior to edits) |
| `origin/main` | `6ba38201cd66dd96d3857a332befa08cb2e7c82e` | Merge PR #1 from `fix/command-ack-and-pole-mgmt` |
| Local `main` | `2c86725317da7cf73908e8f85da5b974e87aa60f` | Behind `origin/main`; left untouched |

---

## 2. End-to-End Source Audit Findings (Gateway TX -> Air -> Pole RX)

Tracing all 15 stages across the codebase established the following:

### A. RF Configuration & Wire Protocol Match (Confirmed Compatible)
1. **Shared RF parameters ([lora_radio_config.h](file:///C:/Users/panka/OneDrive/Desktop/MSCB/shared/include/lora_radio_config.h#L18-L48)):** Both [lora_radio.cpp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/lora_radio.cpp#L52-L84) and `initPoleLora()` in [main.cpp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp#L846-L876) configure identical values from `lora::kActiveRadioConfig`:
   - Frequency: `433000000L` Hz (`433.000 MHz`)
   - Spreading Factor: `SF7`
   - Bandwidth: `125000L` Hz (`125 kHz`)
   - Coding Rate: `4/5` (`codingRateDenom = 5`)
   - Preamble: `8` symbols
   - CRC: `ON` (`LoRa.enableCrc()`)
   - TX Power: `20` dBm (`PA_BOOST`)
   - Sync Word: `0x12`
   - Header Mode: Explicit Header (`implicitHeader = false`; explicit header entered by `LoRa.beginPacket()` / `LoRa.receive()`)
2. **Gateway Beacon Wire Frame ([mesh_protocol.cpp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/shared/src/mesh_protocol.cpp#L147-L202)):**
   - Outer header (`43` bytes): `magic=0x4D53`, `version=1`, `msgType=GATEWAY_BEACON (0x01)`, `originId=1` (`kGatewayNodeId`), `finalDestId=0` (`kBroadcastNodeId`), `prevHopId=1`, `nextHopId=0`, `packetId=nextPacketId_++`, `hopCount=0`, `maxHops=1`, `payloadLen=4`.
   - Payload (`4` bytes): little-endian `uint32_t gatewaySeq`.
   - Trailer (`2` bytes): CRC16-CCITT (`0x1021`, init `0xFFFF`).
   - Total wire length = `49 bytes` (`kPacketHeaderBytes (43) + 4 + kPacketCrcBytes (2)`).
3. **Pole RX Filtering & Parent Selection ([pole_mesh_node.cpp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/pole/src/pole_mesh_node.cpp#L206-L241), [link_quality.cpp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/shared/src/link_quality.cpp#L80-L175)):**
   - `PoleMeshNode::onReceivePacket()` checks `pkt.originId == selfId_` (echo guard), `pkt.msgType == GATEWAY_BEACON`, `pkt.originId == kGatewayNodeId (1)`, `(pkt.nextHopId == kBroadcastNodeId (0) || pkt.nextHopId == selfId_)`, and `decodeGatewayBeacon(...)`. All fields match Gateway TX 1:1.
   - `NeighborTable::observeBeacon(..., senderHopCount=0, senderPathScore=0, 100, rssi, snr, nowMs)` starts `emaReliabilityPct = 85`, and `selectParents()` selects Gateway immediately on the first valid beacon whenever link score `>= 20`, setting `discoveryPending_ = true`.
   - `tick()` only schedules `DISCOVERY_REPORT` when `selection_.hasParent == true`; therefore `disc_q=0` on the Pole is a downstream consequence of receiving 0 valid `GATEWAY_BEACON` frames.

### B. Gateway Boot Validation, Normal Loop, and `sandeepmistry/LoRa` Driver Notes
1. **Gateway OTA Boot Validation ([gateway_app.cpp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_app.cpp#L325-L376), [gateway_app.h](file:///C:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_app.h#L43-L65)):**
   - During `PENDING_VERIFY` trial OTA boots, `evaluateGatewayBootValidation()` sets `checks.radioRequired = true` and `checks.radioInitialized = loraRadio_.isReady()`. If `loraRadio_.begin()` failed (`PIN_CONFLICT` or `RADIO_INIT_FAILED`), `OtaBootValidator` enters `ROLLBACK_REQUESTED` / `ROLLBACK_FAILED` / `LOCAL_HEALTH_FAILED`, halting `runNormalLoopServices()` and preventing `gatewayMesh_.poll()` from executing.
   - On normal valid boots (`NORMAL_VALID_BOOT`), `runNormalLoopServices()` runs even if LoRa failed init, and prior to our fix `GatewayMesh::poll()` simply returned early at `if (!radio_.isReady()) return;` with zero Serial failure counter or scheduler-state reporting.
2. **Third-Party `sandeepmistry/LoRa` `parsePacket()` Mode Behavior ([LoRa.cpp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/.pio/libdeps/gateway_esp32s3/LoRa/src/LoRa.cpp#L219-L262)):**
   - Verified in `.pio/libdeps/gateway_esp32s3/LoRa/src/LoRa.cpp` that `LoRaClass::parsePacket()` switches `REG_OP_MODE` to `MODE_RX_SINGLE` (`0x86`, 100-symbol timeout) rather than keeping `MODE_RX_CONTINUOUS`, and clears `IRQ_PAYLOAD_CRC_ERROR_MASK` silently without notifying callers. Because both Gateway and Pole poll `loop()` frequently, `RX_SINGLE` restarts cleanly most of the time, though blocking delays in `loop()` (e.g., 40 ms ZMPT101B ADC sampling once per 5 s) can miss an incoming preamble only during that narrow window; this alone does not explain 100% beacon loss over minutes, and the untouched library was preserved for Arduino IDE compatibility.

---

## 3. Confirmed Software Defects vs Unresolved Hardware Blockers

### Confirmed Software Defects (Fixed)
1. **Gateway Beacon Premature Timer Lockout & Silent TX Failure Swallowing ([gateway_mesh.cpp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_mesh.cpp), [lora_radio.cpp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/lora_radio.cpp)):**
   - **Defect A:** Previously `lastBeaconMs_ = now` was written *before* calling `sendGatewayBeacon()`. Any failure in `encodeGatewayBeacon()`, `encodePacket()`, `LoRa.beginPacket()`, `LoRa.write()`, or `LoRa.endPacket()` consumed the interval and blocked retry for the entire `4000 ms` `kGatewayBeaconIntervalMs` period.
   - **Defect B:** Neither `GatewayMesh` nor `LoraRadio` recorded failed TX attempts (`beacon_tx_fail`), attempt vs encode counts (`beacon_attempt_count`, `beacon_encode_ok`), scheduler gating causes (`BLOCKED_BOOT_VALIDATION`, `RADIO_NOT_READY`, `BLOCKED_TX_PACER`), or `LoRa.beginPacket()` failure details (`LORA_BEGIN_PACKET_FAILED` / `LORA_WRITE_SHORT` / `LORA_END_PACKET_FAILED`).
   - **Defect C:** `LoraRadio::sendFrame()` previously returned `false` on `!LoRa.beginPacket()` without calling `LoRa.receive()` to restore RX listening state.
2. **Insufficient Stage-Wise Serial Diagnostics on Gateway & Pole ([config_store.h](file:///C:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/config_store.h), [config_store.cpp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/config_store.cpp), [gateway_app.cpp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_app.cpp), [pole_mesh_node.h](file:///C:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_mesh_node.h), [pole_mesh_node.cpp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/pole/src/pole_mesh_node.cpp), [main.cpp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp)):**
   - Gateway lacked `SHOW_LORA_DIAG` and counters proving whether beacons were not scheduled, blocked by boot validation, blocked by `RadioTxPacer`, failing packet encoding, failing LoRa SPI TX, or succeeding locally.
   - Pole lacked stage counters separating 0 physical RF packets (`raw_rx_packet_count=0`) from corrupt/truncated frames (`packet_decode_fail`) vs valid packets rejected by `originId`, `nextHopId`, or `decodeGatewayBeacon()` filters.
3. **Pole RX Drain Ordering ([main.cpp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp#L1045-L1101)):**
   - `voltageSensor().sampleHardware(now)` (a blocking 40 ms ADC burst every 5 s) previously executed *before* draining `LoRa.parsePacket()`; moved after RX drain so pending packets in SX1278 FIFO are read first.

### Unresolved Hardware / Bench Blockers (Documented — Not Bypassed)
Per [GATEWAY_BOARD_CONFIGURATION_REQUIRED.md](file:///C:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/GATEWAY_BOARD_CONFIGURATION_REQUIRED.md) and [gateway_pins.h](file:///C:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_pins.h):
- **`HW-02` (Primary Probable Cause if Gateway SPI/TX Fails or Is Miswired):** Gateway firmware uses ESP32-S3 FSPI pins `NSS=10, RST=14, DIO0=2, SCK=12, MISO=13, MOSI=11`, whereas physical Gateway jumper wires previously used legacy pins (`NSS=5, SCK=18, MISO=19, MOSI=23`) and rewiring remains unconfirmed. Note: even if legacy pins were left connected without `LoRa.begin()` failing cleanly — or if `LoRa.begin()` fails (`RADIO_INIT_FAILED`) — Gateway transmits 0 valid packets on 433 MHz.
- **`HW-01`:** DOIT Dual Type-C ESP32-S3 board profile (`N16R8` 16 MB Flash + OPI PSRAM vs provisional `N8` No-PSRAM) and exact Arduino IDE `Tools` selection remain pending owner verification.
- **`HW-03`:** DOIT PCB header pin exposure and pull-up/LED loading on `GPIO 2, 10, 11, 12, 13, 14` must be physically verified.
- **`HW-08` & `HW-09`:** Gateway/Pole 3.3V RA-02 power rail headroom, decoupling (`10 uF + 100 nF`), common GND, and attached 433 MHz antennas must be verified before TX at `+20 dBm`.
- **`HW-04..HW-10`:** Pole Relay GPIO 26 remains `POLE_RELAY_POLARITY = MSCB_RELAY_POLARITY_UNCONFIRMED` (kept safely disabled) and ZMPT101B remains uncalibrated.

---

## 4. Added Gateway & Pole Serial Diagnostics (`SHOW_CONFIG` & `SHOW_LORA_DIAG`)

### Gateway (`[GatewayLoraDiag]` via both `SHOW_CONFIG` and `SHOW_LORA_DIAG`)
Implemented in [formatGatewayLoraDiagLine()](file:///C:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/config_store.cpp) and [GatewayApp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_app.cpp):
- `gateway_lora_ready` (`YES`/`NO`), `gateway_boot_state` (`HEALTHY`/`DEGRADED`/`VALIDATING`/`HALTED_BOOT_VALIDATION`), `gateway_normal_loop_active` (`YES`/`NO`), `gateway_mesh_poll_count`
- `gateway_pins=NSS:10,RST:14,DIO0:2,SCK:12,MISO:13,MOSI:11`
- `gateway_radio_frequency_hz=433000000`, `gateway_radio_sf=7`, `gateway_radio_bw_hz=125000`, `gateway_radio_cr=4/5`, `gateway_radio_preamble=8`, `gateway_radio_crc=ON`, `gateway_radio_tx_dbm=20`, `gateway_radio_sync_word=0x12`, `gateway_radio_header=EXPLICIT`
- `beacon_scheduler_state`, `beacon_attempt_count`, `beacon_encode_ok`, `beacon_tx_ok`, `beacon_tx_fail`, `beacon_pacer_blocked`, `beacon_last_seq`, `beacon_last_tx_result`, `beacon_last_tx_ms`
- `mesh_tx_count`, `mesh_rx_count`, `packet_decode_ok`, `packet_decode_fail`, `last_failure_reason`, `radio_tx_detail`
- Unambiguously distinguishes: `NOT_SCHEDULED`, `BLOCKED_BOOT_VALIDATION`, `RADIO_NOT_READY`, `BLOCKED_TX_PACER`, `PACKET_ENCODE_FAILED`, `LORA_TX_FAILED`, `LOCAL_TX_SUCCEEDED`, and `PACKET_DECODE_FAILED`.

### Pole (`[PoleLoraDiag]` via both `SHOW_CONFIG` and `SHOW_LORA_DIAG`)
Implemented in [formatPoleLoraDiagLine()](file:///C:/Users/panka/OneDrive/Desktop/MSCB/pole/src/pole_mesh_node.cpp) and [main.cpp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp):
- `pole_id`, `lora_init` (`READY`/`FAILED`), `pole_pins=NSS:5,RST:14,DIO0:2,SCK:18,MISO:19,MOSI:23`
- `freq_hz=433000000 sf=7 bw_hz=125000 cr=4/5 preamble=8 crc=ON tx_dbm=20 sync_word=0x12 header=EXPLICIT`
- `raw_rx_packet_count`, `raw_rx_byte_count`, `packet_decode_ok`, `packet_decode_fail`
- `decoded_gateway_beacon_count`, `gateway_beacon_valid_count`, `gateway_beacon_reject_origin`, `gateway_beacon_reject_next_hop`, `gateway_beacon_payload_decode_fail`, `gateway_beacon_rx_count`
- `last_rx_rssi`, `last_rx_snr`, `last_decoded_msg_type`, `last_rx_ms`
- `parent`, `backup_parent`, `parent_rssi`, `parent_snr`, `parent_age_ms`, `parent_timeout_status` (`NO_PARENT`/`ACTIVE`/`TIMED_OUT`)
- `discovery_queued_count`, `route_assign_rx_count`
- Bounded rate-limited warnings (5 s cooldown) for RX frame decode failures and rejected `GATEWAY_BEACON` frames; zero secret logging.

---

## 5. Summary of Implemented Software Changes

- [config_store.h](file:///C:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/config_store.h) & [config_store.cpp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/config_store.cpp): Added `GatewayBeaconStage`, `GatewayBeaconScheduler` (separating success timer from `500 ms` failure backoff and recording stage outcomes), `SHOW_LORA_DIAG` CLI command support, and `formatGatewayLoraDiagLine()`.
- [lora_radio.h](file:///C:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/lora_radio.h) & [lora_radio.cpp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/lora_radio.cpp): Added explicit `lastTxDetail_` reporting (`RADIO_NOT_READY`, `INVALID_FRAME_LEN`, `LORA_BEGIN_PACKET_FAILED`, `LORA_WRITE_SHORT`, `LORA_END_PACKET_FAILED`, `OK`) and ensured `LoRa.receive()` is restored on `!LoRa.beginPacket()` / short write failures.
- [gateway_mesh.h](file:///C:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_mesh.h) & [gateway_mesh.cpp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_mesh.cpp): Replaced premature `lastBeaconMs_` update with `GatewayBeaconScheduler`, tracked `meshPollCount_`, `packetDecodeOkCount_`, `packetDecodeFailCount_`, rate-limited failure logs, and stage-specific `sendGatewayBeacon()` diagnostics.
- [gateway_app.h](file:///C:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_app.h) & [gateway_app.cpp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_app.cpp): Tracked `normalLoopActive_`, notified `gatewayMesh_.noteBootValidationHalted()` when halted in boot validation, populated all `[GatewayLoraDiag]` snapshot fields, added `SHOW_LORA_DIAG` callback, and added `beacon_fail` to `[Health]`.
- [pole_mesh_node.h](file:///C:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_mesh_node.h) & [pole_mesh_node.cpp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/pole/src/pole_mesh_node.cpp): Added `ingestRawFrame()`, per-filter Gateway Beacon rejection counters, RSSI/SNR/msgType/timestamp tracking, `parentAgeMs()`, `parentTimeoutStatus()`, and `formatPoleLoraDiagLine()`.
- [pole/src/main.cpp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp): Wired `gNode->ingestRawFrame()`, rate-limited decode/reject warnings, `SHOW_LORA_DIAG`, `[PoleLoraDiag]` output inside `SHOW_CONFIG`, and RX-first ordering before ZMPT101B sampling.
- [test_beacon_rx_diag.cpp](file:///C:/Users/panka/OneDrive/Desktop/MSCB/test/test_beacon_rx_diag/test_beacon_rx_diag.cpp): Added 9 dedicated unit tests covering RF/pin locks, raw RX ingestion, CRC/filter rejections, parent selection/discovery/timeout, Gateway scheduler failure/retry/pacer states, and `SHOW_LORA_DIAG` formatting + secret redaction.
- Mirrored all updated files into `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/` and `MSCB_Arduino_IDE/Pole/MSCB_Pole/`.

---

## 6. Locked Hardware Pins & Shared RF Verification

| Parameter | Expected Locked Value | Verified Code Location |
|---|---|---|
| Gateway ESP32-S3 RA-02 Pins | `NSS=10, RST=14, DIO0=2, SCK=12, MISO=13, MOSI=11` | `kGatewayLoraPins` in [gateway_pins.h](file:///C:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_pins.h#L43-L50) |
| Pole ESP32 DevKit RA-02 Pins | `NSS=5, RST=14, DIO0=2, SCK=18, MISO=19, MOSI=23` | `POLE_LORA_*` / `kConfigurablePoleLoraPins` in [pole_pins.h](file:///C:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h#L25-L47) |
| Pole Relay GPIO & Polarity | `GPIO 26`, `MSCB_RELAY_POLARITY_UNCONFIRMED (0)` | `POLE_RELAY_PIN` / `POLE_RELAY_POLARITY` in [pole_pins.h](file:///C:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h#L54-L64) |
| Shared LoRa RF Config | `433000000 Hz`, `SF7`, `125000 Hz`, `CR 4/5`, `Preamble 8`, `CRC ON`, `20 dBm`, `Sync 0x12`, `Explicit Header` | `kActiveRadioConfig` in [lora_radio_config.h](file:///C:/Users/panka/OneDrive/Desktop/MSCB/shared/include/lora_radio_config.h#L18-L48) |

---

## 7. Dual-Tree Parity Check Result

Command: `python scripts/check_dual_tree_parity.py`
- Exit code: `0`
- `82 file pairs inspected` (`75` exact matches, `7` known intentional Arduino IDE layout/AES-GCM fallback differences; both `MSCB_Gateway.ino` and `MSCB_Pole.ino` report `[normalized exact match]`).

---

## 8. Native Unit Test Results

Command: `& "C:\Users\panka\.platformio\penv\Scripts\pio.exe" test -e native` (run after final code edit)
- Exit code: `0`
- **13 suites, 76 / 76 test cases PASSED in 00:01:25.077**:
  - `test_beacon_rx_diag` (`9` cases `[PASSED]`)
  - `test_discovery_regression` (`6` cases `[PASSED]`)
  - `test_gateway_serial_diag` (`5` cases `[PASSED]`)
  - `test_m1_reboot_resync` (`3` cases `[PASSED]`)
  - `test_ota_boot_validation` (`6` cases `[PASSED]`)
  - `test_ota_chunk_reliability` (`6` cases `[PASSED]`)
  - `test_phase1` (`5` cases `[PASSED]`)
  - `test_phase2` (`4` cases `[PASSED]`)
  - `test_phase3` (`4` cases `[PASSED]`)
  - `test_phase4` (`4` cases `[PASSED]`)
  - `test_phase5` (`7` cases `[PASSED]`)
  - `test_relay_command_reliability` (`10` cases `[PASSED]`)
  - `test_security_nonce` (`7` cases `[PASSED]`)

---

## 9. Firmware Build Results (No Hardware Flashed)

1. **PlatformIO Gateway (`gateway_esp32s3`):**
   - Command: `& "C:\Users\panka\.platformio\penv\Scripts\pio.exe" run -e gateway_esp32s3`
   - Result: `SUCCESS` (`00:04:00.615`), `RAM: 15.4% (50592 / 327680 B)`, `Flash: 38.0% (1270025 / 3342336 B)`.
2. **PlatformIO Pole (`pole_esp32`):**
   - Command: `& "C:\Users\panka\.platformio\penv\Scripts\pio.exe" run -e pole_esp32`
   - Result: `SUCCESS` (`00:01:45.692`), `RAM: 7.1% (23196 / 327680 B)`, `Flash: 29.5% (386176 / 1310720 B)`.
3. **Arduino IDE CLI Compile Verification (`arduino-cli`, `esp32:esp32@4.0.0`, compile-only):**
   - **Pole (`MSCB_Arduino_IDE\Pole\MSCB_Pole`, `--fqbn esp32:esp32:esp32`):** Exit `0`, `465677 B (35%)` of `1310720 B` Flash, `24304 B (7%)` dynamic RAM.
   - **Gateway (`MSCB_Arduino_IDE\Gateway\MSCB_Gateway`, `--fqbn esp32:esp32:esp32s3:FlashSize=8M,PartitionScheme=default_8MB`):** Exit `0`, `1793256 B (53%)` of `3342336 B` Flash, `70028 B (21%)` dynamic RAM. *(Note: default 4 MB Flash partition without `FlashSize=8M,PartitionScheme=default_8MB` overflows at `136%`; also remember Arduino Library Manager has `ArduinoJson 7.4.3` installed locally whereas `ARDUINO_IDE_UPLOAD_GUIDE.md` recommends `6.21.6` for exact PlatformIO parity.)*

---

## 10. Step-by-Step Live Serial Diagnosis Commands (COM9 / COM10)

Open two Serial Monitor terminals at **115200 baud** (`Both NL & CR` or `Newline`), one for Gateway (e.g. `COM9` UART0) and one for Pole (e.g. `COM10`):

1. **On Gateway Serial Monitor, send:**
   - `SHOW_LORA_DIAG`
   - `SHOW_CONFIG`
   - Check `[GatewayLoraDiag]`:
     - If `gateway_lora_ready=NO`: SPI/RA-02 hardware init failed (check `lora_detail` in `[GatewayConfig]`, `HW-02` physical pin wiring `NSS=10, RST=14, DIO0=2, SCK=12, MISO=13, MOSI=11`, 3.3V power).
     - If `gateway_normal_loop_active=NO` or `last_failure_reason=BLOCKED_BOOT_VALIDATION`: check `ota_failure_reason` in `[GatewayConfig]`.
     - If `beacon_tx_ok > 0` and `beacon_last_tx_result=LOCAL_TX_SUCCEEDED`: Gateway local SX1278 SPI TX succeeded and beacons are going on air every 4 s; diagnose RF link/Pole next.
     - If `beacon_tx_fail > 0`: inspect `last_failure_reason` (`LORA_TX_FAILED` / `PACKET_ENCODE_FAILED`) and `radio_tx_detail`.
2. **On Pole Serial Monitor, send:**
   - `SHOW_LORA_DIAG`
   - `SHOW_CONFIG`
   - `SHOW_RELAY_DIAG`
   - Check `[PoleLoraDiag]`:
     - `raw_rx_packet_count=0`: zero RF frames detected by Pole SX1278 (check Gateway `beacon_tx_ok`, both 433 MHz antennas, common SPI/RA-02 3.3V power, solder joints, DOIT Gateway rewiring `HW-02`, sync word `0x12`, frequency `433000000 Hz`).
     - `raw_rx_packet_count > 0` and `packet_decode_fail > 0`: RF signals arrive, but corrupted header/CRC16 (check 3.3V rail droop/decoupling during TX, antenna tuning, interference).
     - `decoded_gateway_beacon_count > 0` and `gateway_beacon_reject_* > 0`: Gateway frame decoded, check exact reject counter (`origin`, `next_hop`, `payload_decode_fail`).
     - `gateway_beacon_rx_count > 0` and `parent=GATEWAY`: parent selected; confirm `discovery_queued_count >= 1` and `route_assign_rx_count`.

---

## 11. Physical Wiring & Antenna Checklist

### Gateway (`DOIT ESP32-S3 + SX1278 RA-02`)
- Confirm physical module marking (`N8` vs `N16R8`) and DOIT header silkscreen (`HW-01`, `HW-03`).
- Verify exact physical jumper wiring (`HW-02` — NO legacy `5/18/19/23`):
  - `RA-02 NSS` -> `GPIO 10`
  - `RA-02 RESET` -> `GPIO 14`
  - `RA-02 DIO0` -> `GPIO 2`
  - `RA-02 SCK` -> `GPIO 12`
  - `RA-02 MISO` -> `GPIO 13`
  - `RA-02 MOSI` -> `GPIO 11`
  - `RA-02 VCC` -> **3.3V ONLY** (with `10 uF + 100 nF` decoupling; never 5V) + Common `GND`
- Verify 50-ohm **433 MHz antenna** securely attached before powering TX at `+20 dBm` (`HW-09`).

### Pole (`ESP32 DevKit + SX1278 RA-02`)
- Verify owner-locked SPI/LoRa wiring:
  - `RA-02 NSS` -> `GPIO 5`
  - `RA-02 RESET` -> `GPIO 14`
  - `RA-02 DIO0` -> `GPIO 2` (owner-locked)
  - `RA-02 SCK` -> `GPIO 18`
  - `RA-02 MISO` -> `GPIO 19`
  - `RA-02 MOSI` -> `GPIO 23`
  - `RA-02 VCC` -> **3.3V ONLY** + Common `GND` + 50-ohm **433 MHz antenna** (`HW-09`).
  - Keep Relay `GPIO 26` isolated / polarity `UNCONFIRMED` until relay driver hardware is inspected (`HW-04..HW-10`).

---

## 12. Commissioning Readiness Verdict

**Software / Firmware Status:** **READY FOR BENCH FLASHING (BUILD & TEST VERIFIED).**  
Both PlatformIO (`gateway_esp32s3`, `pole_esp32`) and Arduino IDE mirrors (`MSCB_Gateway`, `MSCB_Pole`) are synchronized, pass dual-tree parity (`82/82` pairs valid), pass all `76/76` native unit tests, and include non-spamming stage-wise `SHOW_LORA_DIAG` + `SHOW_CONFIG` diagnostics plus the Beacon TX retry/scheduler fix without relaxing any security, routing, boot-validation, pin-conflict, or relay safety guardrails.

**Hardware / Commissioning Status:** **BLOCKED PENDING OWNER PHYSICAL INSPECTION & APPROVAL (`HW-01`, `HW-02`, `HW-03`, `HW-08`, `HW-09`, `HW-04..HW-10`).**  
Do not flash or energize hardware until Gateway physical rewiring (`10, 14, 2, 12, 13, 11`), DOIT ESP32-S3 board settings (`Flash Size` & `PSRAM` / `Partition Scheme`), 3.3V power/decoupling, and 433 MHz antennas are physically verified.
