# MSCB — REPAIR 05: HARDWARE READINESS, PIN MAPPING & ELECTRICAL SAFETY AUDIT REPORT

**Date:** 2026-12-06  
**Repository:** `C:\Users\panka\OneDrive\Desktop\MSCB`  
**Branch:** `main` (uncommitted working tree preserving Repairs 01, 01A, 02, 03, 04, and 04A)  
**Mode:** Audit-only hardware readiness & commissioning plan  
**Source Code / `platformio.ini` Modified:** **NO**  
**Hardware Powered / Rewired / Flashed:** **NO**  
**Git Commit / Push:** **NO**  

---

## 1. Executive Hardware Readiness Assessment

**OVERALL HARDWARE STATUS: NOT READY — BLOCKED ON OWNER HARDWARE CONFIRMATION & APPROVAL**

Although all 8 native software test suites (`43 / 43` cases) and both `gateway_esp32s3` and `pole_esp32` firmware builds succeed, **the physical system is NOT ready for power-on or flashing** due to 10 verified or unresolved hardware/electrical blockers (`HW-01` through `HW-10`):

1. **Gateway Board & Memory Mismatch (`HW-01`):** [platformio.ini](file:///c:/Users/panka/OneDrive/Desktop/MSCB/platformio.ini#L14-L35) targets `esp32-s3-devkitc-1` (`N8`, 8 MB Quad Flash, `default_8MB.csv`, `qio_qspi`, no `-DBOARD_HAS_PSRAM`), whereas the reported physical board is a **DOIT Dual Type-C ESP32-S3 with ESP32-S3-WROOM-N16R8** (16 MB Flash + 8 MB Octal PSRAM). PSRAM is currently disabled; enabling PSRAM without switching `memory_type` from `qio_qspi` to `qio_opi` would fail PSRAM boot.
2. **Gateway LoRa Pin Conflicts (`HW-02`):** Preserved supplied Gateway pins in [gateway_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_pins.h#L39-L46) assign `MOSI = GPIO 23` (non-existent silicon pad on ESP32-S3) and `MISO = GPIO 19` (native USB `D-` wired to the DOIT board's native USB Type-C connector). `LoraRadio::begin()` refuses SPI/radio initialization (`LoraInitStatus::PIN_CONFLICT`).
3. **Gateway `DIO0` / `GPIO 2` & Board-Specific Pin Verification (`HW-03`):** On the ESP32-S3 SoC, `GPIO 2` is **not** a strapping pin (unlike classic ESP32), and is `ADC1_CH1` / `TOUCH2`. However, physical DOIT Dual Type-C board schematic confirmation (whether any onboard pull-up/LED shares `GPIO 2`, `GPIO 5`, `GPIO 14`, or `GPIO 18`) is **`NOT VERIFIED — OWNER HARDWARE CONFIRMATION REQUIRED`**.
4. **Pole Relay Polarity Unconfirmed (`HW-04`):** `POLE_RELAY_POLARITY` defaults to `MSCB_RELAY_POLARITY_UNCONFIRMED` (`0`) in [pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h#L53-L55), intentionally blocking relay activation.
5. **Pole Relay Electrical Driver & Boot-Glitch Risk (`HW-05`, `HW-10`):**
   - Physical relay module supply (`5V` vs `3.3V`), optocoupler isolation (`JD-VCC`), and 3.3V GPIO drive compatibility are **`NOT VERIFIED — OWNER HARDWARE CONFIRMATION REQUIRED`**.
   - **Code-level boot safety finding:** In [relay_driver.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/relay_driver.cpp#L81-L88), `pinMode(pin_, OUTPUT)` is called *before* `writeHardwareLevel(offLevel)`. Once polarity is confirmed as `ACTIVE_LOW`, enabling `OUTPUT` before writing `HIGH` will emit a microsecond-wide `LOW` (active-ON) pulse on `GPIO 26`, and before `setup()` completes, `GPIO 26` floats (`Hi-Z`). Both an external pull resistor (matching confirmed polarity) and setting the output level prior to `pinMode(..., OUTPUT)` are recommended before relay commissioning.
6. **ZMPT101B Calibration Missing & 5V/ADC Safety (`HW-06`, `HW-07`):** `POLE_ZMPT_CALIBRATION_VERIFIED` is `0` and `POLE_ZMPT_SENSITIVITY` is `0.0f` ([pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h#L65-L71)). Standard ZMPT101B modules use `5V VCC` with a `2.5V` midpoint bias (`0–5V` / `~3.5V` max LM358 swing), which exceeds ESP32 `ADC_11db` linear range (`150–2450 mV`) and risks exceeding ESP32 `GPIO 34` absolute max (`3.6V`) without verified module conditioning or a voltage divider/clamp.
7. **Power Supply Headroom, Regulator Thermal Dissipation & Antennas (`HW-08`, `HW-09`):** Gateway Wi-Fi TX peaks (`300–355+ mA`, Espressif recommends `>= 500 mA` rail) plus SX1278 `+20 dBm` TX (`<= 120 mA`) approach `~475 mA` on a single 3.3V LDO. Exact onboard regulator IC, input rail voltage, decoupling capacitors, and 433 MHz antenna VSWR/attachment are **`NOT VERIFIED — OWNER HARDWARE CONFIRMATION REQUIRED`**.

---

## 2. Exact Gateway Board / Module Findings

### Firmware Target vs. Reported Physical Hardware
- **Active PlatformIO Environment:** `[env:gateway_esp32s3]` in [platformio.ini](file:///c:/Users/panka/OneDrive/Desktop/MSCB/platformio.ini#L14-L35).
- **Board JSON:** `esp32-s3-devkitc-1.json` (`Espressif ESP32-S3-DevKitC-1-N8 (8 MB QD, No PSRAM)`), `mcu = esp32s3`, `variant = esp32s3`.
- **Framework:** `framework-arduinoespressif32 @ 3.3.12` (ESP-IDF `v5.5.5`), `platform = espressif32 @ 8.0.0`.
- **Active Build Flags from Board JSON:** `-DARDUINO_ESP32S3_DEV`, `-DARDUINO_USB_MODE=1`, `-DARDUINO_RUNNING_CORE=1`, `-DARDUINO_EVENT_RUNNING_CORE=1` (note: `-DARDUINO_USB_CDC_ON_BOOT` is not set to `1`, so `Serial` defaults to `UART0` on `GPIO 43/44` while native USB hardware occupies `GPIO 19/20`).
- **Reported Physical Hardware:** DOIT Dual Type-C ESP32-S3 development board carrying an `ESP32-S3-WROOM-N16R8` module (two Type-C ports: UART0 bridge on `GPIO 43/44` + native USB on `GPIO 19/20`; WS2812 RGB LED typically on `GPIO 38` or `GPIO 48`).
- **Physical Board Marking Verification:** **`NOT VERIFIED — OWNER HARDWARE CONFIRMATION REQUIRED`** (module shield laser marking `ESP32-S3-WROOM-1-N16R8` and DOIT PCB silkscreen revision must be visually confirmed in Stage 0).

---

## 3. Gateway Flash & PSRAM Configuration Comparison

Inspected directly against `esp32-s3-devkitc-1.json`, `platformio-build.py`, `framework-arduinoespressif32-esp32s3-libs/qio_qspi/include/sdkconfig.h`, `qio_opi/include/sdkconfig.h`, `default_8MB.csv`, and `default_16MB.csv`:

| Setting | Current firmware configuration | Reported physical hardware | Verified result |
|---|---|---|---|
| Board ID | `esp32-s3-devkitc-1` | DOIT Dual Type-C ESP32-S3 (`N16R8`) | **MISMATCH** (`N8` no-PSRAM board profile selected) |
| Module | `ESP32-S3-DevKitC-1-N8` profile | Reported `ESP32-S3-WROOM-N16R8` | **NOT VERIFIED — OWNER HARDWARE CONFIRMATION REQUIRED** |
| Flash size | `8MB` (`maximum_size = 8388608`), `default_8MB.csv` | Expected `16 MB` (`16777216`) | **COMPATIBLE BUT UNDER-UTILIZED** (8 MB image boots on 16 MB flash; upper 8 MB unused) |
| Flash mode & freq | `qio`, `80000000L` (80 MHz Quad) | Quad SPI Flash (N16R8 standard) | **COMPATIBLE** (N16 = 16 MB Quad Flash; verify QIO support on physical flash chip) |
| PSRAM size | **Disabled** (`-DBOARD_HAS_PSRAM` absent) | Expected `8 MB` (`R8`) | **DISABLED** (8 MB PSRAM inaccessible to firmware) |
| PSRAM type & mode | `memory_type` defaults to `qio_qspi` (`CONFIG_SPIRAM_MODE_QUAD = 1`) | **Octal (OPI) PSRAM** (`qio_opi`, `CONFIG_SPIRAM_MODE_OCT = 1`) | **CRITICAL INCOMPATIBILITY IF PSRAM ENABLED WITHOUT `qio_opi`** |
| Partition layout (`default_8MB.csv`) | `nvs` `20 KB`, `otadata` `8 KB`, `ota_0` `3.19 MB` (`0x330000`), `ota_1` `3.19 MB` (`0x330000`), `spiffs` `1.5 MB`, `coredump` `64 KB` | Fits 8 MB or 16 MB flash; Gateway `.bin` is `1.20 MB` (`37.0%`) | **VALID** (`default_16MB.csv` expands `ota_0`/`ota_1` to `6.25 MB` each) |
| OTA rollback | `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE = 1` (`CONFIG_APP_ROLLBACK_ENABLE`) in both `qio_qspi` and `qio_opi` `sdkconfig.h` | Required by Repair 03 (`OtaBootValidator`) | **VERIFIED ENABLED** |

### Required Owner-Approved Changes (Future Config — Do Not Apply Yet)
If the owner confirms the physical module is `ESP32-S3-WROOM-1-N16R8` and wishes to utilize full 16 MB flash and 8 MB Octal PSRAM:
1. Set `board_build.arduino.memory_type = qio_opi` (mandatory for R8 Octal PSRAM) and add `-DBOARD_HAS_PSRAM` in `platformio.ini` (or select an `esp32-s3` N16R8 board profile).
2. If upgrading partition layout from `default_8MB.csv` to `default_16MB.csv`, set `board_upload.flash_size = 16MB`, `board_upload.maximum_size = 16777216`, `board_build.partitions = default_16MB.csv`, and **re-flash via USB** (partition table changes cannot be applied via OTA).
3. Keep `GPIO 26–37` strictly unused (internal flash + Octal PSRAM `SPIIO4–7`/`SPIDQS`).

---

## 4. Gateway GPIO Allocation & Conflicts

Verified against `soc/esp32s3/include/soc/soc_caps.h`, `variants/esp32s3/pins_arduino.h`, [gateway_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_pins.h), and [gateway_pins.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_pins.cpp):

- **Silicon Valid Mask:** `SOC_GPIO_VALID_GPIO_MASK` = `GPIO 0..48` **excluding** `GPIO 22, 23, 24, 25` (unbonded pads).
- **Internal Flash/PSRAM (N16R8):** `GPIO 26–32` (SPI0/1 Flash) and `GPIO 33–37` (Octal PSRAM `R8`). Must remain unconnected.
- **Native USB:** `GPIO 19` (`USB D-`), `GPIO 20` (`USB D+`). Connected to the DOIT Dual Type-C native USB port.
- **UART0 Console:** `GPIO 43` (`TX`), `GPIO 44` (`RX`). Connected to the DOIT USB-to-UART bridge.
- **Boot Strapping Pins (ESP32-S3 Datasheet):** **ONLY `GPIO 0` (boot mode, internal PU), `GPIO 3` (JTAG source, floating), `GPIO 45` (`VDD_SPI` 3.3V/1.8V, internal PD), `GPIO 46` (ROM log/boot, internal PD, input-only).**
- **Onboard RGB LED:** `GPIO 48` (`PIN_RGB_LED` in `esp32s3/pins_arduino.h`) or `GPIO 38` on some DOIT/DevKitC-1 revisions.
- **Status of `GPIO 2` on ESP32-S3:** `GPIO 2` (`ADC1_CH1` / `TOUCH2`) is **NOT** a strapping pin on ESP32-S3 (unlike classic ESP32), **NOT** in `22–25`, **NOT** in `26–37`, **NOT** USB `19–20`, and **NOT** UART0 `43–44`. Physical DOIT PCB routing to confirm no onboard LED/pull resistor shares `GPIO 2` (or `5, 14, 18`) is **`NOT VERIFIED — OWNER HARDWARE CONFIRMATION REQUIRED`**.

| LoRa function | Supplied GPIO | ESP32-S3 SoC check | Conflict / Safety status |
|---|---:|---|---|
| `NSS / CS` | `GPIO 5` | `ADC1_CH4`, valid I/O, non-strapping | Valid on silicon; board header exposure **NOT VERIFIED** |
| `RESET` | `GPIO 14` | `ADC2_CH3`, valid I/O, non-strapping | Valid on silicon; board header exposure **NOT VERIFIED** |
| `DIO0` | `GPIO 2` | `ADC1_CH1`, valid I/O, **non-strapping on S3** | Valid on silicon; board absence of LED/pull on `GPIO 2` **NOT VERIFIED** |
| `SCK` | `GPIO 18` | `ADC2_CH7`, valid I/O, non-strapping | Valid on silicon; board header exposure **NOT VERIFIED** |
| `MISO` | `GPIO 19` | `USB D-` (`ARDUINO_USB_MODE=1`) | **FATAL CONFLICT** — native USB `D-` collision |
| `MOSI` | `GPIO 23` | Excluded from `SOC_GPIO_VALID_GPIO_MASK` | **FATAL SILICON CONFLICT** — `GPIO 23` does not exist on ESP32-S3 |

---

## 5. Option A vs. Option B Gateway LoRa Pin Evaluation

Neither option is approved or applied in firmware. Evaluated from [GATEWAY_LORA_PIN_PROPOSAL.md](file:///c:/Users/panka/OneDrive/Desktop/MSCB/GATEWAY_LORA_PIN_PROPOSAL.md), `esp32s3/pins_arduino.h`, and `soc_caps.h`:

| Criterion | Option A — Minimal Wire Changes | Option B — Full Native FSPI IOMUX |
|---|---|---|
| Complete GPIO mapping | `NSS=5`, `RST=14`, `DIO0=2`, `SCK=18`, `MISO=13`, `MOSI=11` | `NSS=10`, `RST=14`, `DIO0=2`, `SCK=12`, `MISO=13`, `MOSI=11` |
| GPIO availability (silicon) | All 6 in `SOC_GPIO_VALID_GPIO_MASK` | All 6 in `SOC_GPIO_VALID_GPIO_MASK` |
| Flash/PSRAM conflict (`26–37`) | None (`2, 5, 11, 13, 14, 18` all `< 26`) | None (`2, 10, 11, 12, 13, 14` all `< 26`) |
| Native USB conflict (`19, 20`) | None | None |
| Boot/strapping impact (`0, 3, 45, 46`) | None (zero strapping pins used) | None (zero strapping pins used) |
| Physical board header exposure | **NOT VERIFIED** (must confirm `5, 14, 2, 18, 13, 11` on DOIT pinout) | **NOT VERIFIED** (must confirm `10, 14, 2, 12, 13, 11` on DOIT pinout) |
| Electrical compatibility | 3.3V CMOS I/O; SPI routed via ESP32-S3 GPIO matrix (low-speed LoRa SPI `<= 8 MHz` works cleanly) | 3.3V CMOS I/O; uses native `esp32s3` variant FSPI IOMUX pins (`SS=10, MOSI=11, SCK=12, MISO=13`) |
| Physical wires to change | **2 wires** (`MISO: 19->13`, `MOSI: 23->11`) | **4 wires** (`NSS: 5->10`, `SCK: 18->12`, `MISO: 19->13`, `MOSI: 23->11`) |
| Required firmware changes | Update `kSuppliedGatewayLoraPins` in [gateway_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_pins.h) & status text in [lora_radio.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/lora_radio.cpp) after approval | Same, updating `nss=10`, `sck=12`, `miso=13`, `mosi=11` |
| Pros & Risks | **Pro:** Minimal rewiring (2 wires); `GPIO 11/13` match FSPI data pins. **Risk:** Uses GPIO matrix for `SCK/NSS`; assumes `5, 14, 2, 18` are exposed and free on DOIT board | **Pro:** Matches `variants/esp32s3/pins_arduino.h` hardware FSPI IOMUX defaults (`10–13`), zero GPIO matrix delay. **Risk:** Requires moving 4 wires instead of 2 |

**Recommendation Status:** **OWNER DECISION REQUIRED** (once physical DOIT Dual Type-C pinout headers are verified in Stage 0; Option A minimizes wiring changes if `5, 14, 2, 18` are free, while Option B aligns natively with `esp32s3` FSPI IOMUX).

---

## 6. Pole Board & GPIO Findings

Target: `esp32dev` (`Espressif ESP32 Dev Module`, 30-pin ESP32 DevKit reported), `variants/esp32/pins_arduino.h`, `soc/esp32/include/soc/soc_caps.h`, [pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h):

- **Silicon Valid Mask (`esp32`):** `GPIO 0..39` excluding `24, 28, 29, 30, 31` (internal flash `6–11` also reserved). Output-capable: `0..33` (excluding `24, 28–31`); `34..39` are **input-only** with no internal pull-up/pull-down.
- **Physical 30-pin DevKit Header Availability:** Typically exposes `VIN, GND, 3V3, EN, VP(36), VN(39), 34, 35, 32, 33, 25, 26, 27, 14, 12, 13, 23, 22, TX(1), RX(3), 21, 19, 18, 5, 17, 16, 4, 2, 15` (varies slightly by clone; `GPIO 28` does **not** exist in ESP32 silicon and is rejected by `RelayDriver::isValidEsp32OutputGpio()`). Exact 30-pin clone silkscreen verification is **`NOT VERIFIED — OWNER HARDWARE CONFIRMATION REQUIRED`**.
- **Boot / Strapping Observations on Pole GPIOs:**
  - `GPIO 2` (`POLE_LORA_DIO0 = 2`): On classic 30-pin ESP32 DevKit boards, `GPIO 2` is a **boot strapping pin** (must be LOW or floating during UART download/flashing mode) and typically drives the **onboard blue LED**. Because `Pole` firmware uses SPI polling (`LoRa.parsePacket()`) and does not attach interrupts to `DIO0`, `DIO0` is normally low/idle when SX1278 is reset (`RST` pulsed by `LoRa.begin()`), **except** if an external SX1278 asserts `DIO0` HIGH during UART flashing, which could block `esptool` entry into download mode.
  - `GPIO 5` (`POLE_LORA_NSS = 5`): Strapping pin (internal pull-up) and emits brief ROM boot PWM. Harmless while `SCK` is idle (`SPI.begin` runs later in `initPoleLora()`).
  - `GPIO 14` (`POLE_LORA_RST = 14`): Outputs brief ROM boot PWM on classic ESP32 before `initPoleLora()` runs, simply pulsing RA-02 reset before `LoRa.begin()` resets it cleanly.
  - `GPIO 18` (`SCK`), `GPIO 19` (`MISO`), `GPIO 23` (`MOSI`): Standard ESP32 VSPI IOMUX pins (`pins_arduino.h`), non-strapping, safe.
  - `GPIO 26` (`POLE_RELAY_PIN = 26`): Valid output GPIO, non-strapping, no ROM boot PWM.
  - `GPIO 34` (`POLE_ZMPT_ADC_PIN = 34`): `ADC1_CH6`, input-only, non-strapping, no internal pull-up/down.

---

## 7. Relay Electrical Interface & Polarity Findings

Inspected [pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h#L40-L55), [relay_driver.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/relay_driver.h), [relay_driver.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/relay_driver.cpp), and [pole/src/main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp#L440):

1. **Current Firmware Polarity Assumption:** **NONE** — `POLE_RELAY_POLARITY` defaults to `MSCB_RELAY_POLARITY_UNCONFIRMED` (`0`). `RelayDriver::begin()` returns `false`, never calls `pinMode()`, and `applyCommand()` returns `RELAY_UNCONFIGURED` (`0xFF` readback).
2. **Physical Relay Module Interface:** **`NOT VERIFIED — OWNER HARDWARE CONFIRMATION REQUIRED`**. Must confirm:
   - Whether module is active-HIGH or active-LOW.
   - Supply voltage (`5V` vs `3.3V`) and coil current (typical `SRD-05VDC-SL-C` draws `~70–80 mA` at 5V — ESP32 GPIOs max ~`20–40 mA` and `3.3V` only, so ESP32 must **never** drive a relay coil directly; requires onboard BJT/MOSFET/optocoupler driver).
   - **3.3V Compatibility on 5V Active-LOW Optocoupled Modules:** Many 5V active-LOW modules wire `5V -> resistor -> optocoupler LED -> IN`. When ESP32 `GPIO 26` outputs `3.3V` (`HIGH` = intended OFF) or floats (`Hi-Z` at boot), `5V - 3.3V = 1.7V` across the optocoupler LED + indicator LED can keep the relay partially energized OR forward-bias ESD protection diodes into `GPIO 26` (`> 3.6V`). Requires `JD-VCC` isolation with `VCC` tied to `3.3V` (if verified sufficient to trigger optocoupler) or an NPN/N-MOSFET level-shifting transistor stage.
3. **Startup / Boot / OTA / Rollback Safe-Output Analysis:**
   - **During reset / ROM bootloader / unconfirmed polarity:** `GPIO 26` is **floating (`Hi-Z`)**. Without an external pull-down (for active-HIGH) or pull-up to 3.3V (for active-LOW), high-impedance driver inputs can spuriously trigger the relay during reset, OTA reboot, or rollback!
   - **Verified code-ordering risk when polarity is later set to `ACTIVE_LOW`:** In [relay_driver.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/relay_driver.cpp#L81-L88), `pinMode(pin_, OUTPUT)` executes *before* `writeHardwareLevel(1)`. On ESP32, the output latch defaults to `0` (`LOW`) after reset, creating a brief active-LOW glitch pulse during `setup()`. Before enabling `ACTIVE_LOW` in production, `digitalWrite(pin_, HIGH)` should be ordered before `pinMode(pin_, OUTPUT)` (deferred until owner authorizes code edits).
   - **Persisted State Restore on Boot:** In [pole/src/main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp#L440-L442) and [pole_mesh_node.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/pole_mesh_node.cpp#L39-L51), `restorePersistedState()` re-applies `desiredRelayOn_` only if polarity is confirmed; during Repair 05 (`UNCONFIRMED`) and `OtaBootValidator` checks, relay switching is never triggered.

---

## 8. ZMPT101B ADC Compatibility Findings

Inspected [pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h#L57-L75) and [zmpt_sensor.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/zmpt_sensor.cpp):

- **Assigned GPIO & ADC Channel:** `GPIO 34` (`ADC1_CH6`, input-only). Validated by `isValidEsp32Adc1Pin()`. Immune to ADC2/Wi-Fi conflicts (and Pole does not enable Wi-Fi). Physical availability on the 30-pin DevKit is expected (`D34`) but **`NOT VERIFIED — OWNER HARDWARE CONFIRMATION REQUIRED`**.
- **ADC Configuration:** 12-bit (`analogReadResolution(12)`, `0–4095`), `ADC_11db` attenuation (`analogSetPinAttenuation(34, ADC_11db)`).
- **Sampling & DSP:** `80` samples at `500 us` spacing (`~2 kHz`, `40 ms` window = 2 full 50 Hz AC cycles); DC bias window check `400.0 <= mean <= 3700.0`; AC RMS `sqrt(sum((x - mean)^2)/N) * (3.3 / 4095.0) * sensitivity`; range guard `0 <= acVolts <= 600.0`.
- **Defaults:** `POLE_ZMPT_CALIBRATION_VERIFIED = 0`, `POLE_ZMPT_SENSITIVITY = 0.0f` -> returns `VoltageSensorStatus::UNCALIBRATED` (`valid = false`, `0 V`).
- **Electrical & Linearity Risks (`NOT VERIFIED — OWNER HARDWARE CONFIRMATION REQUIRED`):**
  1. **5V vs 3.3V Module Supply:** Standard ZMPT101B breakout boards use an **LM358** designed for `5V VCC` (bias `2.5V`, peak swing `0` to `~3.5–5V`). At `3.3V VCC`, LM358 (`V_OH ≈ VCC - 1.5V = 1.8V`) clips the positive half-cycle near `1.8V` (only `~0.15V` headroom above `1.65V` bias). At `5V VCC` wired directly to `GPIO 34`, `2.5V` midpoint + positive peaks exceed ESP32's `ADC_11db` linear ceiling (`2450 mV`), saturate at `~3.1–3.3V`, and can **damage `GPIO 34` above `3.6V`**. A **5V supply with an output resistive voltage divider (e.g., scaling 0–5V to ~0–2.4V with ~1.2V bias) and 3.3V Schottky clamp** (or a verified 3.3V rail-to-rail op-amp module) must be confirmed before connecting AC.
  2. **ADC Linearity & Clipping:** `zmpt_sensor.cpp` uses raw `analogRead()` rather than `analogReadMilliVolts()` and does not explicitly reject rail-clipped samples (`0` or `4095`).

---

## 9. ZMPT101B Calibration Requirements & Safe Plan

Calibration must **not** use live mains in bench commissioning; use an isolated low-voltage AC source (e.g., `12–24 Vrms` isolation transformer or calibrated isolated AC variac) or qualified-personnel isolated mains rig only after Stage 6 approval:

1. **Reference Voltage:** Known isolated AC source measured simultaneously by a calibrated True-RMS multimeter (`V_ref_rms`).
2. **Sampling Duration & Rate:** Firmware fixed `40 ms` window (`80` samples at `2 kHz`, 2 cycles @ 50 Hz).
3. **ADC Verification:** Measure zero-input DC midpoint (`meanAdcRaw` expected `1200–2500` depending on divider/bias, safely within `400..3700`) and verify peak waveform stays strictly inside linear `150–2450 mV` (`~186..3040` raw) with zero `0` or `4095` clipping.
4. **RMS & Offset Correction:** Firmware automatically subtracts `meanAdcRaw` per window; record `adcRmsVolts` across >= 10 consecutive readings at `V_ref_rms`.
5. **Gain Calibration:** Compute `POLE_ZMPT_SENSITIVITY = V_ref_rms / mean(adcRmsVolts)`. Do **not** invent a constant; record measured value from instrument readings.
6. **Repeatability & Error:** Verify across at least 3 test points (e.g. `0 V`, nominal `V_ref_rms`, `+10%`) and confirm error within target tolerance (e.g. `<= +/-2%` in linear ADC window).
7. **Disconnection Detection:** Disconnect sensor output / power and confirm `meanAdcRaw` leaves `[400, 3700]` or `adcRmsVolts` fails, reporting `DISCONNECTED` (`valid = false`).
8. **Persistence:** Apply calibrated constants via owner-approved build flags (`-DPOLE_ZMPT_CALIBRATION_VERIFIED=1 -DPOLE_ZMPT_SENSITIVITY=<measured>f -DPOLE_ZMPT_VREF=<measured_3v3>f`).

---

## 10. SX1278 RA-02 Power, Logic-Level & Antenna Compatibility

Verified from Ai-Thinker RA-02 / Semtech SX1278 datasheets and [lora_radio_config.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/lora_radio_config.h):

- **Supply Voltage:** `3.3V` nominal (`1.8V–3.7V` max). **NOT 5V tolerant** on `VCC` or any logic pin.
- **Logic Levels:** `3.3V` CMOS SPI (`NSS, SCK, MISO, MOSI`), `RESET`, `DIO0` — directly compatible with ESP32 and ESP32-S3 `3.3V` GPIOs (never connect `5V` or drive from a GPIO pin).
- **Operating Currents (SX1278 / RA-02):** TX at `+20 dBm` (`PA_BOOST`, `PA_DAC = 0x87`, `OCP = 140 mA` in `LoRa.cpp:447-448`): **`<= 120 mA`** peak; RX: `~10.8–12.15 mA`; Sleep: `~0.2 uA`.
- **Decoupling & Grounding:** Solid low-inductance `GND` to ESP32/ESP32-S3 ground; place `10 uF` + `100 nF` decoupling capacitors close to RA-02 `VCC`/`GND` pins to absorb TX current steps.
- **RF Settings (Unchanged from Repair 04A):** `433 MHz` (`433000000 Hz`), `SF7`, `BW 125 kHz`, `CR 4/5`, Preamble `8` symbols, Explicit Header, CRC `ON`, Sync Word `0x12`, `+20 dBm`. Note: **RA-02** is specifically the 410–525 MHz SX1278 module (`433 MHz` compatible), but physical label (`RA-02` vs `RA-01`/frequency marking) is **`NOT VERIFIED — OWNER HARDWARE CONFIRMATION REQUIRED`**.
- **Antenna Requirement:** **NEVER transmit (`LoRa.endPacket()`) without a properly matched 433 MHz 50-ohm antenna connected** to the RA-02 IPEX/u.FL connector (high VSWR at `+20 dBm` can damage the SX1278 PA).

---

## 11. Gateway & Pole Power Budget

| Component | Supply requirement | Estimated peak current | Existing supply | Result |
|---|---|---:|---|---|
| Gateway ESP32-S3 (`N16R8`) | `3.3V` (via USB `5V` -> onboard 3.3V LDO) | `300–355+ mA` (Wi-Fi TX bursts; Espressif recommends `>= 500 mA` rail) | Onboard DevKit LDO (**IC & rating NOT VERIFIED**) | **Needs Verification (`HW-08`)** |
| Gateway RA-02 (SX1278) | `3.3V` (`1.8–3.7V`, `10 uF + 100 nF` decoupling) | `<= 120 mA` (`+20 dBm` TX); `~12 mA` RX | DevKit `3.3V` pin (shared with ESP32-S3 Wi-Fi TX -> **~475 mA combined peak**) | **Brownout Risk on weak USB cables / small LDO (`HW-08`)** |
| Pole ESP32 (30-pin DevKit) | `3.3V` (via `5V` -> onboard LDO, e.g. AMS1117-3.3) | `~80–150 mA` (CPU active, Wi-Fi/BT disabled) | Onboard DevKit LDO (**IC & VIN NOT VERIFIED**) | **Needs Verification (`HW-08`)** |
| Pole RA-02 (SX1278) | `3.3V` (`1.8–3.7V`) | `<= 120 mA` (`+20 dBm` TX) | Pole `3.3V` pin (**~200–270 mA combined peak**) | **Needs LDO thermal/dropout check (`HW-08`)** |
| Pole Relay Module | Typically `5.0V` (`SRD-05VDC-SL-C`); `3.3V` logic interface **NOT VERIFIED** | `~70–80 mA` coil (active) + `~15–20 mA` opto | External `5V` / `VIN` rail (**NOT VERIFIED**) | **Blocked (`HW-05`, `HW-08`)** — never power coil from `3.3V` or GPIO; avoid `12V` on AMS1117 VIN (`> 3W` thermal shutdown risk) |
| Pole ZMPT101B Module | Typically `5.0V` (LM358 module) | `~10 mA` | `5V` rail (**NOT VERIFIED**) | **Blocked (`HW-07`)** — verify 5V vs 3.3V & ADC divider/clamp |

---

## 12. Complete Hardware Pin Ownership Matrix

### Gateway (`gateway_esp32s3`)

| Device | Peripheral | GPIO | Direction | Electrical requirement | Source | Status |
|---|---|---:|---|---|---|---|
| Gateway | LoRa `NSS` | `5` | Output | 3.3V logic | [gateway_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_pins.h#L40) | Silicon valid; board header **NOT VERIFIED** |
| Gateway | LoRa `RESET` | `14` | Output | 3.3V logic | [gateway_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_pins.h#L41) | Silicon valid; board header **NOT VERIFIED** |
| Gateway | LoRa `DIO0` | `2` | Input (unused IRQ) | 3.3V logic | [gateway_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_pins.h#L42) | Silicon valid (non-strapping on S3); board LED/pull **NOT VERIFIED** |
| Gateway | LoRa `SCK` | `18` | Output | 3.3V logic | [gateway_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_pins.h#L43) | Silicon valid; board header **NOT VERIFIED** |
| Gateway | LoRa `MISO` | `19` | Input | 3.3V logic | [gateway_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_pins.h#L44) | **FATAL CONFLICT** (`USB D-` on `GPIO 19`) |
| Gateway | LoRa `MOSI` | `23` | Output | 3.3V logic | [gateway_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_pins.h#L45) | **FATAL CONFLICT** (`GPIO 23` does not exist on S3) |
| Gateway | Native USB `D-/D+` | `19, 20` | Bidir | USB PHY | `soc_caps.h`, `ARDUINO_USB_MODE=1` | Owned by Native USB (`19` collides with LoRa MISO) |
| Gateway | UART0 Console | `43, 44` | TX / RX | 3.3V UART | `variants/esp32s3/pins_arduino.h` | Owned by `Serial` / USB-UART bridge |
| Gateway | Internal Flash / OPI PSRAM | `26–37` | Reserved | Internal bus | `soc_caps.h`, N16R8 spec | Reserved; must remain unconnected |
| Gateway | Onboard RGB LED | `48` or `38` | Output | 3.3V WS2812 | `pins_arduino.h` (`48`) / DOIT (`38`) | Board-specific (**NOT VERIFIED**) |

### Pole (`pole_esp32`)

| Device | Peripheral | GPIO | Direction | Electrical requirement | Source | Status |
|---|---|---:|---|---|---|---|
| Pole | LoRa `NSS` | `5` | Output | 3.3V logic (strapping/boot PWM) | [pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h#L17) | Configurable baseline; physical wiring **NOT VERIFIED** |
| Pole | LoRa `RESET` | `14` | Output | 3.3V logic (boot PWM) | [pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h#L21) | Configurable baseline; physical wiring **NOT VERIFIED** |
| Pole | LoRa `DIO0` | `2` | Input (unused IRQ) | 3.3V logic (strapping + DevKit LED) | [pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h#L25) | Configurable baseline; monitor `esptool` boot strapping |
| Pole | LoRa `SCK` | `18` | Output | 3.3V logic (VSPI) | [pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h#L29) | Configurable baseline; physical wiring **NOT VERIFIED** |
| Pole | LoRa `MISO` | `19` | Input | 3.3V logic (VSPI) | [pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h#L33) | Configurable baseline; physical wiring **NOT VERIFIED** |
| Pole | LoRa `MOSI` | `23` | Output | 3.3V logic (VSPI) | [pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h#L37) | Configurable baseline; physical wiring **NOT VERIFIED** |
| Pole | Relay control | `26` | Output | Driver/opto interface (3.3V safe) | [pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h#L50), [relay_driver.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/relay_driver.cpp#L82) | Valid GPIO; **Unverified polarity & driver** (`GPIO 28` rejected) |
| Pole | ZMPT101B ADC | `34` | Input-only | `ADC1_CH6` (`0.15–2.45V` linear, `<= 3.3V` abs) | [pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h#L62), [zmpt_sensor.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/zmpt_sensor.cpp#L40) | Valid ADC1 pin; **Uncalibrated & 5V conditioning NOT VERIFIED** |
| Pole | UART0 Console | `1, 3` | TX / RX | 3.3V UART | `variants/esp32/pins_arduino.h` | Owned by `Serial` / USB-UART bridge |
| Pole | Internal Flash | `6–11` | Reserved | Internal SPI flash | ESP32 datasheet | Reserved; never use |

*No GPIO is assigned to multiple subsystems within firmware (except Gateway `GPIO 19` colliding with Native USB `D-`).*

---

## 13. Repair 01–04A Software / Hardware Compatibility Assessment

- **Gateway & Pole LoRa Init & Repair 04A Shared Config:** Both consume `mscb::lora::kActiveRadioConfig` and `ota::RadioTxPacer` cleanly; no `DIO0` ISR is attached (`LoRa.parsePacket()` + blocking `LoRa.endPacket()` + `LoRa.receive()`), so `DIO0` polling is unaffected if moved, and `SPI.begin(sck, miso, mosi, nss)` allows remapping Option A or Option B seamlessly once approved.
- **Gateway Wi-Fi & Telegram (`Core 0` TLS):** Unaffected by Option A/B GPIO choices; requires adequate 3.3V supply (`>= 500 mA` peak headroom) so Wi-Fi TX + LoRa TX do not trigger brownout resets.
- **Repair 01 (NVS) & Repair 02 (`NonceManager`):** Independent of external GPIOs; uses `Preferences` on internal flash (`nvs` 20 KB partition).
- **Repair 01A & Repair 03 (Boot Validation & Rollback):** `GatewayApp::evaluateGatewayBootValidation()` permits `PIN_CONFLICT` without false rollback while enforcing radio health once pins are valid; `Pole` `OtaBootValidator` checks `relay().isPinValid()` (`GPIO 26` passes) and `voltageSensor().begin()` (`GPIO 34` passes) while keeping `POLE_RELAY_POLARITY = UNCONFIRMED` safe without energizing relays. Both `esp32s3` and `esp32` SDK `sdkconfig.h` confirm `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE = 1`.
- **Repair 04 & 04A (Multi-Hop OTA & Airtime Pacing):** `SF7 / BW 125 kHz / CR 4/5` pacing (`165–298 ms` airtimes, `261 / 843 / 1254 ms` pacing) and `TX/RX` turnaround (`20 ms` Gateway, `25 ms` Pole) operate identically over SPI regardless of which valid SPI GPIOs are approved.

---

## 14. Hardware Blocker Register

| ID | Blocker | Current evidence | Status | Required owner action | Blocks |
|---|---|---|---|---|---|
| `HW-01` | Gateway `N16R8` vs PlatformIO `N8`/no-PSRAM mismatch | `esp32-s3-devkitc-1.json` uses `8MB`, `qio_qspi`, no PSRAM; `N16R8` needs `qio_opi` for PSRAM | **Confirmed (SDK); Physical marking needs inspection** | Inspect DOIT board / `N16R8` shield marking and approve `N8` compatibility vs `qio_opi` + `16MB` config | Gateway memory/PSRAM & partition approval |
| `HW-02` | Gateway LoRa `MISO`/`MOSI` pin conflict (`GPIO 19`, `GPIO 23`) | Confirmed in `soc_caps.h`, `gateway_pins.cpp`, and `GATEWAY_LORA_PIN_PROPOSAL.md` | **Confirmed** | Inspect DOIT board pins, choose Option A or Option B, authorize physical rewiring & code update | Gateway LoRa radio |
| `HW-03` | Gateway `DIO0` (`GPIO 2`) & shared board pins (`5, 14, 18`) | Non-strapping on ESP32-S3 SoC (`GPIO 0,3,45,46` only); DOIT PCB routing unverified | **Needs documentation / physical inspection** | Confirm `GPIO 2, 5, 14, 18` are exposed and free of onboard LED/pulls on DOIT board | Gateway radio |
| `HW-04` | Pole relay polarity unknown (`UNCONFIRMED`) | `POLE_RELAY_POLARITY = 0` in `pole_pins.h` | **Confirmed** | Confirm physical relay module `ACTIVE_HIGH` vs `ACTIVE_LOW` | Relay activation |
| `HW-05` | Relay electrical driver & 3.3V interface compatibility | Unknown module circuit; 5V active-LOW opto risks back-feeding `GPIO 26` | **Not confirmed — needs documentation & inspection** | Provide relay module schematic/part #, verify 3.3V logic, add external pull resistor | Relay safety |
| `HW-06` | ZMPT101B calibration missing | `POLE_ZMPT_CALIBRATION_VERIFIED = 0`, `SENSITIVITY = 0.0f` | **Confirmed** | Run Stage 6 low-voltage isolated calibration against True-RMS meter | Accurate AC voltage reporting |
| `HW-07` | ZMPT101B 5V output vs ESP32 `GPIO 34` ADC compatibility | Standard LM358 `5V` module outputs `2.5V` bias / `> 3.3V` peaks; ESP32 `ADC_11db` linear `<= 2.45V`, abs max `3.6V` | **Not confirmed — needs documentation & inspection** | Confirm ZMPT supply/circuitry and verify resistive divider/clamp keeps peak `<= 2.45V` (abs `< 3.3V`) | Sensor safety |
| `HW-08` | Power-supply headroom & regulator thermal budget | Gateway Wi-Fi+LoRa peak `~475 mA`; Pole+Relay+ZMPT `~360 mA`; AMS1117 fails above `5V` VIN with Wi-Fi | **Not confirmed — needs inspection** | Confirm regulator IC, `5V` regulated supply current rating (`>= 1A` recommended), and decoupling caps | Radio/system stability |
| `HW-09` | Physical RA-02 variant & 433 MHz antenna | Firmware sets `433 MHz`, `+20 dBm`; physical module & antenna uninspected | **Not confirmed — needs physical inspection** | Confirm `RA-02` (433 MHz SX1278) marking and 50-ohm 433 MHz antenna connected before any TX | Radio testing |
| `HW-10` | `RelayDriver::begin()` `ACTIVE_LOW` boot glitch & `Hi-Z` reset float | `relay_driver.cpp:82-88` calls `pinMode(OUTPUT)` before `writeHardwareLevel(HIGH)`; `GPIO 26` floats at reset | **Confirmed in source** | Add external pull resistor matching polarity AND fix output-precharge order before enabling `ACTIVE_LOW` | Relay boot safety |

*(Note: `HW-04`..`HW-07` and `HW-10` do not block Stage 2/3/4 LoRa radio verification provided the relay and ZMPT101B remain physically disconnected.)*

---

## 15. Safe Staged Bench Commissioning Plan (DO NOT EXECUTE NOW)

### Stage 0 — Physical Identification (Power OFF)
- **Prerequisites:** All boards unpowered, disconnected from USB and mains.
- **Procedure:** Photograph/record exact markings for: (1) Gateway DOIT Dual Type-C PCB silkscreen & regulator IC, (2) ESP32-S3 shield laser marking (`N16R8` vs `N8`), (3) Pole 30-pin ESP32 DevKit PCB & regulator IC, (4) RA-02 shields & 433 MHz antennas, (5) Relay module part # & `JD-VCC` jumper/opto schematic, (6) ZMPT101B module marking & op-amp IC, (7) Bench 5V/3.3V PSU ratings.
- **Pass/Fail:** Complete BOM & pinout sheet verified; **Fail/Rollback:** Stop if any module is 5V-only LoRa or non-433 MHz (e.g. SX1276 868/915 MHz).

### Stage 1 — Power-Off Electrical Inspection (Power OFF)
- **Prerequisites:** Stage 0 complete; multimeter in continuity/resistance mode.
- **Procedure:** Verify wire-to-pin continuity, no `VCC`-to-`GND` shorts, common `GND` continuity, RA-02 connected to `3.3V` ONLY (never `5V`), 433 MHz antennas tightly attached, relay load & mains **disconnected**, ZMPT101B mains side **disconnected**.
- **Pass/Fail:** Zero shorts, verified `3.3V` radio rail, verified antennas; **Fail/Rollback:** Rewire before applying any power.

### Stage 2 — Gateway Board Validation (Requires Owner Approval of `HW-01`, `HW-08`)
- **Prerequisites:** Stages 0–1 passed; owner-approved `platformio.ini` memory/board setting; LoRa detached or approved pins wired.
- **Procedure:** Connect UART USB (`115200` baud), flash approved build, verify boot banner, flash size, PSRAM size (if `qio_opi` enabled), `ota_0`/`ota_1` + rollback state, NVS/LittleFS init, Wi-Fi & Telegram `getMe()`, and hardware reset cycling.
- **Pass/Fail:** Zero brownout/PSRAM panics, clean `APP_MARKED_VALID`, valid `NonceManager`; **Fail/Rollback:** Revert to known-good USB flash; do not proceed to radio.

### Stage 3 — Pole Board Validation (Requires Owner Approval of `HW-04`..`HW-10` or Isolation)
- **Prerequisites:** Stages 0–1 passed; relay load & ZMPT mains disconnected.
- **Procedure:** Flash Pole DevKit, verify `115200` baud banner, Pole MAC-derived ID, `OtaBootValidator` `VALID` state, `GPIO 26` resting voltage (verify relay stays OFF), `GPIO 34` `UNCALIBRATED` status (`0 V` reported, never `230 V`).
- **Pass/Fail:** No brownout, relay remains de-energized across power-on/reset, `NonceManager` ready; **Fail/Rollback:** Disconnect power and resolve GPIO/power fault.

### Stage 4 — Radio Validation (Requires Owner Approval of `HW-02`, `HW-03`, `HW-09`)
- **Prerequisites:** Stages 2–3 passed; 433 MHz antennas verified on **both** Gateway and Pole; approved Option A/B wiring applied.
- **Procedure:** Verify `LoraRadio::begin()` prints `Ready: freq=433000000 Hz SF7 BW=125000 Hz CR=4/5 Preamble=8 CRC=ON TX=20 dBm Sync=0x12`, exchange single `GATEWAY_BEACON` / `DISCOVERY_REPORT`, verify `MESH_PING`/`MESH_PONG`, AES-128-GCM authentication, RSSI/SNR, and RX/TX turnaround without brownout or queue overflow.
- **Pass/Fail:** Bidirectional authenticated exchange with clean RSSI/SNR and zero brownouts; **Fail/Rollback:** Check SPI wiring, decoupling, and LDO `3.3V` rail under TX load.

### Stage 5 — Relay Validation (Requires Owner Approval of `HW-04`, `HW-05`, `HW-10`)
- **Prerequisites:** Stage 4 passed; confirmed polarity + driver + external pull resistor + `RelayDriver::begin()` glitch fix applied.
- **Procedure:** Test with **no mains load** (LED/bench multimeter on relay contacts only): verify default OFF across power-up, EN reset, `RELAY_CMD` ON/OFF, `OTA` trial boot, and forced rollback. Only after isolated contact verification, test an isolated low-voltage bench load.
- **Pass/Fail:** Zero spurious ON glitches on power-up/reset/boot/rollback; contact state matches `actualRelayState` and `gpioReadback`; **Fail/Rollback:** Immediately remove `POLE_RELAY_POLARITY` confirmation (`0`) and disconnect load.

### Stage 6 — ZMPT101B Calibration (Requires Owner Approval of `HW-06`, `HW-07`)
- **Prerequisites:** Stage 3 passed; verified `3.3V`-safe output conditioning (peak `<= 2.45V` linear, `< 3.3V` max); **isolated low-voltage AC source only (NO LIVE MAINS)**.
- **Procedure:** Apply known isolated AC reference (`V_ref_rms`), inspect DC bias (`meanAdcRaw` in `1200–2500`) and waveform min/max (`> 0` and `< 4095`), compute `POLE_ZMPT_SENSITIVITY`, re-test at 3 reference points (`0V`, nominal, `+10%`), and verify disconnection triggers `DISCONNECTED`.
- **Pass/Fail:** Error within target tolerance (`<= +/-2%`), zero rail clipping, honest `DISCONNECTED` on open circuit; **Fail/Rollback:** Keep `POLE_ZMPT_CALIBRATION_VERIFIED=0`.

### Stage 7 — Mesh Verification (Requires Stages 4–6 Passed)
- **Procedure:** Test 1-hop Pole 1, 1-hop Pole 2, 2-hop indirect Pole, 3-hop chain, parent failover (power off intermediate parent), heartbeat recovery, command supersession, and duplicate/replay rejection.
- **Pass/Fail:** Authenticated end-to-end ACKs only from true destination, failover completes cleanly, zero duplicate command execution; **Fail/Rollback:** Hold OTA stage until mesh stability passes.

### Stage 8 — OTA Hardware Verification (Requires Separate Explicit Owner Approval)
- **Prerequisites:** Stage 7 passed; separate owner sign-off.
- **Procedure:** Execute direct 1-hop Pole OTA, 2-hop OTA, 3-hop OTA, induced packet/ACK loss recovery, SHA-256 verification, post-reboot `OtaBootValidator` confirmation + `OTA_VERIFY_ACK`, and intentional bad-boot rollback verification.
- **Pass/Fail:** Target boots new firmware cleanly, clears `ota_psess` only after `OTA_VERIFY_ACK`, and bad image rolls back to prior slot and reports `ROLLBACK_DETECTED`; **Fail/Rollback:** Recover via USB serial flash.

---

## 16. Owner Approval Matrix

| Decision | Recommendation | Evidence | Owner approval |
|---|---|---|---|
| Gateway board & memory config (`HW-01`) | Verify `N16R8` marking; if confirmed, adopt `board_build.arduino.memory_type = qio_opi` + `-DBOARD_HAS_PSRAM` (and optionally `default_16MB.csv` via USB flash) | `esp32-s3-devkitc-1.json` (`N8`, `qio_qspi`) vs `qio_opi/sdkconfig.h` | **Pending** |
| Gateway LoRa Option A vs Option B (`HW-02`, `HW-03`) | Confirm DOIT header pins first; **Option A** (`MISO=13`, `MOSI=11`, keep `5,14,2,18`) for minimal 2-wire change, or **Option B** (`NSS=10, MOSI=11, SCK=12, MISO=13`) for native FSPI IOMUX | `GATEWAY_LORA_PIN_PROPOSAL.md`, `soc_caps.h`, `esp32s3/pins_arduino.h` | **Pending — OWNER DECISION REQUIRED** |
| Pole relay polarity & driver (`HW-04`, `HW-05`, `HW-10`) | Do not assume; inspect module, confirm active level & 3.3V driver, add external pull resistor, and pre-set output level before `pinMode(OUTPUT)` | `pole_pins.h` (`UNCONFIRMED`), `relay_driver.cpp:82-88` | **Pending** |
| ZMPT101B GPIO & 3.3V conditioning (`HW-06`, `HW-07`) | Keep `GPIO 34` (`ADC1_CH6`); verify module circuit & divider/clamp for `<= 2.45V` linear (`< 3.3V` abs) before Stage 6 low-voltage calibration | `zmpt_sensor.cpp`, ESP32 ADC 11dB datasheet | **Pending** |
| Power supply & antennas (`HW-08`, `HW-09`) | Verify onboard 3.3V LDO >= `500 mA` (Gateway) / `300 mA` (Pole), 5V input (never 12V on AMS1117), `10uF+100nF` RA-02 decoupling, and 433 MHz antennas | SX1278 (`120 mA`), ESP32-S3 (`355+ mA`), AMS1117 specs | **Pending** |

---

## 17. Software Regression Results (From Read-Only Baseline Verification)

*(Verified immediately prior to Repair 05 audit with zero source changes since; **does NOT constitute physical hardware readiness**):*
- `pio test -e native` (`PLATFORMIO_SRC_DIR=C:\Users\panka\OneDrive\Desktop\MSCB`): `8 / 8` suites, **`43 / 43` test cases PASSED** (`0` failed, `0` skipped, `00:01:11.801`).
- `pio run -e gateway_esp32s3`: `SUCCESS` (`0` errors, `0` warnings) — RAM `15.3%` (`50216` / `327680` B), Flash `37.0%` (`1238205` / `3342336` B).
- `pio run -e pole_esp32`: `SUCCESS` (`0` errors, `0` warnings) — RAM `7.0%` (`23052` / `327680` B), Flash `27.5%` (`361056` / `1310720` B).

---

## 18. Files Inspected

- Project & build config: [platformio.ini](file:///c:/Users/panka/OneDrive/Desktop/MSCB/platformio.ini), [GATEWAY_LORA_PIN_PROPOSAL.md](file:///c:/Users/panka/OneDrive/Desktop/MSCB/GATEWAY_LORA_PIN_PROPOSAL.md), [HARDWARE_CONFIGURATION_REPORT.md](file:///c:/Users/panka/OneDrive/Desktop/MSCB/docs/HARDWARE_CONFIGURATION_REPORT.md)
- Gateway firmware: [gateway_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_pins.h), [gateway_pins.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_pins.cpp), [lora_radio.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/lora_radio.h), [lora_radio.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/lora_radio.cpp), [gateway_mesh.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_mesh.cpp), [gateway_app.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_app.cpp), [main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/main.cpp), [app_config.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/app_config.h)
- Pole firmware: [pole_pins.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_pins.h), [relay_driver.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/relay_driver.h), [relay_driver.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/relay_driver.cpp), [zmpt_sensor.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/zmpt_sensor.h), [zmpt_sensor.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/zmpt_sensor.cpp), [pole_mesh_node.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_mesh_node.h), [pole_mesh_node.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/pole_mesh_node.cpp), [pole/src/main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp), [pole/README.md](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/README.md)
- Shared config & protocol: [lora_radio_config.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/lora_radio_config.h), [ota_protocol.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/ota_protocol.h), [ota_protocol.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/ota_protocol.cpp)
- PlatformIO / Espressif SDK & LoRa library: `esp32-s3-devkitc-1.json`, `esp32dev.json`, `freenove_esp32_s3_wroom.json`, `4d_systems_esp32s3_gen4_r8n16.json`, `default_8MB.csv`, `default_16MB.csv`, `default.csv`, `variants/esp32s3/pins_arduino.h`, `variants/esp32/pins_arduino.h`, `soc/esp32s3/include/soc/soc_caps.h`, `soc/esp32/include/soc/soc_caps.h`, `qio_qspi/include/sdkconfig.h`, `qio_opi/include/sdkconfig.h`, `esp32-libs/*/include/sdkconfig.h`, `.pio/libdeps/gateway_esp32s3/LoRa/src/LoRa.cpp`

---

## 19. Explicit Safety & Git Hygiene Confirmations

- **No source files modified:** Confirmed (`git diff --stat` unchanged from pre-Repair 05 state: `24 files changed, 2807 insertions(+), 351 deletions(-)` from Repairs 01–04A).
- **No pin mapping changed:** Confirmed.
- **No hardware powered, rewired, or flashed:** Confirmed.
- **No commit or push performed:** Confirmed.
- **`git status --short --branch`:** `## main...origin/main` (plus `MSCB_REPAIR_05_HARDWARE_READINESS_AUDIT_REPORT.md` untracked).
- **`git diff --check`:** Exited `0` (clean whitespace).
- **`git diff platformio.ini`:** Empty (`platformio.ini` unmodified).
