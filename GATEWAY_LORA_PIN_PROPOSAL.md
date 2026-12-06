# Gateway ESP32-S3 LoRa Pin-Mapping Proposal (For Owner Approval)

> **Status:** INVESTIGATION ONLY — **STOPPED FOR OWNER APPROVAL**  
> **Hardware Readiness:** **Gateway LoRa hardware is NOT ready.** `gateway/include/gateway_pins.h` and `gateway/src/lora_radio.cpp` have **not** been modified. No silent pin remapping was applied.

---

## 1. Selected Board & SDK Verification

Verified directly against the active PlatformIO environment (`[env:gateway_esp32s3]` in `platformio.ini`), board definition, variant header, and ESP-IDF v5.5.5 / Arduino-ESP32 3.3.12 SDK:

- **Board Definition:** `esp32-s3-devkitc-1.json` (`Espressif ESP32-S3-DevKitC-1-N8 (8 MB QD, No PSRAM)`)
- **MCU / Variant:** `esp32s3` (`variants/esp32s3/pins_arduino.h`)
- **Build Flags in Board JSON:** `-DARDUINO_ESP32S3_DEV`, `-DARDUINO_USB_MODE=1` (Native USB CDC / JTAG enabled on `GPIO 19` / `GPIO 20`)
- **Silicon GPIO Mask (`soc/esp32s3/include/soc/soc_caps.h`):**
  ```c
  // 0~48 valid except 22~25
  #define SOC_GPIO_VALID_GPIO_MASK (0x1FFFFFFFFFFFFULL & ~(0ULL | BIT22 | BIT23 | BIT24 | BIT25))
  ```
- **Variant Default Peripheral Pins (`variants/esp32s3/pins_arduino.h`):**
  - Default FSPI (`SPI`): `SS = 10`, `MOSI = 11`, `SCK = 12`, `MISO = 13`
  - Default UART0: `TX = 43`, `RX = 44`
  - Default I2C: `SDA = 8`, `SCL = 9`
  - Onboard RGB LED: `PIN_RGB_LED = 48`
- **Reserved / Restricted ESP32-S3 Ranges:**
  - **Unbonded / Non-Existent Silicon Pads:** `GPIO 22, 23, 24, 25`
  - **Native USB OTG / USB Serial-JTAG:** `GPIO 19` (`USB D-`), `GPIO 20` (`USB D+`)
  - **Internal SPI0/SPI1 Flash / PSRAM:** `GPIO 26–32` (always reserved); `GPIO 33–37` (reserved on Octal Flash/PSRAM modules such as `N8R8` / `N16R8`)
  - **Boot Strapping Pins:** `GPIO 0` (`BOOT`), `GPIO 3` (JTAG strapping), `GPIO 45` (`VDD_SPI`), `GPIO 46` (`LOG_MSG` / ROM boot mode)

---

## 2. Original Supplied Mapping Audit Record (Preserved Unchanged)

Defined in `gateway/include/gateway_pins.h` (`kSuppliedGatewayLoraPins`):

| LoRa RA-02 Signal | Supplied GPIO | ESP32-S3 SDK Check | Conflict Classification |
|---|---:|---|---|
| `NSS / CS` | `GPIO 5` | Valid (`ADC1_CH4`) | OK (No conflict) |
| `RST` | `GPIO 14` | Valid (`ADC2_CH3`) | OK (No conflict) |
| `DIO0` | `GPIO 2` | Valid (`ADC1_CH1`) | OK (No conflict) |
| `SCK` | `GPIO 18` | Valid (`ADC2_CH7`) | OK (No conflict) |
| `MISO` | `GPIO 19` | Native USB `D-` (`ARDUINO_USB_MODE=1`) | **FATAL CONFLICT** — breaks USB CDC/JTAG serial & flashing |
| `MOSI` | `GPIO 23` | `BIT23` excluded from `SOC_GPIO_VALID_GPIO_MASK` | **FATAL SILICON CONFLICT** — GPIO 23 does not exist on ESP32-S3 |
| `VCC` | `3.3V` | — | Must remain `3.3V` only (never `5V`) |
| `GND` | `GND` | — | Common ground |

Because of `GPIO 23` and `GPIO 19`, `LoraRadio::begin()` detects `LoraInitStatus::PIN_CONFLICT`, skips `SPI.begin()` / `LoRa.begin()`, and refuses Gateway LoRa initialization.

