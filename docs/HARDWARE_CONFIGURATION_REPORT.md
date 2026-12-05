# Hardware Configuration Report — MSCB System (Phases 1–5)

## 1. Gateway Hardware (`ESP32-S3-WROOM` / `esp32-s3-devkitc-1`)

### Supplied LoRa RA-02 Pin Mapping (`gateway/include/gateway_pins.h`)

| LoRa RA-02 | Supplied ESP32-S3 GPIO | SDK Validation Result |
|---|---:|---|
| `NSS / CS` | `GPIO 5` | Valid (`ADC1_CH4`) |
| `RST` | `GPIO 14` | Valid (`ADC2_CH3`) |
| `DIO0` | `GPIO 2` | Valid (`ADC1_CH1`) |
| `SCK` | `GPIO 18` | Valid (`ADC2_CH7`) |
| `MISO` | `GPIO 19` | **CONFLICT (Fatal when Native USB active)** — ESP32-S3 `USB D-` (`ARDUINO_USB_MODE=1`) |
| `MOSI` | `GPIO 23` | **CONFLICT (Fatal on all ESP32-S3)** — `BIT23` is excluded from `SOC_GPIO_VALID_GPIO_MASK` |
| `VCC` | `3.3V` | **3.3V ONLY** — never supply 5V |
| `GND` | `GND` | Common ground |

Supplied GPIO constants are preserved verbatim without silent remapping. `LoraRadio::begin()` runs `validateGatewayLoraPins()`, logs exact conflicts, skips invalid SPI init, and reports the conflict honestly in Telegram until an approved hardware pin reassignment is applied.

---

## 2. Pole Hardware (`ESP32 DevKit` / `esp32dev`)

### Configurable LoRa RA-02 Pins (`pole/include/pole_pins.h`)

| Signal | Configurable Macro | Default | Notes |
|---|---|---:|---|
| `NSS / CS` | `POLE_LORA_NSS` | `5` | Configurable via `-DPOLE_LORA_NSS=...` |
| `RST` | `POLE_LORA_RST` | `14` | Configurable via `-DPOLE_LORA_RST=...` |
| `DIO0` | `POLE_LORA_DIO0` | `2` | Configurable via `-DPOLE_LORA_DIO0=...` |
| `SCK` | `POLE_LORA_SCK` | `18` | Standard ESP32 VSPI SCK |
| `MISO` | `POLE_LORA_MISO` | `19` | Standard ESP32 VSPI MISO |
| `MOSI` | `POLE_LORA_MOSI` | `23` | Standard ESP32 VSPI MOSI |
| `VCC` | — | `3.3V` | Never connect 5V |

### Relay Output (`pole/include/pole_pins.h`, `pole/src/relay_driver.cpp`)

| Macro | Default | Notes |
|---|---|---|
| `POLE_RELAY_PIN` | `26` | Single configurable pin. **GPIO 26** is valid on ESP32 DevKit; **GPIO 28** is invalid (`BIT28` excluded from ESP32 `SOC_GPIO_VALID_OUTPUT_GPIO_MASK`) and rejected by `RelayDriver`. |
| `POLE_RELAY_POLARITY` | `MSCB_RELAY_POLARITY_UNCONFIRMED` (`0`) | Must be explicitly set to `1` (`ACTIVE_HIGH`) or `2` (`ACTIVE_LOW`) to match physical relay module before relay switching is permitted. |

### ZMPT101B AC Voltage Sensor (`pole/include/pole_pins.h`, `pole/src/zmpt_sensor.cpp`)

| Macro | Default | Notes |
|---|---|---|
| `POLE_ZMPT_ADC_PIN` | `34` | ESP32 ADC1 input-only GPIO (`32, 33, 34, 35, 36, 39` validated) |
| `POLE_ZMPT_CALIBRATION_VERIFIED` | `0` | Must be set to `1` after physical calibration; uncalibrated sensors report `UNCALIBRATED` instead of fake `230 V` |
| `POLE_ZMPT_SENSITIVITY` | `0.0f` | Calibrated `AC_Vrms / ADC_Vrms` multiplier |
| `POLE_ZMPT_VREF` | `3.3f` | ADC reference voltage |

---

## 3. Fixed LoRa Radio Parameters (`shared/include/lora_radio_config.h`)

Identical across Gateway and Pole firmware:
- Frequency: `433E6` (433 MHz)
- Spreading Factor: `SF7`
- Bandwidth: `125E3` (125 kHz)
- Coding Rate: `4/5`
- TX Power: `20 dBm`
- Sync Word: `0x12`
- Hardware CRC: Enabled

---

## 4. Dual-OTA Flash Partitions

- **Gateway (`default_8MB.csv`):** `nvs` (20 KB), `otadata` (8 KB), `app0/ota_0` (3.19 MB), `app1/ota_1` (3.19 MB), `spiffs/LittleFS` (1.5 MB).
- **Pole (`default.csv`):** `nvs` (20 KB), `otadata` (8 KB), `app0/ota_0` (1.25 MB), `app1/ota_1` (1.25 MB), `spiffs` (1.375 MB).
Both targets preserve `nvs` and `spiffs/LittleFS` across OTA updates and call `esp_ota_mark_app_valid_cancel_rollback()` after post-reboot verification.
