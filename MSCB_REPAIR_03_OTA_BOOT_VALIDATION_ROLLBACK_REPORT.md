# MSCB — Repair 03: OTA Boot Validation, Rollback Safety & Firmware Recovery Report

**Repository:** Current MSCB repository (`https://github.com/Swiftify0099/MSCB.git`)  
**Branch:** `main` (`fa79cb599db65624f34c3a68906ce7eb4f454ade`)  
**Date:** `2026-12-06`  
**Mode:** Existing project repair only (hardware flashing strictly prohibited)

---

## 1. Original Root Cause

Two complementary boot-validation and rollback-safety defects existed across the Pole and Gateway firmware:

1. **Premature Unconditional Mark-Valid on Pole (`pole/src/main.cpp:303` pre-repair):**
   - `setup()` called `esp_ota_mark_app_valid_cancel_rollback()` unconditionally immediately after `loadSavedConfig(*gNode)`, **before** `initPoleLora()`, before verifying `loadSavedConfig()` actually opened NVS (`Preferences::begin()`), before checking `NonceManager` / AES-128-GCM security state (`node.isSecurityReady()` / `node.securityStatus()`), before checking `esp_ota_get_state_partition()`, and without checking the `esp_err_t` return value.
   - If `initPoleLora()` failed (`gRadioReady == false`), NVS failed, or `NonceManager` failed closed, the defective trial image had already been marked `ESP_OTA_IMG_VALID`, preventing ESP-IDF bootloader rollback while `loop()` spun indefinitely on `if (!gNode || !gRadioReady) { delay(50); return; }`.

2. **Premature / Connectivity-Coupled Mark-Valid on Gateway (`gateway/src/gateway_ota.cpp:35` & `gateway/src/telegram_service.cpp:346` pre-repair):**
   - `GatewayOtaManager::confirmBootIfPending()` called `esp_ota_mark_app_valid_cancel_rollback()` unconditionally without checking `esp_ota_get_state_partition()` or the `esp_err_t` return code.
   - Moreover, `confirmBootIfPending()` was only invoked inside `TelegramService::step()` **after** Wi-Fi connected, `bot_->getMe()` succeeded, and the Telegram Gateway Online message succeeded. If Wi-Fi, Internet, or Telegram was unavailable at boot, a locally healthy Gateway image stayed in `ESP_OTA_IMG_PENDING_VERIFY` indefinitely and would be aborted/rolled back by the bootloader on reboot.

3. **Rollback Session Confusion Risk (`ota_psess` / `gw_ota_pnd`):**
   - Neither Pole (`ota_psess`) nor Gateway (`gw_ota_pnd`) persisted the expected target OTA partition address (`ota_tpart` / `gw_ota_tp`) or rollback state (`ota_rbsess` / `gw_ota_rb`).
   - If a trial OTA image failed or crashed before validation and the bootloader rolled back to the prior valid image, the old image could boot with `ota_psess != 0` (or `gw_ota_pnd == true`) and falsely transmit `INSTALLED_VERIFIED` (or report `"Gateway OTA Update CONFIRMED & Verified"`).

4. **Missing Verification Gate on Pole `INSTALLED_VERIFIED` (`pole/src/pole_mesh_node.cpp:366` pre-repair) & Non-Idempotent `ROLLBACK_DETECTED` (`shared/src/ota_protocol.cpp:659` pre-repair):**
   - `PoleMeshNode::tick()` sent `INSTALLED_VERIFIED` whenever `otaPendingVerifySession_ != 0` and a Parent attached, without verifying that local boot health validation had passed and `esp_ota_mark_app_valid_cancel_rollback()` succeeded.
   - `OtaCampaignManager::handlePoleStatus()` did not guard duplicate terminal failure statuses (`ROLLBACK_DETECTED` / `FAILED_*`), so duplicate packets could call `advanceToNextJob()` repeatedly.

---

