# MSCB — Gateway & Pole Arduino IDE Board Configuration Requirements

> **CRITICAL SAFETY & HARDWARE STATUS: NOT APPROVED FOR UPLOAD**  
> **Hardware Readiness:** **BLOCKED ON OWNER HARDWARE CONFIRMATION & APPROVAL**  
> Neither `MSCB_Gateway.ino` nor `MSCB_Pole.ino` is cleared for hardware flashing until the physical hardware checks and owner approvals below are resolved.

---

## 1. Unresolved Gateway Board Configuration (`HW-01`)

The existing PlatformIO configuration in [platformio.ini](../../platformio.ini) (`[env:gateway_esp32s3]`) targets `esp32-s3-devkitc-1` (`ESP32-S3-DevKitC-1-N8`, **8 MB Quad Flash**, **no PSRAM**, `default_8MB.csv`), whereas the reported physical Gateway board is a **DOIT Dual Type-C ESP32-S3** carrying an **ESP32-S3-WROOM-N16R8** module (**16 MB Quad Flash** + **8 MB Octal/OPI PSRAM**).

**Do not guess the final Arduino IDE Tools menu settings.** Physical board inspection (laser marking on the ESP32-S3 module shield and DOIT PCB silkscreen) is required before choosing between:
1. **Provisional N8 / No-PSRAM compatibility mode** (matches PlatformIO `[env:gateway_esp32s3]`; leaves upper 8 MB Flash and 8 MB Octal PSRAM unused), or
2. **Owner-approved N16R8 mode** (16 MB Flash + **OPI PSRAM** enabled).

### Gateway Arduino IDE `Tools` Menu — Setting Matrix (`ESP32S3 Dev Module`)

| Arduino IDE Tools Menu Item | Provisional PlatformIO-Matching Setting | Reported N16R8 Target Setting | Approval Status / Risk Note |
|---|---|---|---|
| **Board** | `ESP32S3 Dev Module` (`esp32:esp32:esp32s3`) | `ESP32S3 Dev Module` (`esp32:esp32:esp32s3`) | Requires confirming DOIT Dual Type-C module marking |
| **USB Mode** | `Hardware CDC and JTAG` | `Hardware CDC and JTAG` | Matches `ARDUINO_USB_MODE=1` in PlatformIO |
| **USB CDC On Boot** | `Disabled` | `Disabled` (for UART0 bridge on `GPIO 43/44`) | `Disabled` uses UART0 Type-C bridge; `Enabled` uses native USB (`GPIO 19/20`, colliding with supplied `MISO=GPIO 19`) |
| **CPU Frequency** | `240MHz (WiFi)` | `240MHz (WiFi)` | Required for Wi-Fi + TLS + LoRa timing |
| **Flash Mode** | `QIO 80MHz` | `QIO 80MHz` (verify physical flash chip) | Both N8 and N16 use Quad SPI flash; verify QIO compatibility on physical chip |
| **Flash Size** | `8MB (64Mb)` | `16MB (128Mb)` | **UNRESOLVED (`HW-01`)** — owner must confirm N8 vs N16 marking |
| **PSRAM** | `Disabled` | `OPI PSRAM` | **UNRESOLVED (`HW-01`)** — **CRITICAL:** selecting `QSPI PSRAM` instead of `OPI PSRAM` on an `R8` module causes PSRAM boot failure |
| **Partition Scheme** | `8M with spiffs (3MB APP/1.5MB SPIFFS)` (`default_8MB`) | Owner choice (`default_8MB` compat vs custom 16 MB dual-OTA + SPIFFS/LittleFS) | **UNRESOLVED (`HW-01`)** — `default_8MB` provides `ota_0`/`ota_1` = `3,342,336 B` (`kMaxGatewayOtaBytes`) + `1.5 MB` LittleFS/SPIFFS. Note: built-in Arduino `16M Flash` presets (`app3M_fat9M_16MB`, `fatflash`) use FATFS, not SPIFFS; do not change partition layout over OTA (USB re-flash required). |
| **Arduino Runs On** | `Core 1` | `Core 1` | Required (`GatewayApp` runs on Core 1; `TelegramService` task pins to Core 0) |
| **Events Run On** | `Core 1` | `Core 1` | Matches `ARDUINO_EVENT_RUNNING_CORE=1` |
| **Core Debug Level** | `None` | `None` | Avoids noisy UART overhead during LoRa timing |
| **Upload Mode** | `UART0 / Hardware CDC` | `UART0 / Hardware CDC` | Matches DOIT UART0 Type-C bridge |
| **Upload Speed** | `460800` (PlatformIO) or `115200` / `921600` (Arduino IDE options) | `115200` or `460800`/`921600` | Start with `115200`/`460800` if USB-UART bridge drops frames |
| **Erase All Flash Before Sketch Upload** | `Disabled` (use `Enabled` only for clean NVS/LittleFS wipe) | `Disabled` | Erasing flash wipes stored Wi-Fi, Telegram, AES key, and `NonceManager` counters |

---

## 2. Gateway Hardware Blockers Beyond Board Menu Settings

