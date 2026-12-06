# MSCB — Critical Repair 01 Report

**Repository:** `https://github.com/Swiftify0099/MSCB.git`  
**Date:** `2026-12-06`  
**Scope:** Confirmed NVS runtime read-order repairs (`gateway/src/config_store.cpp`, `pole/src/main.cpp`), ESP32-S3 LoRa pin-conflict investigation, Pole safety inspection, and clean native + firmware verification builds.

---

## 1. Git Branch and Starting Commit

- **Branch:** `main` (tracking `origin/main`)
- **Starting HEAD Commit:** `fa79cb599db65624f34c3a68906ce7eb4f454ade` (`fa79cb5 Initial commit`)

---

## 2. Initial Git Status

```text
On branch main
Your branch is up to date with 'origin/main'.

nothing to commit, working tree clean
```

---

## 3. Gateway NVS Bug Root Cause

- **File:** `gateway/src/config_store.cpp`
- **Function:** `mscb::ConfigStore::begin()`
- **Root Cause:** `prefs.end()` was called at line 209 before reading the four configuration keys at lines 218–221:
  - `tz_off` (`kKeyTzOffset`)
  - `gw_ota_url` (`kKeyGwOtaUrl`)
  - `pl_ota_url` (`kKeyPoleOtaUrl`)
  - `gw_ota_pnd` (`kKeyGwOtaPend`)
- **Impact:** In ESP32 Arduino `Preferences`, `prefs.end()` closes the underlying `nvs_handle_t` and sets `_started = false`. Any subsequent `prefs.getInt()`, `prefs.getString()`, or `prefs.getBool()` call immediately returns its fallback default (`MSCB_DEFAULT_TZ_OFFSET_SEC`, `""`, `""`, `false`) instead of the value persisted in NVS. As a result, timezone offsets, saved OTA URLs, and `gw_ota_pnd` post-OTA boot confirmation state failed to restore across reboots.

---

## 4. Gateway NVS Repair

- **Change in `mscb::ConfigStore::begin()` (`gateway/src/config_store.cpp`):**
  - Read `kKeyTzOffset`, `kKeyGwOtaUrl`, `kKeyPoleOtaUrl`, and `kKeyGwOtaPend` into local variables **while the `mscb_gw_cfg` Preferences namespace is still open**.
  - Call `prefs.end()` only **after** all NVS reads and bootstrap writes complete.
  - Populate `config_.tzOffsetSec`, `config_.gwOtaUrl`, `config_.poleOtaUrl`, and `config_.gwOtaPendingVerify` from those local values after `prefs.end()`.
- **Preserved:**
  - All 11 persisted fields and exact NVS keys (`gw_id`, `wifi_ssid`, `wifi_pass`, `tg_token`, `tg_admin`, `mesh_key`, `boot_epoch`, `tz_off`, `gw_ota_url`, `pl_ota_url`, `gw_ota_pnd`).
  - Existing build-time bootstrap defaults (`MSCB_GATEWAY_ID`, `MSCB_DEFAULT_WIFI_SSID`, `MSCB_DEFAULT_WIFI_PASSWORD`, `MSCB_TELEGRAM_BOT_TOKEN`, `MSCB_TELEGRAM_ADMIN_CHAT_ID`, `MSCB_MESH_AES_KEY_HEX`, `MSCB_DEFAULT_TZ_OFFSET_SEC`).
  - Existing validation helpers (`validateWifiSsid`, `validateWifiPassword`, `validateBotToken`, `validateAdminChatId`, `validateMeshKeyHex`) and `redactSecret()` logging behavior.
  - Existing Wi-Fi and Telegram workflows untouched.

---

## 5. Pole NVS Bug Root Cause

- **File:** `pole/src/main.cpp`
- **Function:** `loadSavedConfig(mscb::pole::PoleMeshNode& node)`
- **Root Cause:** `prefs.end()` was called at line 73 before line 93 executed:
  ```cpp
  const uint32_t pendingOtaSess = prefs.getUInt(kKeyOtaPendingSess, 0);
  ```
- **Impact:** Because the `mscb_pole` NVS handle was already closed, `prefs.getUInt("ota_psess", 0)` always returned `0` after reboot. Consequently, `node.setPendingOtaVerifySession(...)` was never called after an OTA reboot, preventing the Pole from sending its post-boot `INSTALLED_VERIFIED` confirmation over the mesh to the Gateway.