## 2. Existing OTA Boot Lifecycle (Audited Pre-Repair & Repaired)

### Pre-Repair Pole Path
1. `PoleOtaReceiver::onChunk()` verifies 24-byte ESP32 header + SHA-256 and commits flash via `Update.end(false)` -> `esp_ota_set_boot_partition(nextPart)`.
2. `PoleMeshNode::handleOtaChunk()` persists `ota_psess` in NVS and sets `otaRebootPending_ = true`.
3. `pole/src/main.cpp` `loop()` verifies `ota_psess` readback and calls `ESP.restart()`.
4. On reboot, `setup()` called `loadSavedConfig()`, **unconditionally** called `esp_ota_mark_app_valid_cancel_rollback()` at line 303, and only afterward called `initPoleLora()` at line 320.
5. `PoleMeshNode::tick()` transmitted `INSTALLED_VERIFIED` without checking local boot validation completion.

### Repaired Lifecycle (Pole & Gateway)
```text
New OTA written & verified (header + SHA-256)
  -> Persist ota_psess + ota_tpart (Pole) / gw_ota_pnd + gw_ota_tp (Gateway) -> ESP.restart()
  -> Bootloader transitions otadata ESP_OTA_IMG_NEW -> ESP_OTA_IMG_PENDING_VERIFY
  -> OtaBootValidator::begin() inspects esp_ota_get_state_partition() & running vs target partition
  -> Local health checks run (bounded timeout, NO Gateway/Parent/Wi-Fi/Internet/Telegram dependency)
     |-- PASS -> esp_ota_mark_app_valid_cancel_rollback() -> verify ESP_OK & non-PENDING_VERIFY
     |        -> APP_MARKED_VALID -> GW_CONFIRM_PENDING (ota_psess preserved)
     |        -> Pole sends INSTALLED_VERIFIED when Parent attached (controlled 5s retry)
     |        -> Gateway sends authenticated OTA_VERIFY_ACK
     |        -> Pole validates ACK & clears ota_psess + ota_tpart -> GW_CONFIRM_ACKNOWLEDGED
     |-- FAIL -> Move ota_psess -> ota_rbsess (clear ota_psess/ota_tpart)
     |        -> esp_ota_check_rollback_is_possible()
     |           |-- true  -> esp_ota_mark_app_invalid_rollback_and_reboot()
     |           |-- false / API error -> ROLLBACK_FAILED (critical error, never marks valid)
     |-- UNCONTROLLED RESET BEFORE VALIDATION -> Bootloader sets PENDING_VERIFY -> ABORTED, boots prior slot
              -> Prior image detects runningAddr != ota_tpart -> ROLLED_BACK_RECOVERY
              -> Reports ROLLBACK_DETECTED (never INSTALLED_VERIFIED)
```

---

## 3. Actual Bootloader Rollback Support Evidence

Verified directly in the installed PlatformIO Arduino-ESP32 framework packages (`framework-arduinoespressif32 @ 3.3.12`) and precompiled bootloader ELFs (not inferred from compilation alone):

1. **SDK Configuration:**
   - `framework-arduinoespressif32-esp32-libs/sdkconfig:286`: `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`
   - `framework-arduinoespressif32-esp32-libs/dio_qspi/include/sdkconfig.h:264`: `#define CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE 1` (and `qio_qspi/include/sdkconfig.h:264`)
   - `framework-arduinoespressif32-esp32s3-libs/sdkconfig:424`: `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`
   - `framework-arduinoespressif32-esp32s3-libs/*/include/sdkconfig.h:404`: `#define CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE 1`
