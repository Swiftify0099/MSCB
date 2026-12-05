# Phase 1 Verification Report — MSCB Smart Street Light Management System

## 1. Verification Summary by Test Type

| # | Phase 1 Requirement | Verification Method | Result | Notes |
|---|---|---|---|---|
| 1 | Gateway firmware compiles for ESP32-S3 (`esp32-s3-devkitc-1`) | **Build Compilation (`pio run -e gateway_esp32s3`)** | **PASSED** | `firmware.elf` & `firmware.bin` built (`RAM 14.6%`, `Flash 30.5%`, `ArduinoJson 6.21.6`, `LoRa 0.8.0`, `UniversalTelegramBot 1.3.0`) |
| 2 | Supplied LoRa configuration & pin validation | **Automated Host Test + SDK Audit** | **PASSED (Conflict Reported)** | Fixed RF params verified (`433E6/SF7/125E3/4-5/20dBm/0x12`). `validateGatewayLoraPins` detects `GPIO 23` invalid on ESP32-S3 & `GPIO 19` USB D- conflict without silent remapping |
| 3 | Gateway Wi-Fi connection & reconnect handling | **Compilation + Code Audit** *(Physical Wi-Fi not run)* | **NOT TESTED ON HARDWARE** | Non-blocking `WifiManager` state machine compiled for ESP32-S3; requires physical ESP32-S3 + AP |
| 4 | Telegram Bot polling & command/callback handling | **Automated Host Test (`TelegramRouter`) + ESP32-S3 Build** | **PASSED (Logic) / HARDWARE PENDING** | Auth guard, menu callbacks, `/set_ssid`, `/set_pass`, `/set_wifi`, secret redaction verified in host tests; live TLS `api.telegram.org` requires hardware |
| 5 | Gateway Online notification only after verified connectivity (no duplicates) | **Automated Host Test (`OnlineNotificationTracker`)** | **PASSED (Logic) / HARDWARE PENDING** | Verified requires `wifiConnected && telegramVerified && sessionId > 0`, blocks duplicates within session, re-arms on new session |
| 6 | Wi-Fi SSID & Password change through Telegram | **Automated Host Test + Code Audit** | **PASSED (Logic) / HARDWARE PENDING** | Interactive + direct commands, validation, NVS save, fallback on failed connect, and non-echo of passwords verified |
| 7 | Updated Wi-Fi credentials survive reboot | **Code Audit (`Preferences` NVS)** *(Physical reboot not run)* | **NOT TESTED ON HARDWARE** | `ConfigStore` persists to ESP32 NVS namespace `mscb_gw_cfg`; requires physical flash + reboot test |
| 8 | Telegram button limits & reusable pagination | **Automated Host Test (`TelegramPaginator`)** | **PASSED** | Verified against Telegram Bot API docs (`callback_data` 1–64 bytes, text <= 4096 chars, <= 100 buttons/msg, <= 8/row); 250-item pagination & Prev/Next tested |
| 9 | Telegram polling (~800 ms) does not block Gateway execution | **Architecture Audit + ESP32-S3 Build** | **PASSED (Design/Build) / HARDWARE TIMING PENDING** | Telegram HTTPS runs on Core 0 FreeRTOS task (`longPoll=0`, `setTimeout=3s`, `800 ms` poll); Core 1 `loop()` executes zero TLS calls |

---

## 2. Verified Telegram Bot API Limits

Checked against `core.telegram.org/bots/api` and enforced in `shared/include/telegram_limits.h` and `shared/src/telegram_paginator.cpp`:
- `InlineKeyboardButton.callback_data`: `1–64` UTF-8 bytes (`BUTTON_DATA_INVALID` if exceeded)
- Message text (`sendMessage` / `editMessageText`): max `4096` UTF-8 characters (auto-chunked by `TelegramPaginator::splitMessageText`)
- Inline keyboard button count: practical API limit `<= 100` buttons per message (`REPLY_MARKUP_TOO_LONG` if exceeded); `TelegramPaginator` dynamically clamps `pageSize` so `items + footer <= 100`
- Buttons per row: `<= 8`

---

## 3. Hardware Blockers / Pending Physical Bench Checks

1. **No ESP32-S3 board connected** to the host during Phase 1 validation (`pio device list`).
2. **Supplied LoRa MOSI (`GPIO 23`) and MISO (`GPIO 19`) hardware conflict on ESP32-S3-WROOM** must be resolved with an explicitly approved pin remapping before live RA-02 SPI/RF testing can succeed on physical ESP32-S3 hardware.
3. Live end-to-end Wi-Fi + `api.telegram.org` TLS + NVS reboot persistence tests require flashing `gateway_esp32s3` onto physical ESP32-S3 hardware and provisioning Wi-Fi / Bot Token / Admin Chat ID via USB Serial.