---

## 6. Pole NVS Repair

- **Change in `loadSavedConfig()` (`pole/src/main.cpp`):**
  - Handled failed `prefs.begin(kPoleNvsNamespace, false)` safely with an error log and early `return`.
  - Read `ota_psess` (`kKeyOtaPendingSess`) **before** `prefs.end()`.
  - If `pendingOtaSess != 0`, cleared `kKeyOtaPendingSess` to `0` on the already-open `prefs` handle prior to `prefs.end()` (removing the redundant second `Preferences p2` open/close).
  - Closed `prefs.end()` once all reads and writes (`boot_epoch`, bootstrap `mesh_key`, `ota_psess` clear) completed.
  - Applied `gLastSavedState`, `gLastSavedSeq`, `gLastSavedDesiredRelay`, `gLastSavedSched`, `node.setBootEpoch(gBootEpoch)`, `node.setSecurityKeyHex(...)`, `node.restorePersistedState(...)`, and (when `pendingOtaSess != 0`) `node.setPendingOtaVerifySession(pendingOtaSess)` so `PoleMeshNode::tick()` transmits the genuine `INSTALLED_VERIFIED` OTA status through the existing mesh path.
- **Preserved:**
  - Existing NVS namespace (`mscb_pole`) and all NVS keys (`reg_state`, `last_seq`, `des_relay`, `sch_en`, `sch_on_h`, `sch_on_m`, `sch_off_h`, `sch_off_m`, `sch_seq`, `mesh_key`, `boot_epoch`, `ota_psess`).
  - Existing registration state, `last_seq`, `des_relay`, schedule, `mesh_key`, `boot_epoch`, and OTA confirmation behavior.

---

## 7. Files Modified

### Software Source Files Modified
- `gateway/src/config_store.cpp`
- `pole/src/main.cpp`

### Reports Created
- `GATEWAY_LORA_PIN_PROPOSAL.md`
- `MSCB_CRITICAL_REPAIR_01_REPORT.md`

*(No hardware pin headers or radio files were modified: `gateway/include/gateway_pins.h`, `gateway/src/lora_radio.cpp`, `pole/include/pole_pins.h`, `pole/src/relay_driver.cpp`, and `pole/src/zmpt_sensor.cpp` are untouched.)*

---

## 8. Exact Functions Modified

1. `mscb::ConfigStore::begin()` in `gateway/src/config_store.cpp` (lines 169–242)
2. `(anonymous namespace)::loadSavedConfig(mscb::pole::PoleMeshNode& node)` in `pole/src/main.cpp` (lines 50–107)

---

## 9. Regression Verification Evidence

All `Preferences` calls in both files were audited after the final edits:

### `gateway/src/config_store.cpp`
- `ConfigStore::begin()` (lines 169–242):
  - Opens `config::kNvsNamespace` (`"mscb_gw_cfg"`) with `readOnly = false`; returns `false` on failure without calling `end()`.
  - Reads `gw_id`, `wifi_ssid`, `wifi_pass`, `tg_token`, `tg_admin`, `mesh_key`, `boot_epoch` (+ writes incremented `boot_epoch`), writes any missing build-time bootstrap keys, and reads `tz_off`, `gw_ota_url`, `pl_ota_url`, `gw_ota_pnd`.
  - Calls `prefs.end()` at line 214. Zero `prefs.*` calls follow line 214.
- `saveWifiCredentials()` (lines 244–261), `saveTelegramBotToken()` (lines 271–283), `saveTelegramAdminChatId()` (lines 285–297), `saveGatewayId()` (lines 299–311), `saveMeshKeyHex()` (lines 313–325), `saveTzOffsetSec()` (lines 327–336), `saveGwOtaUrl()` (lines 338–347), `savePoleOtaUrl()` (lines 349–358), `saveGwOtaPendingVerify()` (lines 360–369):
  - Each opens `Preferences`, checks `begin()` return value (early `return false` on failure), performs its `put*()` write, and immediately calls `prefs.end()` before returning. Zero reads or writes occur after `end()`.