2. **Prebuilt Bootloader Binary Verification (`xtensa-esp32-elf-objdump` / `xtensa-esp32s3-elf-objdump`):**
   - `bootloader_dio_40m.elf` (`pole_esp32`) `bootloader_utility_get_selected_boot_partition`: contains `write_otadata` transitions writing `ota_state = 1` (`ESP_OTA_IMG_PENDING_VERIFY`) at `0x40079b0a` and `ota_state = 4` (`ESP_OTA_IMG_ABORTED`) at `0x40079a7d` / `0x40079a91`.
   - `bootloader_dio_80m.elf` (`gateway_esp32s3`) `bootloader_utility_get_selected_boot_partition`: contains `write_otadata` transitions writing `ota_state = 1` (`ESP_OTA_IMG_PENDING_VERIFY`) at `0x403ccf24`/`0x403ccf3a` and `ota_state = 4` (`ESP_OTA_IMG_ABORTED`) at `0x403ccead`/`0x403ccec1`.
3. **Application Image Descriptor Verification:**
   - Inspected built `.pio/build/pole_esp32/firmware.bin` and `.pio/build/gateway_esp32s3/firmware.bin`: both contain valid `esp_app_desc_t` magic `0xABCD5432` at offset `0x20`, confirming `esp_ota_get_partition_description()` is operational.
4. **OTA APIs in `libapp_update.a`:**
   - Verified `esp_ota_get_state_partition`, `esp_ota_mark_app_valid_cancel_rollback`, `esp_ota_mark_app_invalid_rollback_and_reboot`, `esp_ota_check_rollback_is_possible`, `esp_ota_get_running_partition`, `esp_ota_get_next_update_partition`, `esp_ota_get_last_invalid_partition`, `esp_ota_get_partition_description`, and `esp_ota_set_boot_partition` are present and linked.
   - Note from `esp_ota_ops.h:81-83`: if the running app remains in `ESP_OTA_IMG_PENDING_VERIFY`, `esp_ota_begin()` returns `ESP_ERR_OTA_ROLLBACK_INVALID_STATE`.

---

## 4. Actual Partition-Table and OTA Configuration Findings

Inspected directly from `.pio/build/pole_esp32/partitions.bin` and `.pio/build/gateway_esp32s3/partitions.bin` (matching Arduino-ESP32 `default.csv` and `default_8MB.csv`; `platformio.ini` was not altered):

| Target | Partition | Type / SubType | Offset | Size |
|---|---|---|---:|---:|
| `pole_esp32` | `nvs` | `0x01 / 0x02` | `0x009000` | `20,480` bytes |
| `pole_esp32` | `otadata` | `0x01 / 0x00` | `0x00e000` | `8,192` bytes |
| `pole_esp32` | `app0` | `0x00 / 0x10 (ota_0)` | `0x010000` | `1,310,720` bytes |
| `pole_esp32` | `app1` | `0x00 / 0x11 (ota_1)` | `0x150000` | `1,310,720` bytes |
| `pole_esp32` | `spiffs` | `0x01 / 0x82` | `0x290000` | `1,441,792` bytes |
| `pole_esp32` | `coredump` | `0x01 / 0x03` | `0x3f0000` | `65,536` bytes |
| `gateway_esp32s3` | `nvs` | `0x01 / 0x02` | `0x009000` | `20,480` bytes |
| `gateway_esp32s3` | `otadata` | `0x01 / 0x00` | `0x00e000` | `8,192` bytes |
| `gateway_esp32s3` | `app0` | `0x00 / 0x10 (ota_0)` | `0x010000` | `3,342,336` bytes |
| `gateway_esp32s3` | `app1` | `0x00 / 0x11 (ota_1)` | `0x340000` | `3,342,336` bytes |
| `gateway_esp32s3` | `spiffs` | `0x01 / 0x82` | `0x670000` | `1,572,864` bytes |
| `gateway_esp32s3` | `coredump` | `0x01 / 0x03` | `0x7f0000` | `65,536` bytes |

Both targets contain `otadata` (`0x2000` bytes) and dual OTA app slots (`ota_0`, `ota_1`).

---

## 5. Exact Early Mark-Valid Call Locations Before Repair

