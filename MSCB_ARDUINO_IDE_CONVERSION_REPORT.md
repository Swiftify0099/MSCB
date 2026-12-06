# MSCB — Arduino IDE Conversion Report

**Date:** 2026-12-06  
**Workspace:** `c:\Users\panka\OneDrive\Desktop\MSCB`  
**Source of Truth:** Local MSCB working tree (preserving Repairs 01, 01A, 02, 03, 04, 04A, and 05)  
**Hardware Flashed:** **NO**  
**Existing PlatformIO Sources / `platformio.ini` Modified:** **NO**  
**Git Commit / Push Performed by Agent:** **NO** *(Note: an external commit `20a53c5` occurred outside the agent during execution, and an external edit to `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/app_config.h` was observed via read-only `git status` — untouched by the agent.)*

---

## 1. Created Sketch & Documentation Paths

Because Arduino IDE and `arduino-cli` strictly require the sketch's immediate parent folder to share the exact basename of the `.ino` file, each sketch is placed in a matching sketch folder under `Gateway/` and `Pole/`:

- **Gateway Sketch:** `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/MSCB_Gateway.ino`
  - Build options: `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/build_opt.h`
  - Secrets template: `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/secrets.h.example`
  - Sources (`45` files): `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/src/`
- **Pole Sketch:** `MSCB_Arduino_IDE/Pole/MSCB_Pole/MSCB_Pole.ino`
  - Build options: `MSCB_Arduino_IDE/Pole/MSCB_Pole/build_opt.h`
  - Secrets template: `MSCB_Arduino_IDE/Pole/MSCB_Pole/pole_secrets.h.example`
  - Sources (`33` files): `MSCB_Arduino_IDE/Pole/MSCB_Pole/src/`
- **Board Configuration & Hardware Blockers:** `MSCB_Arduino_IDE/GATEWAY_BOARD_CONFIGURATION_REQUIRED.md`
- **Arduino IDE User Guide:** `MSCB_Arduino_IDE/ARDUINO_IDE_UPLOAD_GUIDE.md`
- **Conversion Report:** `MSCB_ARDUINO_IDE_CONVERSION_REPORT.md`

Each sketch folder (`MSCB_Gateway/` and `MSCB_Pole/`) is completely self-contained and independently openable in Arduino IDE without relying on any external `MSCBShared` library.

---

## 2. Source Files Included

### Gateway (`MSCB_Arduino_IDE/Gateway/MSCB_Gateway/`)
- Entrypoint: `MSCB_Gateway.ino` (derived from `gateway/src/main.cpp`, calling `mscb::GatewayApp::begin()` and `loop()`, with `"src/gateway_app.h"` include path)
- Shared headers (`13` files in `src/`): `command_manager.h`, `link_quality.h`, `lora_radio_config.h`, `mesh_protocol.h`, `nonce_manager.h`, `offline_monitor.h`, `ota_boot_validator.h`, `ota_protocol.h`, `pole_registry.h`, `pole_scheduler.h`, `secure_mesh.h`, `telegram_limits.h`, `telegram_paginator.h`
- Shared sources (`11` files in `src/`): `command_manager.cpp`, `link_quality.cpp`, `mesh_protocol.cpp`, `nonce_manager.cpp`, `offline_monitor.cpp`, `ota_boot_validator.cpp`, `ota_protocol.cpp`, `pole_registry.cpp`, `pole_scheduler.cpp`, `secure_mesh.cpp`, `telegram_paginator.cpp`
- Gateway headers (`11` files in `src/`): `app_config.h`, `config_store.h`, `gateway_app.h`, `gateway_mesh.h`, `gateway_ota.h`, `gateway_pins.h`, `lora_radio.h`, `pole_registry_store.h`, `telegram_router.h`, `telegram_service.h`, `wifi_manager.h`
- Gateway sources (`10` files in `src/`): `config_store.cpp`, `gateway_app.cpp`, `gateway_mesh.cpp`, `gateway_ota.cpp`, `gateway_pins.cpp`, `lora_radio.cpp`, `pole_registry_store.cpp`, `telegram_router.cpp`, `telegram_service.cpp`, `wifi_manager.cpp`
- Example secret template (`secrets.h.example`): safe empty-credential template copied from `gateway/include/secrets.h.example`