### `pole/src/main.cpp`
- `loadSavedConfig()` (lines 50–107):
  - Opens `kPoleNvsNamespace` (`"mscb_pole"`) with `readOnly = false`; logs error and returns early on failure without calling `end()`.
  - Reads `reg_state`, `last_seq`, `des_relay`, `sch_en`, `sch_on_h`, `sch_on_m`, `sch_off_h`, `sch_off_m`, `sch_seq`, `boot_epoch` (+ writes incremented `boot_epoch`), `mesh_key` (+ optional bootstrap write), and `ota_psess` (+ clears `ota_psess` to `0` if non-zero).
  - Calls `prefs.end()` at line 82. Zero `prefs.*` calls follow line 82.
- `persistRuntimeState()` (lines 109–155):
  - Opens `kPoleNvsNamespace`, updates changed state/seq/relay/schedule keys while open, and calls `prefs.end()` at line 153.
- `pollSerialProvisioning()` (lines 166–170):
  - Opens `kPoleNvsNamespace`, calls `prefs.putString(kKeyMeshKey, hexKey)`, and calls `prefs.end()`.
- `loop()` OTA reboot handler (lines 305–310):
  - Opens `kPoleNvsNamespace`, calls `prefs.putUInt(kKeyOtaPendingSess, gNode->pendingOtaSessionId())`, and calls `prefs.end()` before `ESP.restart()`.

---

## 10. Native Test Results

Command executed sequentially after all code edits: `pio test -e native`

- **Exit Code:** `0`
- **Total Suites:** `5 / 5` PASSED (`21 / 21` test cases succeeded in `00:00:27.162`)

| Suite | Passed / Total | Duration | Test Cases |
|---|---:|---:|---|
| `native:test_phase1` | `5 / 5` | `5.921s` | `test_fixed_lora_parameters`, `test_supplied_gateway_pins_preserved_and_conflicts_detected`, `test_credential_validation_and_redaction`, `test_telegram_paginator_enforces_limits_and_navigation`, `test_telegram_router_auth_wifi_and_online_tracker` |
| `native:test_phase2` | `4 / 4` | `8.529s` | `test_link_quality_parent_selection_and_hysteresis`, `test_multihop_mesh_3_levels_bidirectional_and_route_recovery`, `test_registration_duplicate_protection_delete_redetect_and_restore`, `test_dedup_and_ttl_loop_prevention` |
| `native:test_phase3` | `4 / 4` | `3.992s` | `test_aes128_gcm_nist_test_vectors`, `test_relay_gpio_and_polarity_enforcement`, `test_telegram_directory_and_nested_pole_control`, `test_latest_command_supersession_replay_rejection_and_end_to_end_ack` |
| `native:test_phase4` | `4 / 4` | `5.289s` | `test_zmpt101b_calibration_disconnection_and_rms_accuracy`, `test_offline_detection_single_alerts_and_parent_recovery_grace`, `test_individual_schedule_time_sync_and_power_restart_recovery`, `test_parent_child_heartbeat_forwarding_and_loss` |
| `native:test_phase5` | `4 / 4` | `3.431s` | `test_sha256_and_esp_chip_header_validation`, `test_telegram_ota_menu_auth_and_url_validation`, `test_indirect_3hop_pole_ota_missing_chunk_recovery_and_reboot_verify`, `test_corrupted_ota_rejected_and_all_pole_campaign_handles_unreachable` |

*(Note: No NVS hardware unit tests run under `[env:native]` because ESP32 `Preferences` is guarded by `#if !defined(MSCB_NATIVE_TEST)`; NVS lifecycle behavior is verified via ESP32 target compilation and static NVS handle lifecycle inspection.)*

---

## 11. Gateway Firmware Build Result

Command executed cleanly after all code edits: `pio run -e gateway_esp32s3`

- **Status:** `SUCCESS` (`00:04:25.055`)
- **Exit Code:** `0`
- **Compiler Errors:** `0`
- **Compiler Warnings:**
  1. `shared/src/link_quality.cpp:251:14` (GCC 14.2.0 `bits/stl_algo.h:1817` `-Warray-bounds=`): `std::sort` inlining note on `const NeighborEntry* list[12]` (`_S_threshold = 16` static branch warning; runtime size is bounded `<= 12`).
  2. `.pio/libdeps/gateway_esp32s3/LoRa/src/LoRa.cpp:277` & `:283` (`-Wdeprecated-declarations`): third-party `sandeepmistry/LoRa @ 0.8.0` uses `B111` and `B1000` instead of `0b111` / `0b1000`.