1. **Pole:** `pole/src/main.cpp:303` inside `setup()` (immediately after `loadSavedConfig(*gNode)`, before `initPoleLora()` at line 320, with no `esp_ota_get_state_partition()` check and no `esp_err_t` check).
2. **Gateway:** `gateway/src/gateway_ota.cpp:35` inside `GatewayOtaManager::confirmBootIfPending()`, called only from `gateway/src/telegram_service.cpp:346` after Wi-Fi + Telegram `getMe()` + Gateway Online message send succeeded, with no `esp_ota_get_state_partition()` check and no `esp_err_t` check.

**Post-repair repository-wide audit:** `esp_ota_mark_app_valid_cancel_rollback()` now appears in **exactly one location** (`shared/src/ota_boot_validator.cpp:113`), called exclusively by `OtaBootValidator::evaluate()` after verifying `PENDING_VERIFY` state and passing all required local health checks.

---

## 6. Final Boot-Validation State Machine

Implemented in `shared/include/ota_boot_validator.h` and `shared/src/ota_boot_validator.cpp` (`OtaBootValidator` / `OtaBootState`):

- `UNINITIALIZED`
- `NORMAL_VALID_BOOT`: Running image is not `PENDING_VERIFY` (`VALID` / `UNDEFINED` / `NOT_FOUND`) and no pending/rollback session exists. Never re-calls `esp_ota_mark_app_valid_cancel_rollback()`.
- `TRIAL_BOOT_FIRST_BOOT`: Initial boot state when `esp_ota_get_state_partition()` returns `ESP_OTA_IMG_PENDING_VERIFY`.
- `PENDING_VERIFICATION`: Explicit pending-verification trial state before validation runs.
- `LOCAL_HEALTH_RUNNING`: Local health validation executing within bounded timeout.
- `LOCAL_HEALTH_PASSED`: All required local health checks succeeded; ready to invoke `esp_ota_mark_app_valid_cancel_rollback()`.
- `APP_MARKED_VALID`: `esp_ota_mark_app_valid_cancel_rollback()` returned `ESP_OK` and post-call `esp_ota_get_state_partition()` is no longer `PENDING_VERIFY`.
- `LOCAL_HEALTH_FAILED`: Local health check failed or exceeded `healthCheckTimeoutMs` (`10000` ms default).
- `ROLLBACK_REQUESTED`: Pre-rollback session cleanup executed and `esp_ota_mark_app_invalid_rollback_and_reboot()` invoked.
- `ROLLBACK_FAILED`: `esp_ota_check_rollback_is_possible()` returned `false` or rollback API returned an error; never marks image valid or reports restored firmware.
- `GW_CONFIRM_PENDING`: Local firmware validated & marked valid; waiting for Gateway `OTA_VERIFY_ACK` while `ota_psess` (Pole) or `gw_ota_pnd` (Gateway) remains persisted.
- `GW_CONFIRM_ACKNOWLEDGED`: Authenticated Gateway confirmation received and persisted marker cleared.
- `ROLLED_BACK_RECOVERY`: Non-trial boot detected a rolled-back OTA attempt (`ota_rbsess != 0`, `runningPartition.address != ota_tpart`, or `lastInvalidPartition != 0`).

---

## 7. Local Health Checks and Timeout Rules