### Pole (`MSCB_Arduino_IDE/Pole/MSCB_Pole/`)
- Entrypoint: `MSCB_Pole.ino` (derived from `pole/src/main.cpp`, preserving all setup, `evaluatePoleBootValidation()`, `Esp32OtaSessionStore`, `loop()`, provisioning, LoRa, ZMPT, OTA, and rollback logic verbatim, with `"src/..."` include paths for the 4 local headers)
- Shared headers & sources (`24` files in `src/`): identical set as Gateway above
- Pole headers (`5` files in `src/`): `pole_mesh_node.h`, `pole_ota_receiver.h`, `pole_pins.h`, `relay_driver.h`, `zmpt_sensor.h`
- Pole sources (`4` files in `src/`): `pole_mesh_node.cpp`, `pole_ota_receiver.cpp`, `relay_driver.cpp`, `zmpt_sensor.cpp`
- Example secret template (`pole_secrets.h.example`): safe empty `MSCB_MESH_AES_KEY_HEX ""` template

SHA-256 verification confirmed all copied source/header files match the original workspace verbatim except `MSCB_Arduino_IDE/*/src/secure_mesh.cpp`, where a conditional `#elif __has_include("psa/crypto.h")` fallback was added solely inside the Arduino copies to support ESP32 Arduino core `4.0.0` (while keeping the original `mbedtls/gcm.h` path intact for core `3.3.12`).

---

## 3. Dependencies and Exact Versions

| Component / Library | PlatformIO Resolved Version | Host Arduino IDE / `Arduino15` Installed Version | Status / Compatibility Notes |
|---|---|---|---|
| **ESP32 Board Package (`esp32:esp32`)** | `framework-arduinoespressif32 @ 3.3.12` (ESP-IDF `v5.5.5`, `platform espressif32 @ 8.0.0`) | **`4.0.0`** (ESP-IDF `v6.1.1`) | **Version difference observed.** `esp32:esp32` `4.0.0` removed public `mbedtls/gcm.h` (TF-PSA-Crypto). Resolved cleanly via `psa/crypto.h` fallback in `MSCB_Arduino_IDE/*/src/secure_mesh.cpp`, preserving `mbedtls/gcm.h` for `3.3.12`. Recommended Arduino Boards Manager version for exact PlatformIO parity: **`3.3.12`**. |
| **ArduinoJson** (Benoit Blanchon) | **`6.21.6`** (`^6.21.5`) | **`7.4.3`** (`Documents\Arduino\libraries\ArduinoJson`) | **Major version mismatch on host.** Compiles with `7.4.3` via compatibility layer with deprecation warnings (`StaticJsonDocument`, `DynamicJsonDocument`, `createNestedArray`, `createNestedObject`). Verified clean zero-deprecation build against pinned **`6.21.6`**. Recommended Library Manager version: **`6.21.6`**. |
| **LoRa** (Sandeep Mistry) | **`0.8.0`** (`^0.8.0`) | **`0.8.0`** (`Documents\Arduino\libraries\LoRa`) | **Exact match.** Compiles on core `4.0.0` with benign `B111`/`B1000` deprecation warnings in `LoRa.cpp`. |
| **UniversalTelegramBot** (Brian Lough) | **`1.3.0`** (`^1.3.0`) | **`1.3.0`** (`Documents\Arduino\libraries\UniversalTelegramBot`) | **Exact match.** |
| **ESP32 Core Built-ins** | `3.3.12` (`HTTPClient`, `LittleFS`, `FS`, `Network`, `NetworkClientSecure`, `Preferences`, `SPI`, `Update`, `WiFi`) | `4.0.0` (same built-in libraries) | **Compatible.** |
| **Legacy `MSCBShared`** | Not used | `1.0.0` (`Documents\Arduino\libraries\MSCBShared`) | **Bypassed.** Do not use; sketches bundle current local sources under `src/`. |