- **Memory & Firmware Size:**
  - **RAM:** `15.2%` (`49,936` bytes used of `327,680` bytes)
  - **Flash:** `36.5%` (`1,221,569` bytes used of `3,342,336` bytes)
  - `.pio/build/gateway_esp32s3/firmware.bin`: `1,244,992` bytes
  - `.pio/build/gateway_esp32s3/firmware.elf`: `18,804,956` bytes

---

## 12. Pole Firmware Build Result

Command executed cleanly after all code edits: `pio run -e pole_esp32`

- **Status:** `SUCCESS` (`00:02:32.747` full compile / `00:00:04.752` clean re-check)
- **Exit Code:** `0`
- **Compiler Errors:** `0`
- **Compiler Warnings:**
  1. `shared/src/link_quality.cpp:251:14` (GCC 14.2.0 `bits/stl_algo.h:1817` `-Warray-bounds=`): same `std::sort` static `_S_threshold = 16` note on `list[12]`.
  2. `.pio/libdeps/pole_esp32/LoRa/src/LoRa.cpp:277` & `:283` (`-Wdeprecated-declarations`): third-party `sandeepmistry/LoRa @ 0.8.0` uses `B111` / `B1000`.
- **Memory & Firmware Size:**
  - **RAM:** `7.0%` (`22,820` bytes used of `327,680` bytes)
  - **Flash:** `26.2%` (`343,760` bytes used of `1,310,720` bytes)
  - `.pio/build/pole_esp32/firmware.bin`: `352,928` bytes
  - `.pio/build/pole_esp32/firmware.elf`: `8,021,924` bytes

---

## 13. Gateway ESP32-S3 Pin-Conflict Investigation

**Status:** **Hardware Blocker Confirmed — Investigation Only (No Code Changed)**

Verified against `esp32-s3-devkitc-1.json`, `variants/esp32s3/pins_arduino.h`, and `soc/esp32s3/include/soc/soc_caps.h`:
- **Selected Board:** `Espressif ESP32-S3-DevKitC-1-N8 (8 MB QD, No PSRAM)` with `-DARDUINO_USB_MODE=1`.
- **Supplied Mapping (`gateway/include/gateway_pins.h`):** `NSS=5`, `RST=14`, `DIO0=2`, `SCK=18`, `MISO=19`, `MOSI=23`.
- **Confirmed Fatal Conflicts:**
  1. **`MOSI = GPIO 23`:** Invalid on all ESP32-S3 silicon (`SOC_GPIO_VALID_GPIO_MASK` explicitly clears `BIT22 | BIT23 | BIT24 | BIT25`).
  2. **`MISO = GPIO 19`:** Native USB `D-` (`kEsp32S3UsbDmPin = 19`) while `ARDUINO_USB_MODE=1` is active for USB Serial/JTAG console, serial provisioning, and flashing.
- **Result:** **Gateway LoRa hardware is NOT ready.** `LoraRadio::begin()` refuses SPI/LoRa initialization with `LoraInitStatus::PIN_CONFLICT`.

---

## 14. Proposed Pin Mapping Requiring Owner Approval

Full details and wiring table are documented separately in **`GATEWAY_LORA_PIN_PROPOSAL.md`**.

- **Recommended Minimal-Change Mapping (Option A — 2 physical wires moved):**
  - `NSS = GPIO 5` *(unchanged)*
  - `RST = GPIO 14` *(unchanged)*
  - `DIO0 = GPIO 2` *(unchanged)*
  - `SCK = GPIO 18` *(unchanged)*
  - `MISO = GPIO 13` *(move physical wire from `GPIO 19` → `GPIO 13`)*
  - `MOSI = GPIO 11` *(move physical wire from `GPIO 23` → `GPIO 11`)*
- Both `GPIO 11` (`MOSI`) and `GPIO 13` (`MISO`) are standard ESP32-S3 variant FSPI pins (`pins_arduino.h`), valid in `SOC_GPIO_VALID_GPIO_MASK`, and free of Flash/PSRAM (`26–37`), USB (`19/20`), UART0 (`43/44`), RGB LED (`48`), and strapping (`0/3/45/46`) conflicts.
- **Pending Owner Approval:** `gateway/include/gateway_pins.h` and `gateway/src/lora_radio.cpp` remain untouched until owner approves the wiring change.

---

## 15. Relay and ZMPT101B Safety Status