- **Bounded Timeout:** `OtaBootValidatorConfig::healthCheckTimeoutMs = 10000` ms (`10s`).
- **Pole (`pole/src/main.cpp::evaluatePoleBootValidation()`):**
  - *Firmware & Partition:* `runningPartitionValid`, `appDescReadable`, `sessionMatchesTarget` (`running.address == ota_tpart` when `ota_psess` and `ota_tpart` are set).
  - *NVS & Config:* `Preferences::begin(kPoleNvsNamespace, false)` succeeded (`nvsOpened`), valid 48-bit Pole ID (`selfId >= 2`), valid `boot_epoch`, `reg_state`, `desiredRelayOn`, schedule validation, and non-corrupt `mesh_key`.
  - *Cryptographic Security:* On trial boot (`isTrialBoot()`) or when `mesh_key` is present in NVS, requires `node.isSecurityReady()` and `node.securityStatus() == NonceManagerStatus::READY` (missing/corrupted `NonceManager` fails closed and rejects the image).
  - *LoRa Radio:* `gRadioReady == true` (`SPI.begin` + `LoRa.begin(433E6)` + RF config + `LoRa.receive()`).
  - *Mesh & Electrical Safety:* `gNode != nullptr`, `relay().isPinValid()`, `voltageSensor().begin()` (`zmptPinValid`). Relay polarity `UNCONFIRMED` continues to block GPIO driving safely without triggering false rollback, and relays are never switched ON for validation.
  - *Explicitly Excluded:* No dependency on mesh Parent (`hasParent()`), nearby Poles, Gateway reachability, Internet, or Telegram.
- **Gateway (`gateway/src/gateway_app.cpp::evaluateGatewayBootValidation()`):**
  - *Firmware & Partition:* `runningPartitionValid`, `appDescReadable`, `sessionMatchesTarget`.
  - *NVS, Config & Storage:* `ConfigStore::begin()` succeeded (`nvsOpened`, `gatewayId` non-empty) and `PoleRegistryStore::begin()` succeeded (`storageHealthy`, LittleFS mounted and registry JSON valid).
  - *Cryptographic Security:* When `cfg.hasMeshKey()`, requires `gatewayMesh_.isSecurityReady()` and `NonceManagerStatus::READY`.
  - *Radio / Mesh / Services:* `gatewayMesh_.isOperational()` (`cmdMutex_`, `noticeQueue_`), `telegramServiceOk_` (queues and task initialized), and radio initialized unless `LoraRadio::status() == LoraInitStatus::PIN_CONFLICT` (preserving documented `GATEWAY_LORA_PIN_PROPOSAL.md` hardware pin block).
  - *Explicitly Excluded:* Wi-Fi connection, Internet access, and Telegram API (`getMe()`) are NOT required for local Gateway health validation.

---

## 8. Rollback Implementation and Error Handling

- Rollback is only permitted when `initialImageState_ == OtaPartitionImageState::PENDING_VERIFY`; already-valid images are never marked invalid.
- `Esp32OtaBootPlatform::markAppValidCancelRollback()` checks `esp_ota_mark_app_valid_cancel_rollback() == ESP_OK` and re-reads `esp_ota_get_state_partition(running, &postState)` to confirm the slot did not remain `ESP_OTA_IMG_PENDING_VERIFY`.
- On local validation failure in `PENDING_VERIFY`:
  1. `preRollbackCb_` moves `ota_psess -> ota_rbsess` and clears `ota_psess`/`ota_tpart` (Pole) or sets `gw_ota_rb = true` and clears `gw_ota_pnd`/`gw_ota_tp` (Gateway).
  2. `esp_ota_check_rollback_is_possible()` is checked first; if `false`, transitions directly to `ROLLBACK_FAILED` (`lastApiError = -1`).
  3. Calls `esp_ota_mark_app_invalid_rollback_and_reboot()`; if it returns instead of rebooting, stores the `esp_err_t` in `lastApiError_` and transitions to `ROLLBACK_FAILED` without marking the image valid or reporting success.

---

## 9. Gateway Findings

- **Fixed:** Gateway no longer waits for Telegram/Wi-Fi to mark a healthy OTA firmware valid, no longer calls `esp_ota_mark_app_valid_cancel_rollback()` on every reconnect, validates `esp_err_t` and post-call state, records `gw_ota_tp` (`kKeyGwOtaTpart`) and `gw_ota_rb` (`kKeyGwOtaRb`) in `ConfigStore`, and accurately reports rollback vs confirmation when Telegram connects.
- **Preserved:** `GATEWAY_LORA_PIN_PROPOSAL.md` pin conflict (`GPIO 19`/`GPIO 23`) remains untouched pending owner approval.

