# MSCB — REPAIR 06E REPORT
## Gateway Serial Command Access, `SHOW_CONFIG` Failure & Relay Diagnostic Visibility

---

## 1. Exact Source Cause of Missing `SHOW_CONFIG` Response

Inspection of [gateway/src/gateway_app.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_app.cpp) confirmed the blocking control-flow defect in `GatewayApp::loop()` alongside USB/Serial visibility factors:

1. **Blocking `GatewayApp::loop()` ordering (primary firmware cause):**
   In the pre-06E `GatewayApp::loop()`, `evaluateGatewayBootValidation()` and the fatal boot-halt early return ran **before** `configStore_.pollSerialProvisioning()`:
   - In `GatewayApp::evaluateGatewayBootValidation()`, `checks.radioRequired = true` and `checks.radioInitialized = loraRadio_.isReady()`.
   - Whenever OTA trial boot validation failed (for example, LoRa `PIN_CONFLICT`/`INIT_FAILED`, missing `NonceManager`, or unavailable storage) and `OtaBootValidator` halted in `LOCAL_HEALTH_FAILED` or `ROLLBACK_FAILED`, `GatewayApp::loop()` hit `delay(50); return;` on every loop iteration **before** `configStore_.pollSerialProvisioning()` could execute.
   - As a result, typing `SHOW_CONFIG`, `SHOW_RELAY_DIAG`, or any safe Serial provisioning command (`SET_WIFI`, `SET_TOKEN`, `SET_ADMIN`, `SET_MESH_KEY`, `SET_GWID`) produced zero output on the Gateway Serial Monitor while Pole Serial Monitor on `COM10` continued responding (because `pole/src/main.cpp` already called `pollSerialProvisioning()` before `evaluatePoleBootValidation()`).
2. **Incomplete `SHOW_CONFIG` payload & startup visibility:**
   - `SHOW_CONFIG` previously emitted `[Provision]` and `[GatewayMeshDiag]`/`[GatewayCmd]`, but lacked `[GatewayConfig]` (OTA boot state, ConfigStore/Registry init status, Gateway local health state), lacked `beacon_tx`, `discovery_rx`, `discovery_fail`, `new_pending`, `reg_persist_fail`, `tg_notice_ok`/`tg_notice_fail` in `[GatewayMeshDiag]`, and lacked last failure detail in `[GatewayCmd]`.
   - On ESP32-S3 (`esp32-s3-devkitc-1`), `ARDUINO_USB_MODE=1` with `USB CDC On Boot` disabled routes `Serial` to **UART0** (the `UART`/`COM` Type-C connector on dual Type-C boards), so connecting the native `USB/OTG` Type-C connector without matching `USB CDC On Boot` settings also suppresses Serial Monitor traffic.

---

## 2. Gateway Loop Ordering Before and After