Inspected in `pole/include/pole_pins.h`, `pole/src/relay_driver.cpp`, and `pole/src/zmpt_sensor.cpp`:

| Component | Current Setting | Safety State |
|---|---|---|
| **Relay Pin** | `POLE_RELAY_PIN = 26` | Valid ESP32 output GPIO (`kEsp32OutputMask` / `SOC_GPIO_VALID_OUTPUT_GPIO_MASK`); **GPIO 28** is explicitly excluded and rejected (`AckExecStatus::INVALID_GPIO`). |
| **Relay Polarity** | `POLE_RELAY_POLARITY = MSCB_RELAY_POLARITY_UNCONFIRMED (0)` | **Protected / Switching Blocked:** `RelayDriver::begin()` returns `false` and `applyCommand()` returns `AckExecStatus::RELAY_UNCONFIGURED` (`RelayOutputState::UNKNOWN`) without driving the GPIO. |
| **ZMPT101B ADC Pin** | `POLE_ZMPT_ADC_PIN = 34` | Valid ESP32 ADC1 input-only GPIO (`32, 33, 34, 35, 36, 39` allowed). |
| **ZMPT101B Calibration** | `POLE_ZMPT_CALIBRATION_VERIFIED = 0`, `POLE_ZMPT_SENSITIVITY = 0.0f`, `POLE_ZMPT_VREF = 3.3f` | **Protected / Uncalibrated:** `processRawSamples()` checks DC midpoint bias (`400..3700` raw) and returns `UNCALIBRATED` (or `DISCONNECTED` if bias invalid); never fabricates 230V values. |

### Exact Configuration Required for Subsequent Physical Calibration / Commissioning
Once physical Pole hardware is verified on the bench, pass the verified hardware flags in `platformio.ini` (`[env:pole_esp32]` `build_flags`) or `pole/include/pole_pins.h`:
- **Relay (after verifying module trigger level):**
  - Active-high relay module: `-DPOLE_RELAY_PIN=26 -DPOLE_RELAY_POLARITY=1` (`MSCB_RELAY_POLARITY_ACTIVE_HIGH`)
  - Active-low relay module: `-DPOLE_RELAY_PIN=26 -DPOLE_RELAY_POLARITY=2` (`MSCB_RELAY_POLARITY_ACTIVE_LOW`)
- **ZMPT101B (after measuring true AC RMS with a calibrated multimeter and computing `sensitivity = AC_Vrms / ADC_Vrms`):**
  - `-DPOLE_ZMPT_ADC_PIN=34 -DPOLE_ZMPT_CALIBRATION_VERIFIED=1 -DPOLE_ZMPT_SENSITIVITY=<measured_ratio>f -DPOLE_ZMPT_VREF=3.3f`

---

## 16. Remaining Critical Blockers

### Completed Software Repairs (This Phase)
1. Fixed Gateway `ConfigStore::begin()` NVS read order for `tz_off`, `gw_ota_url`, `pl_ota_url`, and `gw_ota_pnd`.
2. Fixed Pole `loadSavedConfig()` NVS read order for `ota_psess`.
3. Verified all 21 native unit tests and both ESP32-S3 Gateway and ESP32 Pole firmware builds succeed cleanly.

### Pending Hardware & Subsequent Phase Blockers
1. **Gateway LoRa Hardware Blocker:** Owner approval and physical rewiring of Gateway LoRa `MISO` (`GPIO 19 → GPIO 13`) and `MOSI` (`GPIO 23 → GPIO 11`) on the ESP32-S3-DevKitC-1 before `gateway_pins.h` can be updated and LoRa RF can operate.
2. **Pole Hardware Commissioning:** Physical verification of Pole relay polarity (`ACTIVE_HIGH` vs `ACTIVE_LOW`) and physical ZMPT101B AC calibration before enabling relay switching or calibrated voltage reporting.
3. **Physical Bench Verification:** No physical ESP32-S3 / ESP32 hardware was flashed or tested in this repair pass; end-to-end NVS reboot persistence, Wi-Fi/Telegram TLS, live LoRa multi-hop mesh, and OTA reboot verification remain pending physical bench testing.
4. **Future Software Repair Phases (Deferred per Stop Condition):** Any further software repairs (such as OTA nonce / OTA chunk recovery improvements) remain unstarted awaiting explicit owner instructions.