---

## 10. Pole Findings

- **Fixed:** Removed the early unconditional `esp_ota_mark_app_valid_cancel_rollback()` from `pole/src/main.cpp` `setup()`; wired `OtaBootValidator` into `setup()`, `loop()`, and `PoleMeshNode`; gated `INSTALLED_VERIFIED` on `OtaBootValidator::canSendInstalledVerified()`; persisted `ota_tpart` alongside `ota_psess`; and added rollback recovery detection (`ota_rbsess` -> `OtaPoleStatusCode::ROLLBACK_DETECTED`, max 3 controlled reports, idempotent Gateway handling).

---

## 11. Repair 01A ACK Lifecycle Compatibility

- Preserved `ota_psess` persistence before reboot (`PoleMeshNode::handleOtaChunk()` + `pole/src/main.cpp` `loop()` readback check, plus `ota_tpart` readback check).
- Preserved non-clearing of `ota_psess` during startup `loadSavedConfig()`.
- `INSTALLED_VERIFIED` is blocked until local validation passes and `esp_ota_mark_app_valid_cancel_rollback()` succeeds, then retries at `5000` ms intervals when a Parent is attached.
- `ota_psess` and `ota_tpart` are cleared only after authenticated `OTA_VERIFY_ACK` is decrypted and validated (`originId == GATEWAY`, `finalDestId == selfId`, `targetPoleId == selfId`, `sessionId == otaPendingVerifySession_`, `ackStatus == CONFIRMED`).
- NVS clear failures remain recoverable via `otaNeedsNvsClear_` retry.

---

## 12. Repair 02 NonceManager Compatibility

- `OtaBootValidator` requires `NonceManagerStatus::READY` and `isSecurityReady()` when a mesh key is configured or on trial OTA boots; missing, corrupted, or readback-failed nonce state causes `LOCAL_HEALTH_FAILED` -> rollback rather than silent reset or unauthenticated operation.
- All 7 `seal*()` paths continue using centralized `NonceManager::allocateNonce()`.

---

## 13. Files Changed and Reasons

### New Files
- `shared/include/ota_boot_validator.h` — `OtaBootState` machine, `OtaLocalHealthChecks`, `IOtaBootPlatform`, `Esp32OtaBootPlatform`, and `OtaBootValidator`.
- `shared/src/ota_boot_validator.cpp` — Boot state machine, ESP-IDF OTA wrapper implementation, bounded timeout, and error-checked mark-valid / rollback transitions.
- `test/test_ota_boot_validation/test_ota_boot_validation.cpp` — Dedicated automated test suite for all boot-validation and rollback scenarios.
- `MSCB_REPAIR_03_OTA_BOOT_VALIDATION_ROLLBACK_REPORT.md` — This repair report.

### Modified Files
- `pole/include/pole_mesh_node.h` — Extended `IPoleOtaSessionStore` (backward-compatible defaults for `ota_tpart` / `ota_rbsess`), added `setOtaBootValidator()`, `isOtaBootAllowedToVerify()`, and rollback reporting state.
- `pole/src/pole_mesh_node.cpp` — Gated `INSTALLED_VERIFIED` on `isOtaBootAllowedToVerify()`, persisted `ota_tpart`, emitted `ROLLBACK_DETECTED` when rolled back, and notified `OtaBootValidator` on authenticated `OTA_VERIFY_ACK`.
- `pole/src/main.cpp` — Removed premature `esp_ota_mark_app_valid_cancel_rollback()` from `setup()`, extended `Esp32OtaSessionStore`, added `PoleBootContext` and `evaluatePoleBootValidation()`, and wired rollback/recovery handling.
- `shared/src/ota_protocol.cpp` — Made `OtaCampaignManager::handlePoleStatus()` idempotent for duplicate terminal failures (`ROLLBACK_DETECTED` / `FAILED_*`) and guarded `advanceToNextJob()`.
- `gateway/include/config_store.h`, `gateway/src/config_store.cpp` — Added persisted `gw_ota_tp` and `gw_ota_rb` read within `ConfigStore::begin()` before `prefs.end()`, plus readback-checked save helpers.
- `gateway/include/gateway_ota.h`, `gateway/src/gateway_ota.cpp` — Integrated `OtaBootValidator` into Gateway OTA, removed unconditional `esp_ota_mark_app_valid_cancel_rollback()` from `confirmBootIfPending()`, persisted target partition before reboot, and added rollback notice handling.
- `gateway/include/gateway_mesh.h`, `gateway/include/telegram_service.h`, `gateway/include/gateway_app.h`, `gateway/src/gateway_app.cpp` — Added Gateway local health validation in `begin()` / `loop()` independent of Wi-Fi/Telegram connectivity.