---

## 4. Build Flags (`build_opt.h`)

Both `MSCB_Arduino_IDE/Gateway/MSCB_Gateway/build_opt.h` and `MSCB_Arduino_IDE/Pole/MSCB_Pole/build_opt.h` provide the supported Arduino-ESP32 `build_opt.h` mechanism (`platform.txt` `build.opt.name=build_opt.h`):

```text
-std=gnu++17
-DMSCB_PHASE=5
-DMSCB_FW_VERSION=\"5.0.0-phase5\"
```

*(Note: passing `-std=gnu++17` via `build_opt.h` triggers a benign `cc1.exe` warning on `.c` files in the ESP32 core because `build_opt.h` is passed to both C and C++ compiler invocations.)*

---

## 5. Board Configuration Summary

- **Gateway (`ESP32S3 Dev Module`, `esp32:esp32:esp32s3`):** **NOT APPROVED FOR UPLOAD.** PlatformIO targets `esp32-s3-devkitc-1` (`8MB`, `default_8MB.csv`, `qio_qspi`, PSRAM disabled), while physical hardware is reported as `ESP32-S3-WROOM-N16R8` (16 MB Flash + 8 MB Octal/OPI PSRAM). See [MSCB_Arduino_IDE/GATEWAY_BOARD_CONFIGURATION_REQUIRED.md](./MSCB_Arduino_IDE/GATEWAY_BOARD_CONFIGURATION_REQUIRED.md).
- **Pole (`ESP32 Dev Module`, `esp32:esp32:esp32`):** `FlashSize=4M`, `PartitionScheme=default` (`1.2MB APP` x2 OTA + `1.5MB SPIFFS`), `FlashMode=qio`, `FlashFreq=80`, `CPUFreq=240`, `PSRAM=disabled`. Hardware commissioning remains blocked on `HW-04`..`HW-10`.

---

## 6. Compile & Regression Results Comparison

### PlatformIO Baseline (Re-run Unchanged)
| Command | Result | Flash | RAM | Notes |
|---|---|---|---|---|
| `pio test -e native` | **PASSED (`43 / 43`, `8 / 8` suites)** | N/A | N/A | `00:00:35.418` |
| `pio run -e gateway_esp32s3` | **SUCCESS** | `1,238,205` / `3,342,336` B (`37.0%`) | `50,216` / `327,680` B (`15.3%`) | Core `3.3.12`, `ArduinoJson 6.21.6` |
| `pio run -e pole_esp32` | **SUCCESS** | `361,056` / `1,310,720` B (`27.5%`) | `23,052` / `327,680` B (`7.0%`) | Core `3.3.12` |

