# Gateway ESP32-S3 LoRa Pin-Mapping Proposal & Repair 06 Update

> **Firmware Status (Repair 06):** Authoritative source pin definitions in [`gateway/include/gateway_pins.h`](gateway/include/gateway_pins.h) (`kGatewayLoraPins`) and [`gateway/src/lora_radio.cpp`](gateway/src/lora_radio.cpp) have been updated to the ESP32-S3 FSPI-aligned mapping below (`NSS=10, RST=14, DIO0=2, SCK=12, MISO=13, MOSI=11`) with full GPIO validation preserved (not bypassed).  
> **Physical Wiring Status:** **OWNER PHYSICAL REWIRING & HARDWARE CONFIRMATION STILL REQUIRED.** Do **not** assume the currently connected Gateway RA-02 jumper wires already match this updated mapping.

---

## 1. Selected Board & SDK Verification

Verified directly against the active PlatformIO environment (`[env:gateway_esp32s3]` in `platformio.ini`), board definition, variant header, and ESP-IDF v5.5.5 / Arduino-ESP32 3.3.12 SDK:

- **Board Definition (Unchanged):** `esp32-s3-devkitc-1.json` (`Espressif ESP32-S3-DevKitC-1-N8 (8 MB QD, No PSRAM)`)
- **MCU / Variant:** `esp32s3` (`variants/esp32s3/pins_arduino.h`)
- **Active Build Flags in Board JSON:** `-DARDUINO_ESP32S3_DEV`, `-DARDUINO_USB_MODE=1` (Native USB CDC / JTAG enabled on `GPIO 19` / `GPIO 20`), `-DARDUINO_RUNNING_CORE=1`, `-DARDUINO_EVENT_RUNNING_CORE=1`
- **Silicon GPIO Mask (`soc/esp32s3/include/soc/soc_caps.h`):**
  ```c
  // 0~48 valid except 22~25
  #define SOC_GPIO_VALID_GPIO_MASK (0x1FFFFFFFFFFFFULL & ~(0ULL | BIT22 | BIT23 | BIT24 | BIT25))
  ```
- **Variant Default FSPI (`SPI`) IOMUX Pins (`variants/esp32s3/pins_arduino.h`):**
  - `SS = 10`, `MOSI = 11`, `SCK = 12`, `MISO = 13`
- **Other Variant / SoC Reserved Pins:**
  - **Unbonded / Non-Existent Silicon Pads:** `GPIO 22, 23, 24, 25`
  - **Native USB OTG / USB Serial-JTAG:** `GPIO 19` (`USB D-`), `GPIO 20` (`USB D+`)
  - **UART0 Console:** `GPIO 43` (`TX`), `GPIO 44` (`RX`)
  - **I2C Defaults:** `SDA = 8`, `SCL = 9`
  - **Onboard RGB LED:** `GPIO 48` (`PIN_RGB_LED` on DevKitC-1) / `GPIO 38` (on some DOIT revisions)
  - **Internal SPI0/SPI1 Flash / Octal PSRAM:** `GPIO 26–32` (always reserved); `GPIO 33–37` (reserved on Octal Flash/PSRAM modules such as `N8R8` / `N16R8`)
  - **Boot Strapping Pins:** `GPIO 0` (`BOOT`), `GPIO 3` (JTAG strapping), `GPIO 45` (`VDD_SPI`), `GPIO 46` (`LOG_MSG` / ROM boot mode)

---

## 2. Previous Mapping Audit Record (Deprecated — Rejected by Validator)

Previously defined in `gateway/include/gateway_pins.h` (`kSuppliedGatewayLoraPins`, retained solely for negative regression testing):

| LoRa RA-02 Signal | Previous GPIO | ESP32-S3 SDK Check | Conflict Classification |
|---|---:|---|---|
| `NSS / CS` | `GPIO 5` | Valid (`ADC1_CH4`) | Valid on silicon, not native FSPI IOMUX |
| `RST` | `GPIO 14` | Valid (`ADC2_CH3`) | Valid on silicon |
| `DIO0` | `GPIO 2` | Valid (`ADC1_CH1`, non-strapping on S3) | Valid on silicon |
| `SCK` | `GPIO 18` | Valid (`ADC2_CH7`) | Valid on silicon, not native FSPI IOMUX |
| `MISO` | `GPIO 19` | Native USB `D-` (`ARDUINO_USB_MODE=1`) | **FATAL CONFLICT** — collides with native USB `D-` |
| `MOSI` | `GPIO 23` | `BIT23` excluded from `SOC_GPIO_VALID_GPIO_MASK` | **FATAL SILICON CONFLICT** — `GPIO 23` does not exist on ESP32-S3 |
| `VCC` | `3.3V` | — | Must remain `3.3V` only (never `5V`) |
| `GND` | `GND` | — | Common ground |

Because of `GPIO 23` and `GPIO 19`, `LoraRadio::begin()` previously returned `LoraInitStatus::PIN_CONFLICT`, skipping `SPI.begin()` / `LoRa.begin()` and preventing Gateway Beacon TX and Pole discovery RX.

---

## 3. New Authoritative Gateway LoRa Mapping (FSPI-Aligned)

Adopted in `gateway/include/gateway_pins.h` (`kGatewayLoraPins`) and `gateway/src/lora_radio.cpp`:

| SX1278 RA-02 Signal | Previous GPIO | New Gateway ESP32-S3 GPIO | Physical Wire Action Required | Silicon & Board Verification |
|---|---:|---:|---|---|
| `NSS / CS` | `GPIO 5` | **`GPIO 10`** | **MOVE wire: GPIO 5 → GPIO 10** | Valid GPIO; native `esp32s3` FSPI `SS`; outside `22–25` & `26–37`; not USB/UART/strapping |
| `RESET` | `GPIO 14` | **`GPIO 14`** | **Keep on GPIO 14** | Valid GPIO; outside `22–25` & `26–37`; not USB/UART/strapping |
| `DIO0` | `GPIO 2` | **`GPIO 2`** | **Keep on GPIO 2** | Valid GPIO (`ADC1_CH1`); **non-strapping on ESP32-S3**; outside `22–25` & `26–37`; not USB/UART |
| `SCK` | `GPIO 18` | **`GPIO 12`** | **MOVE wire: GPIO 18 → GPIO 12** | Valid GPIO; native `esp32s3` FSPI `SCK`; outside `22–25` & `26–37`; not USB/UART/strapping |
| `MISO` | `GPIO 19` | **`GPIO 13`** | **MOVE wire: GPIO 19 → GPIO 13** | Valid GPIO; native `esp32s3` FSPI `MISO`; outside `22–25` & `26–37`; clears USB `D-` (`GPIO 19`) |
| `MOSI` | `GPIO 23` | **`GPIO 11`** | **MOVE wire: GPIO 23 → GPIO 11** | Valid GPIO; native `esp32s3` FSPI `MOSI`; outside `22–25` & `26–37`; replaces non-existent `GPIO 23` |
| `VCC` | `3.3V` | **`3.3V`** | Keep on `3.3V` only | Never connect `5V` (SX1278 max `3.7V`); add `10 uF + 100 nF` decoupling near RA-02 |
| `GND` | `GND` | **`Common GND`** | Keep common ground | Common ground between ESP32-S3 and RA-02 |

---

## 4. Board Verification Findings

1. **ESP32-S3 Silicon Support:** `GPIO 2, 10, 11, 12, 13, 14` are all present in `SOC_GPIO_VALID_GPIO_MASK` and `SOC_GPIO_VALID_OUTPUT_GPIO_MASK` (`soc/esp32s3/include/soc/soc_caps.h`).
2. **FSPI Hardware Alignment:** `GPIO 10 (SS)`, `GPIO 11 (MOSI)`, `GPIO 12 (SCK)`, and `GPIO 13 (MISO)` match `variants/esp32s3/pins_arduino.h` default FSPI IOMUX pins.
3. **Internal Flash & Octal PSRAM Safety:** None of `GPIO 2, 10, 11, 12, 13, 14` fall within `GPIO 26–32` (internal SPI0/SPI1 Flash) or `GPIO 33–37` (Octal PSRAM on `N8R8`/`N16R8`).
4. **Native USB & Console Clearance:** Does not touch `GPIO 19` (`USB D-`), `GPIO 20` (`USB D+`), `GPIO 43` (`UART0 TX`), `GPIO 44` (`UART0 RX`), `GPIO 48`/`38` (RGB LED), or strapping pins `GPIO 0, 3, 45, 46`.
5. **GPIO 2 Usability for DIO0:** On ESP32-S3, `GPIO 2` is not a boot strapping pin (unlike classic ESP32), and MSCB `LoraRadio` uses SPI polling (`LoRa.parsePacket()`) with `LoRa.setPins(10, 14, 2)`.
6. **Board Configuration Preserved:** `platformio.ini` (`board = esp32-s3-devkitc-1`, `ARDUINO_USB_MODE=1`, `default_8MB.csv`, `qio_qspi`) was **not** silently modified.

---

## 5. Exact Physical Wire-to-GPIO Changes Required Before Power-On

1. Disconnect RA-02 `NSS/CS` from `GPIO 5` → reconnect to **`GPIO 10`**.
2. Disconnect RA-02 `SCK` from `GPIO 18` → reconnect to **`GPIO 12`**.
3. Disconnect RA-02 `MISO` from `GPIO 19` → reconnect to **`GPIO 13`**.
4. Disconnect RA-02 `MOSI` from `GPIO 23` → reconnect to **`GPIO 11`**.
5. Keep RA-02 `RESET` on **`GPIO 14`**, `DIO0` on **`GPIO 2`**, `VCC` on **`3.3V`**, and `GND` on **Common `GND`**.

---

## 6. Remaining Owner Hardware Confirmations Required

Before powering or flashing the Gateway board:
- **DOIT Dual Type-C Header Exposure (`HW-03`):** Physically inspect the DOIT Dual Type-C ESP32-S3 silkscreen/schematic to confirm headers expose `GPIO 2, 10, 11, 12, 13, 14` and that no onboard LED or pull resistor loads `GPIO 2` (or `10–14`).
- **Physical Rewiring Confirmation:** Confirm the 4 jumper wires above (`NSS->10`, `SCK->12`, `MISO->13`, `MOSI->11`) have been physically moved before testing.
- **Board / Memory Profile (`HW-01`):** Confirm module shield marking (`N16R8` vs `N8`) and whether to remain on `8MB` no-PSRAM compatibility mode or separately approve `qio_opi` + `16MB` partition update.
- **RF / Power Safety (`HW-08`, `HW-09`):** Confirm 433 MHz 50-ohm antenna is securely connected to RA-02 before any TX, RA-02 is wired to `3.3V` only, and the 3.3V rail / USB power source can sustain Wi-Fi + LoRa TX peaks (`~475 mA`).