*(Untouched: `platformio.ini`, LoRa pin headers, relay polarity safety defaults, ZMPT101B calibration defaults, Telegram UI menus, and all Repair 01 / 01A / 02 code.)*

---

## 14. Tests Added and Exact Results

Added `test/test_ota_boot_validation/test_ota_boot_validation.cpp` (6 Unity test functions covering all 21 boot-validation/rollback scenarios + Gateway local-only validation).

**Sequential Command (`PLATFORMIO_SRC_DIR=C:\Users\panka\OneDrive\Desktop\MSCB`):** `pio test -e native`  
**Exit Code:** `0`  
**Total:** **`7 / 7` suites PASSED, `37 / 37` test cases PASSED, `0` failed (`48.719s`):**

| Suite | Passed / Total | Duration |
|---|---:|---:|
| `native:test_ota_boot_validation` | `6 / 6` | `13.074s` |
| `native:test_phase1` | `5 / 5` | `6.323s` |
| `native:test_phase2` | `4 / 4` | `10.250s` |
| `native:test_phase3` | `4 / 4` | `4.243s` |
| `native:test_phase4` | `4 / 4` | `4.799s` |
| `native:test_phase5` | `7 / 7` | `4.421s` |
| `native:test_security_nonce` | `7 / 7` | `5.611s` |

**Scope Distinction:**
- *Unit-tested:* `OtaBootValidator` state transitions, local health checks, bounded timeouts, `PoleMeshNode` `INSTALLED_VERIFIED` gating, `OTA_VERIFY_ACK` session clearing, and `OtaCampaignManager` `ROLLBACK_DETECTED` handling.
- *Simulated:* `MockOtaBootPlatform` simulates `ESP_OTA_IMG_PENDING_VERIFY`, `markAppValidCancelRollback()` / `markAppInvalidRollbackAndReboot()` API returns/failures, and bootloader `PENDING_VERIFY -> ABORTED` power-loss fallback; `MockBootOtaSessionStore` and `MemoryNonceStore` simulate NVS.
- *Not proven by native tests:* Physical ESP32/ESP32-S3 ROM/2nd-stage bootloader flash execution.

---

## 15. Gateway and Pole Firmware Builds

Executed sequentially after the final source edit (`PLATFORMIO_SRC_DIR=C:\Users\panka\OneDrive\Desktop\MSCB`):

### Gateway (`pio run -e gateway_esp32s3`)
- **Status:** `SUCCESS` (Exit Code `0`, `00:00:38.808` incremental / `00:04:44.924` full)
- **Errors:** `0`
- **Warnings:** `1` pre-existing GCC 14 `-Warray-bounds=` in `shared/src/link_quality.cpp:251` (`0` warnings in Repair 03 code)
- **RAM Usage:** `15.3%` (`50,184` / `327,680` bytes)
- **Flash Usage:** `36.9%` (`1,234,861` / `3,342,336` bytes)
- **Generated Binaries:**
  - `C:\Users\panka\OneDrive\Desktop\MSCB\.pio\build\gateway_esp32s3\firmware.bin` (`1,259,840` bytes)
  - `C:\Users\panka\OneDrive\Desktop\MSCB\.pio\build\gateway_esp32s3\firmware.elf` (`19,019,700` bytes)