### Arduino CLI Verification (`arduino-cli 1.6.0`, `esp32:esp32 4.0.0`)
| Sketch | FQBN & Libraries | Result | Flash | Global RAM | Notes |
|---|---|---|---|---|---|
| **Pole** (`MSCB_Pole`) | `esp32:esp32:esp32:FlashSize=4M,PartitionScheme=default,FlashMode=qio,FlashFreq=80,CPUFreq=240`, `LoRa 0.8.0` | **SUCCESS (exit 0)** | `441,161` / `1,310,720` B (`33%`) | `24,152` / `327,680` B (`7%`) | `303,528` B RAM free for locals |
| **Gateway (Provisional + Host `ArduinoJson 7.4.3`)** | **PROVISIONAL** `esp32:esp32:esp32s3:FlashSize=8M,PartitionScheme=default_8MB,PSRAM=disabled,USBMode=hwcdc,CDCOnBoot=default`, `ArduinoJson 7.4.3`, `LoRa 0.8.0`, `UniversalTelegramBot 1.3.0` | **SUCCESS (exit 0)** | `1,760,120` / `3,342,336` B (`52%`) | `69,660` / `327,680` B (`21%`) | Emits `ArduinoJson` v7 deprecation warnings; **not upload-approved** |
| **Gateway (Provisional + Pinned `ArduinoJson 6.21.6`)** | Same **PROVISIONAL** `esp32s3` FQBN with `--library .pio/libdeps/gateway_esp32s3/ArduinoJson@6.21.6` | **SUCCESS (exit 0)** | `1,758,288` / `3,342,336` B (`52%`) | `69,660` / `327,680` B (`21%`) | Zero `ArduinoJson` deprecation warnings; **not upload-approved** |

*(Note: Flash/RAM size differences between PlatformIO `3.3.12` and Arduino `4.0.0` reflect ESP-IDF `v5.5.5` vs `v6.1.1` + TF-PSA-Crypto SDK footprints.)*

---

## 7. Features Preserved

- **Gateway:** `GatewayApp` lifecycle (`begin()`, `loop()`), `ConfigStore` (NVS), `WifiManager`, `TelegramService` (FreeRTOS Core 0 + `TelegramRouter` + `TelegramPaginator`), `LoraRadio` (with Repair 05 `PIN_CONFLICT` guard intact), `GatewayMesh`, `PoleRegistryStore` (LittleFS), `GatewayOtaManager` (self-OTA & Pole staging), `RadioTxPacer` (Repair 04A), `NonceManager` (Repair 02), `OtaBootValidator` & rollback (Repair 03).
- **Pole:** `PoleMeshNode`, NVS persistence (`Preferences` + `Esp32OtaSessionStore` + `Esp32NonceStore`), AES-128-GCM + central `NonceManager`, LoRa RX/TX & multi-hop mesh, `RelayDriver` with `MSCB_RELAY_POLARITY_UNCONFIRMED` safety lock, `ZmptVoltageSensor` (`UNCALIBRATED` safety default), `PoleScheduler` & time sync, heartbeat & parent failover, `PoleOtaReceiver` & missing-chunk recovery, `OtaBootValidator` + rollback + authenticated `OTA_VERIFY_ACK`.

---

## 8. Hardware Blockers & Stop Status

Neither Arduino project is upload-ready until the owner resolves the blockers documented in [MSCB_REPAIR_05_HARDWARE_READINESS_AUDIT_REPORT.md](./MSCB_REPAIR_05_HARDWARE_READINESS_AUDIT_REPORT.md) and [MSCB_Arduino_IDE/GATEWAY_BOARD_CONFIGURATION_REQUIRED.md](./MSCB_Arduino_IDE/GATEWAY_BOARD_CONFIGURATION_REQUIRED.md):
- **Gateway:** `HW-01` (N16R8 vs N8/no-PSRAM & OPI PSRAM / partition scheme), `HW-02` (`MOSI=GPIO 23` / `MISO=GPIO 19` conflict; Option A vs Option B pending approval), `HW-03` (DOIT PCB pin routing), `HW-08` (3.3V power headroom), `HW-09` (433 MHz RA-02 & antenna).
- **Pole:** `HW-04` (relay polarity `UNCONFIRMED`), `HW-05`/`HW-10` (3.3V driver, external pull resistor, `ACTIVE_LOW` boot glitch ordering), `HW-06`/`HW-07` (ZMPT101B 5V conditioning & calibration), `HW-08`/`HW-09` (power rail & 433 MHz antenna).

**Explicit Confirmations:**
1. No hardware was flashed or powered.
2. No existing PlatformIO source files or `platformio.ini` were modified.
3. No Git reset, clean, checkout, restore, commit, or push was executed.