Even with a valid Arduino IDE compile, the Gateway **must not** be commissioned for LoRa or field power-on until these blockers from [MSCB_REPAIR_05_HARDWARE_READINESS_AUDIT_REPORT.md](../../MSCB_REPAIR_05_HARDWARE_READINESS_AUDIT_REPORT.md) and [GATEWAY_LORA_PIN_PROPOSAL.md](../../GATEWAY_LORA_PIN_PROPOSAL.md) are resolved:

1. **`HW-02` — Gateway LoRa Physical Rewiring Pending (`gateway_pins.h`):** Firmware has been updated in Repair 06 to the ESP32-S3 FSPI-aligned mapping (`NSS=10, RST=14, DIO0=2, SCK=12, MISO=13, MOSI=11`). Physical Gateway jumper wires previously using `NSS=5, SCK=18, MISO=19, MOSI=23` **must** be rewired to match (`NSS->10, SCK->12, MISO->13, MOSI->11`) after DOIT header inspection.
2. **`HW-03` — DOIT Dual Type-C Header & `GPIO 2, 5, 14, 18` Routing:** Must verify physical PCB headers and absence of onboard pull-ups/LEDs on these pins.
3. **`HW-08` — Power Supply Headroom:** Wi-Fi TX peaks (`300–355+ mA`) + SX1278 `+20 dBm` TX (`<= 120 mA`) reach `~475 mA` on 3.3V; verify onboard 3.3V LDO rating (`>= 500 mA`), 5V input rail, and `10 uF + 100 nF` RA-02 decoupling.
4. **`HW-09` — Physical RA-02 Module & 433 MHz Antenna:** Confirm 433 MHz SX1278 module and 50-ohm 433 MHz antenna connected before any TX.

---

## 3. Pole Board Configuration (`ESP32 Dev Module`)

The Pole firmware targets a classic 30-pin ESP32 DevKit (`esp32dev` in `platformio.ini`).

### Pole Arduino IDE `Tools` Menu Settings (`ESP32 Dev Module`)

| Arduino IDE Tools Menu Item | Required Setting (Matching PlatformIO `pole_esp32`) | Notes |
|---|---|---|
| **Board** | `ESP32 Dev Module` (`esp32:esp32:esp32`) | Matches `board = esp32dev` |
| **CPU Frequency** | `240MHz (WiFi/BT)` | Default 240 MHz |
| **Flash Mode** | `QIO` | Matches `esp32dev.json` |
| **Flash Frequency** | `80MHz` | Matches `80000000L` |
| **Flash Size** | `4MB (32Mb)` | Standard 4 MB ESP32 DevKit |
| **Partition Scheme** | `Default 4MB with spiffs (1.2MB APP/1.5MB SPIFFS)` (`default`) | Provides dual OTA slots (`ota_0`/`ota_1`, `0x140000` = `1,310,720 B`, matching `kMaxPoleOtaBytes`) with bootloader rollback enabled (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE = 1`) |
| **PSRAM** | `Disabled` | Classic DevKit without PSRAM |
| **Core Debug Level** | `None` | Clean serial telemetry/provisioning |
| **Upload Speed** | `460800` (PlatformIO) or `115200` / `921600` (Arduino IDE) | Use `115200` if flashing fails with `DIO0=GPIO 2` connected |

### Pole Hardware Blockers Before Commissioning (`HW-04`..`HW-10`)

1. **`HW-04` — Relay Polarity Unconfirmed:** `POLE_RELAY_POLARITY` defaults to `MSCB_RELAY_POLARITY_UNCONFIRMED` (`0`) in `pole_pins.h`; relay actuation is intentionally blocked until owner confirms `ACTIVE_HIGH` vs `ACTIVE_LOW` hardware.
2. **`HW-05` / `HW-10` — Relay Driver & Boot Glitch Risk:** Physical 3.3V compatibility (optocoupler/JD-VCC/transistor stage), external pull resistor matching confirmed polarity, and pre-setting output level before `pinMode(OUTPUT)` (required before enabling `ACTIVE_LOW`) remain unresolved.
3. **`HW-06` / `HW-07` — ZMPT101B Calibration & 5V/ADC Conditioning:** `POLE_ZMPT_CALIBRATION_VERIFIED = 0` and `POLE_ZMPT_SENSITIVITY = 0.0f` (`UNCALIBRATED` -> `0 V`). Standard 5V LM358 ZMPT101B modules must have verified resistive divider/clamp conditioning (`<= 2.45 V` linear ADC1 range, `< 3.3 V` abs max on `GPIO 34`) before low-voltage isolated calibration.
4. **`HW-08` / `HW-09` — Power Budget & 433 MHz Antenna:** Verify DevKit 3.3V LDO, `5V` regulated input (never 12V on AMS1117), RA-02 `3.3V`-only supply + decoupling, and attached 433 MHz antenna before TX.
5. **Owner-Locked Pole `DIO0` Mapping (`GPIO 2`):** `POLE_LORA_DIO0` is `GPIO 2` (`NSS=5, RST=14, DIO0=2, SCK=18, MISO=19, MOSI=23, Relay=26`). Keep GPIO 2 unobstructed during normal runtime; if `esptool` upload sync stalls on a specific DevKit, use `115200` baud or hold BOOT during `Connecting...`.