### Pole (`pio run -e pole_esp32`)
- **Status:** `SUCCESS` (Exit Code `0`, `00:00:26.051` incremental / `00:02:12.617` full)
- **Errors:** `0`
- **Warnings:** `1` pre-existing GCC 14 `-Warray-bounds=` in `shared/src/link_quality.cpp:251` (`0` warnings in Repair 03 code)
- **RAM Usage:** `7.0%` (`23,020` / `327,680` bytes)
- **Flash Usage:** `27.4%` (`358,740` / `1,310,720` bytes)
- **Generated Binaries:**
  - `C:\Users\panka\OneDrive\Desktop\MSCB\.pio\build\pole_esp32\firmware.bin` (`369,856` bytes)
  - `C:\Users\panka\OneDrive\Desktop\MSCB\.pio\build\pole_esp32\firmware.elf` (`8,250,912` bytes)

---

## 16. Physical Hardware Tests Not Performed

No hardware was flashed or executed on physical ESP32/ESP32-S3 boards:
- Physical ESP32/ESP32-S3 bootloader `otadata` `NEW -> PENDING_VERIFY -> ABORTED` fallback on real power loss or `esp_ota_mark_app_invalid_rollback_and_reboot()`.
- Live 433 MHz LoRa OTA transfer, real `Update` flash write, live `INSTALLED_VERIFIED` -> `OTA_VERIFY_ACK` round-trip, and live `ROLLBACK_DETECTED` reporting.
- Real ESP32 NVS wear/brownout behavior for `ota_psess`, `ota_tpart`, `ota_rbsess`, `gw_ota_pnd`, `gw_ota_tp`, and `gw_ota_rb`.

---

## 17. Remaining Risks and Blockers

1. **Gateway LoRa Hardware Pin Blocker (Pre-Existing):** `GPIO 19`/`GPIO 23` conflict documented in `GATEWAY_LORA_PIN_PROPOSAL.md` remains unresolved awaiting owner hardware wiring approval.
2. **Pole Hardware Commissioning (Pre-Existing):** Relay polarity (`MSCB_RELAY_POLARITY_UNCONFIRMED`) and ZMPT101B AC calibration remain blocked until bench hardware commissioning.
3. **Physical Rollback Bench Verification Required:** While `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` and bootloader `PENDING_VERIFY`/`ABORTED` state machine instructions are verified in the prebuilt bootloader ELFs, physical two-slot OTA rollback must still be verified on bench hardware before field deployment.
4. **Upgrading From Pre-Repair-03 Firmware:** If a Pole running pre-Repair-03 firmware receives Repair 03 and Repair 03 executes a controlled rollback (`onPrePoleRollback()`), Repair 03 clears `ota_psess` before rebooting so the old pre-Repair-03 image cannot falsely send `INSTALLED_VERIFIED`; however, if Repair 03 suffers an uncontrolled crash before `onPrePoleRollback()` runs while booted from a pre-Repair-03 slot, the pre-Repair-03 image lacks `ota_tpart` inspection. Once both `ota_0` and `ota_1` contain Repair 03+, both controlled and uncontrolled rollbacks are handled deterministically.

---

## 18. Git Safety Verification

- `git diff --check`: Exit Code `0` (no whitespace issues).
- `platformio.ini`: Unmodified.
- `git status --short --branch`: Preserved all prior uncommitted Repair 01, Repair 01A, and Repair 02 changes alongside Repair 03 files on `main`.
- **No `git reset`, `git clean`, `git checkout`, `git restore`, `git commit`, `git push`, or hardware flashing was performed.**