---

## 3. Proposed Gateway LoRa Wiring Table (Minimal-Wire-Change Recommendation)

Because ESP32-S3 SPI2 (`FSPI`) supports arbitrary valid GPIO matrix routing via `SPI.begin(sck, miso, mosi, nss)`, **Option A** keeps 4 of the 6 existing signal wires untouched and moves **only the 2 conflicting wires (`MISO` and `MOSI`)** onto standard ESP32-S3 FSPI pins (`GPIO 13` and `GPIO 11`).

### Option A (Recommended — Only 2 Physical Wires Change)

| LoRa RA-02 Signal | Original GPIO | Proposed GPIO | Physical Wire Action | Conflict Verification (Flash / PSRAM / USB / Strapping / Board) |
|---|---:|---:|---|---|
| `NSS / CS` | `GPIO 5` | **`GPIO 5`** | **Keep unchanged** | Valid GPIO; outside `26–37`, not USB `19/20`, not strapping `0/3/45/46`, unused by board |
| `RST` | `GPIO 14` | **`GPIO 14`** | **Keep unchanged** | Valid GPIO; outside `26–37`, not USB `19/20`, not strapping, unused by board |
| `DIO0` | `GPIO 2` | **`GPIO 2`** | **Keep unchanged** | Valid GPIO; outside `26–37`, not USB `19/20`, not strapping, unused by board |
| `SCK` | `GPIO 18` | **`GPIO 18`** | **Keep unchanged** | Valid GPIO; outside `26–37`, not USB `19/20`, not strapping, unused by board |
| `MISO` | `GPIO 19` | **`GPIO 13`** | **MOVE wire: GPIO 19 → GPIO 13** | Valid GPIO; standard `esp32s3` variant `MISO`; clear of Flash/PSRAM (`26–37`), USB (`19/20`), UART (`43/44`), RGB (`48`), and strapping (`0/3/45/46`) |
| `MOSI` | `GPIO 23` | **`GPIO 11`** | **MOVE wire: GPIO 23 → GPIO 11** | Valid GPIO; standard `esp32s3` variant `MOSI`; clear of Flash/PSRAM (`26–37`), USB (`19/20`), UART (`43/44`), RGB (`48`), and strapping (`0/3/45/46`) |
| `VCC` | `3.3V` | `3.3V` | Keep unchanged | 3.3V supply only |
| `GND` | `GND` | `GND` | Keep unchanged | Common ground |

### Option B (Alternative — Full Native ESP32-S3 FSPI Hardware IOMUX Alignment)

If the owner prefers using the ESP32-S3 hardware IOMUX FSPI pins (`NSS=10, MOSI=11, SCK=12, MISO=13`) for maximum SPI signal integrity / zero GPIO matrix delay, the required changes would be:
- `NSS`: `GPIO 5 → GPIO 10` (**wire change**)
- `SCK`: `GPIO 18 → GPIO 12` (**wire change**)
- `MISO`: `GPIO 19 → GPIO 13` (**wire change**)
- `MOSI`: `GPIO 23 → GPIO 11` (**wire change**)
- `RST`: `GPIO 14` (unchanged), `DIO0`: `GPIO 2` (unchanged)

*(Alternative spare valid non-strapping, non-USB, non-flash GPIOs if `GPIO 11`/`13` are physically obstructed on a carrier board: `GPIO 15`, `GPIO 16`, `GPIO 17`, `GPIO 4`, `GPIO 6`, `GPIO 7`.)*

---

## 4. Physical Wires Requiring Change (Option A)

To resolve the blocker under Option A once approved by the owner:
1. **Disconnect RA-02 `MISO` from ESP32-S3 `GPIO 19`** and reconnect it to **`GPIO 13`**.
2. **Disconnect RA-02 `MOSI` from ESP32-S3 `GPIO 23` (non-existent pin / label)** and reconnect it to **`GPIO 11`**.
3. Leave `NSS` (`GPIO 5`), `RST` (`GPIO 14`), `DIO0` (`GPIO 2`), `SCK` (`GPIO 18`), `VCC` (`3.3V`), and `GND` unchanged.
4. Only after physical rewiring and explicit owner approval, update `gateway/include/gateway_pins.h` (`kSuppliedGatewayLoraPins` or approved board mapping) and `gateway/src/lora_radio.cpp` status text.