Authoritative loop coordination is now implemented in `mscb::executeGatewayLoopIteration()` ([gateway_app.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_app.h#L42-L64)) and invoked directly by `GatewayApp::loop()` ([gateway_app.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_app.cpp#L611-L644)):

| Order | Before (Pre-06E) | After (Repair 06E) |
|---|---|---|
| **1** | `evaluateGatewayBootValidation()` | **`configStore_.pollSerialProvisioning()`** *(safe Serial diagnostics & provisioning always run first)* |
| **2** | Fatal halt check (`LOCAL_HEALTH_FAILED` / `ROLLBACK_FAILED`) → `delay(50); return;` | **`evaluateGatewayBootValidation()`** *(OTA boot validation preserved unchanged)* |
| **3** | `configStore_.pollSerialProvisioning()` *(unreachable during halt)* | **Boot validation gate:** if `!bv.isLocalValidationComplete()` or state is `LOCAL_HEALTH_FAILED` / `ROLLBACK_FAILED` / `ROLLBACK_REQUESTED` → log once, `delay(20); return;` *(Wi-Fi, Telegram, command dispatch, LoRa mesh remain stopped)* |
| **4** | `wifiManager_.poll()`, `processPendingTelegramActions()`, `gatewayMesh_.poll()`, `[Health]` | `wifiManager_.poll()`, `processPendingTelegramActions()`, `gatewayMesh_.poll()`, `[Health]` *(only when local validation is complete & not halted)* |

Additionally, `TelegramService::step()` ([telegram_service.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/telegram_service.cpp#L301-L308)) also short-circuits if `otaMgr_.bootValidator().state()` is `LOCAL_HEALTH_FAILED`, `ROLLBACK_FAILED`, or `ROLLBACK_REQUESTED`.

---

## 3. Serial Parser LF / CRLF Behaviour

Implemented in `SerialLineParser` and `GatewaySerialConsole` ([config_store.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/config_store.h#L74-L192), [config_store.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/config_store.cpp#L171-L416)) and shared verbatim by `ConfigStore::pollSerialProvisioning()`:

- **Line endings supported:**
  - Unix **LF** (`\n`)
  - Windows **CRLF** (`\r\n`)
  - Arduino IDE **Newline** (`\n`)
  - Arduino IDE **Both NL & CR** (`\r\n`)
- **Empty / whitespace-only lines:** Trimmed (`' '`, `'\t'`, `'\v'`, `'\f'`, `'\r'`) and ignored without invoking command handlers or error messages.
- **Partial commands:** Characters before `\n` remain buffered and are never prematurely executed.
- **Bounded input buffer:** Hard-capped at `SerialLineParser::kMaxLineBytes = 256` bytes. Excess bytes set `overflowed_ = true` without growing the buffer; when `\n` arrives, the oversized line is discarded with `[SerialParser] ERROR: Serial command exceeded max buffer (256 bytes); line discarded.` (never executing a truncated command) and the parser resets cleanly.
- **Visible secret-safe parser diagnostic:** Every completed command emits:
  `[SerialParser] Complete command received: cmd=<VERB_OR_UNRECOGNIZED> bytes=<N> (args redacted)`
  Only known command verbs (`SHOW_CONFIG`, `SHOW_RELAY_DIAG`, `SET_WIFI`, `SET_TOKEN`, `SET_ADMIN`, `SET_GWID`, `SET_MESH_KEY`, `SET_TZ`, `SET_GW_OTA_URL`, `SET_POLE_OTA_URL`) are printed; unrecognized input (including accidentally pasted raw tokens/keys) prints `cmd=<UNRECOGNIZED>` without echoing content.

---

## 4. Gateway Boot Validation State Handling

- **Preserved intact:** `OtaBootValidator` ([ota_boot_validator.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/ota_boot_validator.h), [ota_boot_validator.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/ota_boot_validator.cpp)) and `GatewayApp::evaluateGatewayBootValidation()` were **not** weakened.
- Failed trial firmware is **never** marked valid (`esp_ota_mark_app_valid_cancel_rollback` is never called on failed checks), rollback remains enforced, and fatal boot states (`LOCAL_HEALTH_FAILED`, `ROLLBACK_FAILED`, `ROLLBACK_REQUESTED`) continue blocking Wi-Fi polling, Telegram routing/actions, LoRa mesh beaconing/forwarding, and relay command dispatch.
- Only read-only diagnostics (`SHOW_CONFIG`, `SHOW_RELAY_DIAG`) and NVS credential/configuration recovery commands remain active over USB Serial.

---

## 5. Startup Diagnostics

`GatewayApp::begin()` ([gateway_app.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_app.cpp#L14-L248)) waits up to `1500 ms` for `!Serial` (0 ms overhead on UART0; allows native USB CDC host attach when enabled) and emits all required 115200-baud startup diagnostics without exposing any Wi-Fi password, Telegram token, or AES key:

- **Firmware banner:** `MSCB Smart Street Light Gateway (5.0.0-phase5)`
- **Board & software identity:** `Board: ... | Chip: ... | Target: ESP32-S3-WROOM + LoRa RA-02 433 MHz` and `[GatewayId] chip_mac=... usb_mode=... usb_cdc_on_boot=... baud=115200`
- **Startup state line (`[GatewayBoot]`):**
  - `gw_id`
  - `fw`
  - `config_store=OK|FAILED`
  - `pole_registry=OK|FAILED(active=...,pending=...,deleted=...)`
  - `lora=READY|PIN_CONFLICT|INIT_FAILED` and `lora_detail="..."`
  - `KEY_PRESENT|KEY_MISSING` and `KEY_FINGERPRINT=<16_HEX|NONE>`
  - `NONCE_MANAGER_READY|NONCE_MANAGER_FAILED` and `NONCE_FAILURE_REASON=<reason|NONE>`
  - `ota_boot_state=<state>(<image_state>)` and `ota_failure_reason="..."`
  - `gw_state=HEALTHY|DEGRADED|HALTED_BOOT_VALIDATION|VALIDATING`
- **Local hardware summary & CLI prompt:** `[Gateway] Local Hardware Health=...` and `[Gateway] Serial CLI ready at 115200 baud (send SHOW_CONFIG or SHOW_RELAY_DIAG; line ending: Newline or Both NL & CR).`

---

## 6. `SHOW_CONFIG` Output Fields

`SHOW_CONFIG` executes unconditionally without requiring LoRa, Wi-Fi, or Telegram readiness and outputs:

1. `[SerialParser] Complete command received: cmd=SHOW_CONFIG bytes=11 (args redacted)`
2. `[Provision]` with redacted secrets (`pass=<configured>|<unset>`, `tg_token=<configured>|<unset>`, `mesh_key=<configured>|<unset>`) and `KEY_FINGERPRINT`.
3. `[GatewayConfig]` ([config_store.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/config_store.cpp#L262-L288)):
   - `gw_id`, `fw`, `config_store`, `pole_registry(active,pending,deleted)`, `lora` (`READY`/`PIN_CONFLICT`/`INIT_FAILED`), `lora_detail`, `KEY_PRESENT`/`KEY_MISSING`, `KEY_FINGERPRINT`, `NONCE_MANAGER_READY`/`NONCE_MANAGER_FAILED`, `NONCE_FAILURE_REASON`, `ota_boot_state`, `ota_failure_reason`, `gw_health`.
4. `[GatewayMeshDiag]` ([config_store.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/config_store.cpp#L290-L320)):
   - `KEY_PRESENT`/`KEY_MISSING`, `KEY_FINGERPRINT`, `NONCE_MANAGER_READY`/`NONCE_MANAGER_FAILED`, `NONCE_FAILURE_REASON`, `sec_ready`, `lora_ready`, `lora` *(detailed LoRa status)*, `beacon_tx`, `discovery_rx`, `discovery_fail`, `new_pending`, `reg_persist_fail`, `tg_notice_ok`, `tg_notice_fail`, `cmd_tx`, `cmd_retry`, `cmd_timeout`, `ack_rx`, `ack_auth_fail`, `ack_unmatched`.
5. `[GatewayCmd]` per-Pole latest command ([config_store.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/config_store.cpp#L322-L348)):
   - `pole`, `cmd=#`, `seq`, `status`, `attempts`, `pole_tx`, `pole_ack`, `pole_timeout`, and `detail` (or `[GatewayCmd] none (no commands dispatched yet)`).

---

## 7. Pole Diagnostic Interpretation Guide

Existing Pole `SHOW_CONFIG` fields (`[PoleConfig]`, `[PoleSec]`, `[PoleStats]`) are preserved ([pole/src/main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp#L696-L806)), including Pole ID, `dio0_gpio=2`, `relay_gpio=26`, `relay_polarity`, `relay_init`, `parent`, `backup`, `hops`, `KEY_FINGERPRINT`, `NONCE_MANAGER_*`, `cmd_rx`, `auth_fail`, `exec_ok`, `exec_fail`, `ack_tx_done`, `ack_tx_fail`, `ack_retry`, and `no_parent`.

**Field interpretation rules for the owner:**

1. **`cmd_rx=0`:** No `RELAY_CMD` packet reached `handleRelayCommand()` on this Pole during the observed interval (check RF link, Gateway `lora_ready`, route/parent, or `DIO0=GPIO 2`).
2. **`auth_fail=0`:** Does **not** prove the Gateway and Pole AES keys match when `cmd_rx=0`; the encrypted command may never have arrived at this Pole.
3. **`KEY_PRESENT` + `NONCE_MANAGER_READY`:** Proves local cryptographic readiness on that individual board only — it does not prove the key matches peer boards.
4. **Key fingerprint comparison:** The Gateway's 16-hex `KEY_FINGERPRINT` from Gateway `SHOW_CONFIG` must match this Pole's `KEY_FINGERPRINT` character-for-character.
5. **`parent=GATEWAY`:** Proves Beacon-based parent selection (downlink beacon reception), **not** successful bidirectional relay command delivery.
6. **`Discovery report local TX OK`:** Proves the Pole's local `LoRa.endPacket()` completed on SPI, **not** that the Gateway actually received the packet (Gateway reception is confirmed only when `ROUTE_ASSIGN` arrives or the Pole appears in Gateway logs/Telegram).
7. **`relay_polarity=UNCONFIRMED`:** GPIO 26 **must** remain disabled (`UNCONFIRMED_DISABLED`, `relay_readback=N/A`); authenticated commands return `RELAY_UNCONFIGURED` rather than energizing GPIO 26.
8. **Physical ON/OFF verification:** Never claim physical relay ON/OFF without actual verified GPIO 26 readback (`gpioReadback` matching the commanded logic level and confirmed `RELAY_ACK`).

---

## 8. Multiple Pole ID Clarification

- Supplied Serial outputs showed two distinct hardware Pole IDs:
  - `84C394F57630`
  - `50D3F8F57630`
- These represent **separate physical ESP32 nodes** derived from distinct eFuse MAC addresses (`normalizePoleIdFromMac()`), and their diagnostic state, counters, NonceManager records, and `CommandManager` records are never merged.
- **Pole startup & config prefixing:** Every Pole startup line (`Pole <ID> | ...`) and config/diagnostic line (`[PoleConfig] id=<ID>`, `[PoleSec] id=<ID>`, `[PoleStats] id=<ID>`, `[PoleLastCmdDiag] id=<ID>`, `[PoleDiagHint] id=<ID>`, `[PoleCmdDiag] id=<ID>`, `[PoleMesh] id=<ID>`, `[PoleAck] id=<ID>`, `[PoleLoRa] id=<ID>`) in [pole/src/main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp) and [MSCB_Pole.ino](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/Pole/MSCB_Pole/MSCB_Pole.ino) now begins with its actual Pole Hardware ID.
- **Gateway command log clarity:** Gateway queueing (`[GatewayCmdQueue]`), dispatch attempts (`[Mesh] RELAY_CMD attempt:`), retry scheduling (`[Mesh] RELAY_CMD retry_sched=...`), ACKs (`[Mesh] RELAY_ACK rx=1 pole=...`), and `SHOW_CONFIG` (`[GatewayCmd] pole=...`) explicitly identify the target Pole ID.
- **Owner capture rule:** Always capture **one Pole Serial Monitor at a time** when diagnosing individual nodes (`84C394F57630` vs `50D3F8F57630`) so logs from different physical units are never mixed.

---

## 9. Files Changed

### Authoritative Sources & Tests (Repair 06E)
- [gateway/include/config_store.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/config_store.h)
- [gateway/src/config_store.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/config_store.cpp)
- [gateway/include/gateway_app.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_app.h)
- [gateway/src/gateway_app.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_app.cpp)
- [gateway/src/gateway_mesh.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_mesh.cpp)
- [gateway/src/telegram_service.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/telegram_service.cpp)
- [pole/include/pole_mesh_node.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_mesh_node.h)
- [pole/src/main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp)
- [test/test_gateway_serial_diag/test_gateway_serial_diag.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/test/test_gateway_serial_diag/test_gateway_serial_diag.cpp) *(new native test suite)*

### Synchronized Arduino IDE Mirror & Documentation
- [MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/config_store.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/config_store.h)
- [MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/config_store.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/config_store.cpp)
- [MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/gateway_app.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/gateway_app.h)
- [MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/gateway_app.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/gateway_app.cpp)
- [MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/gateway_mesh.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/gateway_mesh.cpp)
- [MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/telegram_service.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/telegram_service.cpp)
- [MSCB_Arduino_IDE/Pole/MSCB_Pole/src/pole_mesh_node.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/Pole/MSCB_Pole/src/pole_mesh_node.h)
- [MSCB_Arduino_IDE/Pole/MSCB_Pole/MSCB_Pole.ino](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/Pole/MSCB_Pole/MSCB_Pole.ino)
- [MSCB_Arduino_IDE/ARDUINO_IDE_UPLOAD_GUIDE.md](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/ARDUINO_IDE_UPLOAD_GUIDE.md)
- [MSCB_REPAIR_06E_GATEWAY_SERIAL_DIAGNOSTIC_ACCESS_REPORT.md](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_REPAIR_06E_GATEWAY_SERIAL_DIAGNOSTIC_ACCESS_REPORT.md)

*(Pre-existing uncommitted Repair 06D changes in the working tree were preserved intact and synced with the Arduino IDE mirror; `platformio.ini` was not modified.)*

---

## 10. Tests and Results

Executed sequentially with `PLATFORMIO_SRC_DIR="c:\Users\panka\OneDrive\Desktop\MSCB"`:

`pio test -e native` → **PASSED (`11` test suites, `64` test cases, `64` succeeded, `0` failed, `0` skipped, duration `00:02:39.837`)**:

| Suite | Passed / Total | Duration |
|---|---:|---:|
| `test_discovery_regression` | 6 / 6 | 00:00:24.282 |
| `test_gateway_serial_diag` *(new in Repair 06E)* | 5 / 5 | 00:00:20.906 |
| `test_ota_boot_validation` | 6 / 6 | 00:00:18.488 |
| `test_ota_chunk_reliability` | 6 / 6 | 00:00:16.314 |
| `test_phase1` | 5 / 5 | 00:00:17.744 |
| `test_phase2` | 4 / 4 | 00:00:14.954 |
| `test_phase3` | 4 / 4 | 00:00:14.324 |
| `test_phase4` | 4 / 4 | 00:00:04.150 |
| `test_phase5` | 7 / 7 | 00:00:06.700 |
| `test_relay_command_reliability` | 10 / 10 | 00:00:11.696 |
| `test_security_nonce` | 7 / 7 | 00:00:10.279 |

New test cases in [test_gateway_serial_diag.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/test/test_gateway_serial_diag/test_gateway_serial_diag.cpp):
1. `test_serial_parser_lf_crlf_empty_and_partial` (LF, CRLF, empty/whitespace lines, partial buffering)
2. `test_serial_parser_buffer_bounded_and_overflow_safe` (256-byte cap, overflow discard, clean recovery)
3. `test_gateway_loop_services_show_config_while_halted_in_ota_failure` (actual `executeGatewayLoopIteration` loop ordering during `LOCAL_HEALTH_RUNNING`, `ROLLBACK_FAILED`, `ROLLBACK_REQUESTED`, and `NORMAL_VALID_BOOT`; OTA validation preserved; normal services blocked during halt)
4. `test_gateway_show_config_works_without_lora_or_telegram_and_redacts_secrets` (LoRa unavailable + Telegram unavailable + full `[GatewayConfig]` / `[GatewayMeshDiag]` / `[GatewayCmd]` verification + secret redaction across `SET_*`, raw pastes, and `SHOW_CONFIG`)
5. `test_pole_identity_stability_and_independent_two_pole_diagnostics` (`84C394F57630` and `50D3F8F57630` stability & independent Pole/CommandManager/Registry state)

---

## 11. Gateway Build Result

Command: `pio run -e gateway_esp32s3` (`PLATFORMIO_SRC_DIR="c:\Users\panka\OneDrive\Desktop\MSCB"`)
- **Status:** **SUCCESS** (`00:00:21.780`, `0` errors, `0` warnings in incremental build of modified files)
- **RAM:** `15.4%` (`50,360` / `327,680` bytes)
- **Flash:** `37.8%` (`1,264,733` / `3,342,336` bytes)

---

## 12. Pole Build Result

Command: `pio run -e pole_esp32` (`PLATFORMIO_SRC_DIR="c:\Users\panka\OneDrive\Desktop\MSCB"`)
- **Status:** **SUCCESS** (`00:02:33.260`, `0` errors; `0` warnings in edited files)
- **Pre-existing non-blocking warnings observed in untouched files/dependencies:**
  - `shared/src/link_quality.cpp` (`std::sort` GCC 14 `-Warray-bounds` on `NeighborEntry* [12]`)
  - `LoRa @ 0.8.0` (`LoRa.cpp` deprecated `B111` / `B1000` macros)
- **RAM:** `7.1%` (`23,180` / `327,680` bytes)
- **Flash:** `29.2%` (`382,144` / `1,310,720` bytes)

---

## 13. Arduino IDE Mirror Verification & Owner Serial Guide

- **Mirror Parity Check (`Compare-Object`):**
  - All files under `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/` match `gateway/include/`, `gateway/src/`, `shared/include/`, and `shared/src/` verbatim except the two intentional Arduino-IDE-only adaptations (`app_config.h` `../secrets.h` lookup and `secure_mesh.cpp` `psa/crypto.h` fallback for Arduino ESP32 core `4.0.0`).
  - `MSCB_Arduino_IDE/Pole/MSCB_Pole/src/pole_mesh_node.h` matches `pole/include/pole_mesh_node.h` verbatim.
  - `MSCB_Arduino_IDE/Pole/MSCB_Pole/MSCB_Pole.ino` matches `pole/src/main.cpp` verbatim in UTF-8 except the 4 `#include "src/..."` relative header paths.
  - `MSCB_Gateway.ino` lifecycle (`gGateway.begin()` / `gGateway.loop()`) preserved unchanged.
- **Owner Arduino IDE Serial Checklist** (also documented in [ARDUINO_IDE_UPLOAD_GUIDE.md](file:///c:/Users/panka/OneDrive/Desktop/MSCB/MSCB_Arduino_IDE/ARDUINO_IDE_UPLOAD_GUIDE.md)):
  - **Board / USB settings (unchanged):** `ESP32S3 Dev Module`, `USB Mode: Hardware CDC and JTAG`, `USB CDC On Boot: Disabled` (provisional N8/no-PSRAM settings; do **not** alter board/PSRAM without hardware inspection).
  - **USB connector selection:** Use the **UART0 / COM** Type-C connector on the DOIT Dual Type-C ESP32-S3 board when `USB CDC On Boot` is `Disabled` (only use the native `USB / OTG` port if `USB CDC On Boot` is `Enabled`).
  - **Distinguish Gateway vs Pole COM port:** Plug in one board at a time to identify its `COMx` port in **Tools → Port**; Gateway boots with `MSCB Smart Street Light Gateway`, whereas Poles boot with `Pole <ID> | MSCB Smart Street Light Pole`.
  - **Serial Monitor settings:** **`115200 baud`**, line ending **`Newline`** or **`Both NL & CR`**.
  - **Trigger startup & config check:** Tap **RST/EN** to confirm the `[GatewayBoot]` summary, then enter **`SHOW_CONFIG`** (and **`SHOW_RELAY_DIAG`**).

---

## 14. Remaining Relay Polarity Issue

- `POLE_RELAY_POLARITY` remains `MSCB_RELAY_POLARITY_UNCONFIRMED` (`0`) in [pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h).
- GPIO 26 remains safely disabled (`UNCONFIRMED_DISABLED`) until the owner inspects physical relay hardware polarity (`ACTIVE_LOW` vs `ACTIVE_HIGH`), configures it explicitly via `SET_RELAY_POLARITY`, and verifies physical switching with GPIO 26 readback.

---

## 15. Explicit Confirmations & Git State

- **Hardware flashing performed:** **NO** (`pio run -t upload` and `esptool` flash operations were never invoked).
- **GPIO26 activated or relay polarity modified:** **NO**.
- **Git commit or push performed:** **NO** (`git commit`, `git push`, and destructive Git commands were never executed).

### `git status --short --branch`
```text
## main...origin/main
 M .gitignore
 M MSCB_Arduino_IDE/ARDUINO_IDE_UPLOAD_GUIDE.md
 M MSCB_Arduino_IDE/GATEWAY_BOARD_CONFIGURATION_REQUIRED.md
 M MSCB_Arduino_IDE/Gateway/MSCB_Gateway/secrets.h.example
 M MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/app_config.h
 M MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/command_manager.cpp
 M MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/config_store.cpp
 M MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/config_store.h
 M MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/gateway_app.cpp
 M MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/gateway_app.h
 M MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/gateway_mesh.cpp
 M MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/gateway_mesh.h
 M MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/pole_registry.cpp
 M MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/telegram_service.cpp
 M MSCB_Arduino_IDE/Pole/MSCB_Pole/MSCB_Pole.ino
 M MSCB_Arduino_IDE/Pole/MSCB_Pole/pole_secrets.h.example
 M MSCB_Arduino_IDE/Pole/MSCB_Pole/src/command_manager.cpp
 M MSCB_Arduino_IDE/Pole/MSCB_Pole/src/pole_mesh_node.cpp
 M MSCB_Arduino_IDE/Pole/MSCB_Pole/src/pole_mesh_node.h
 M MSCB_Arduino_IDE/Pole/MSCB_Pole/src/pole_registry.cpp
 M MSCB_REPAIR_06B_RELAY_COMMAND_ACK_RELIABILITY_REPORT.md
 M gateway/include/config_store.h
 M gateway/include/gateway_app.h
 M gateway/include/gateway_mesh.h
 M gateway/include/secrets.h.example
 M gateway/src/config_store.cpp
 M gateway/src/gateway_app.cpp
 M gateway/src/gateway_mesh.cpp
 M gateway/src/telegram_service.cpp
 M pole/include/pole_mesh_node.h
 M pole/src/main.cpp
 M pole/src/pole_mesh_node.cpp
 M shared/src/command_manager.cpp
 M shared/src/pole_registry.cpp
 M test/test_relay_command_reliability/test_relay_command_reliability.cpp
?? MSCB_MESH_KEY_PROVISIONING_GUIDE.md
?? MSCB_REPAIR_06D_MESH_KEY_AND_RELAY_READINESS_REPORT.md
?? MSCB_REPAIR_06E_GATEWAY_SERIAL_DIAGNOSTIC_ACCESS_REPORT.md
?? pole/include/pole_secrets.h.example
?? test/test_gateway_serial_diag/
```

### `git diff --stat`
```text
 .gitignore                                         |   7 +
 MSCB_Arduino_IDE/ARDUINO_IDE_UPLOAD_GUIDE.md       |  35 +-
 .../GATEWAY_BOARD_CONFIGURATION_REQUIRED.md        |   2 +-
 .../Gateway/MSCB_Gateway/secrets.h.example         |  16 +-
 .../Gateway/MSCB_Gateway/src/app_config.h          |  16 +-
 .../Gateway/MSCB_Gateway/src/command_manager.cpp   |   6 +
 .../Gateway/MSCB_Gateway/src/config_store.cpp      | 461 ++++++++++++++++++---
 .../Gateway/MSCB_Gateway/src/config_store.h        | 176 +++++++-
 .../Gateway/MSCB_Gateway/src/gateway_app.cpp       | 335 +++++++++++++--
 .../Gateway/MSCB_Gateway/src/gateway_app.h         |  51 +++
 .../Gateway/MSCB_Gateway/src/gateway_mesh.cpp      | 357 +++++++++++++---
 .../Gateway/MSCB_Gateway/src/gateway_mesh.h        |  27 ++
 .../Gateway/MSCB_Gateway/src/pole_registry.cpp     |   3 +
 .../Gateway/MSCB_Gateway/src/telegram_service.cpp  |   8 +
 MSCB_Arduino_IDE/Pole/MSCB_Pole/MSCB_Pole.ino      | 399 +++++++++++++-----
 .../Pole/MSCB_Pole/pole_secrets.h.example          |   8 +-
 .../Pole/MSCB_Pole/src/command_manager.cpp         |   6 +
 .../Pole/MSCB_Pole/src/pole_mesh_node.cpp          | 371 ++++++++++++++---
 .../Pole/MSCB_Pole/src/pole_mesh_node.h            |  63 ++-
 .../Pole/MSCB_Pole/src/pole_registry.cpp           |   3 +
 ...AIR_06B_RELAY_COMMAND_ACK_RELIABILITY_REPORT.md |   2 +-
 gateway/include/config_store.h                     | 176 +++++++-
 gateway/include/gateway_app.h                      |  51 +++
 gateway/include/gateway_mesh.h                     |  27 ++
 gateway/include/secrets.h.example                  |   4 +-
 gateway/src/config_store.cpp                       | 461 ++++++++++++++++++---
 gateway/src/gateway_app.cpp                        | 335 +++++++++++++--
 gateway/src/gateway_mesh.cpp                       | 357 +++++++++++++---
 gateway/src/telegram_service.cpp                   |   8 +
 pole/include/pole_mesh_node.h                      |  63 ++-
 pole/src/main.cpp                                  | 399 +++++++++++++-----
 pole/src/pole_mesh_node.cpp                        | 371 ++++++++++++++---
 shared/src/command_manager.cpp                     |   6 +
 shared/src/pole_registry.cpp                       |   3 +
 .../test_relay_command_reliability.cpp             | 265 ++++++++++++
 35 files changed, 4195 insertions(+), 683 deletions(-)
```

### `git diff --check`
- Exit code `0` (zero whitespace/conflict marker issues).
