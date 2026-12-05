# MSCB Smart Street Light Management System (Phases 1–5)

Complete 5-phase implementation of the **MSCB Smart Street Light Management System** built from scratch on Arduino C++ / ESP32 (`PlatformIO`).

---

## Complete Project Structure

```text
MSCB/
├── platformio.ini                               # Envs: gateway_esp32s3, pole_esp32, native
├── .gitignore                                   # Excludes .pio/ and secrets.h
├── README.md                                    # System overview, dependencies, build & provisioning
├── docs/
│   ├── HARDWARE_CONFIGURATION_REPORT.md         # Gateway ESP32-S3 & Pole ESP32 pin/sensor/relay audit
│   ├── MESH_TOPOLOGY_AND_REGISTRATION.md        # Multi-hop LoRa mesh, link quality, & registry lifecycle
│   ├── TELEGRAM_AND_OTA_GUIDE.md                # Telegram menus, control, security, & OTA workflow
│   ├── PHASE1_VERIFICATION_REPORT.md
│   ├── PHASE2_VERIFICATION_REPORT.md
│   ├── PHASE3_VERIFICATION_REPORT.md
│   ├── PHASE4_VERIFICATION_REPORT.md
│   └── FINAL_INTEGRATED_VERIFICATION_REPORT.md  # Complete 23-scenario verification & blockers
├── shared/
│   ├── include/
│   │   ├── command_manager.h                    # Command IDs, SEQ supersession, ACK tracking
│   │   ├── link_quality.h                       # RSSI/SNR/EMA scorer, hysteresis, backup parent
│   │   ├── lora_radio_config.h                  # Fixed 433E6/SF7/125E3/4-5/20dBm/0x12 RF config
│   │   ├── mesh_protocol.h                      # Wire framing, CRC16, RouteEnvelope, deduplicator
│   │   ├── offline_monitor.h                    # Heartbeat timeout, route-recovery grace, single alerts
│   │   ├── ota_protocol.h                       # Chunked OTA protocol, SHA-256, ESP header validator
│   │   ├── pole_registry.h                      # Pending/Active/Deleted registry, cycle-free tree
│   │   ├── pole_scheduler.h                     # Independent ON/OFF scheduling & epoch conversion
│   │   ├── secure_mesh.h                        # AES-128-GCM AEAD (mbedTLS on ESP32, NIST ref on host)
│   │   ├── telegram_limits.h                    # Verified Telegram Bot API limits
│   │   └── telegram_paginator.h                 # Reusable <=100-button / <=64B-callback paginator
│   └── src/
│       ├── command_manager.cpp
│       ├── link_quality.cpp
│       ├── mesh_protocol.cpp
│       ├── offline_monitor.cpp
│       ├── ota_protocol.cpp
│       ├── pole_registry.cpp
│       ├── pole_scheduler.cpp
│       ├── secure_mesh.cpp
│       └── telegram_paginator.cpp
├── gateway/
│   ├── include/
│   │   ├── app_config.h                         # Timing, NVS, & validation bounds
│   │   ├── config_store.h                       # Persistent NVS credentials, mesh key, TZ, OTA URLs
│   │   ├── gateway_app.h                        # Core 1 non-blocking coordinator
│   │   ├── gateway_mesh.h                       # Beacons, discovery, encrypted cmds, heartbeat, OTA
│   │   ├── gateway_ota.h                        # ESP32-S3 self-OTA & LittleFS Pole firmware stager
│   │   ├── gateway_pins.h                       # Supplied Gateway LoRa pins & ESP32-S3 validator
│   │   ├── lora_radio.h                         # SX1278/RA-02 radio wrapper
│   │   ├── pole_registry_store.h                # Mutex-protected LittleFS Pole registry persistence
│   │   ├── secrets.h.example                    # Optional build-time bootstrap template
│   │   ├── telegram_router.h                    # Auth, menus, Wi-Fi, registration, control, sched, OTA
│   │   ├── telegram_service.h                   # Core 0 FreeRTOS Telegram HTTPS task (~800ms poll)
│   │   └── wifi_manager.h                       # Non-blocking Wi-Fi, SNTP, & credential update
│   └── src/ ...
├── pole/
│   ├── include/
│   │   ├── pole_mesh_node.h                     # Self-forming mesh, forwarding, crypto, HB, OTA, recovery
│   │   ├── pole_ota_receiver.h                  # Sequential chunk flash writer, missing-chunk req, SHA-256
│   │   ├── pole_pins.h                          # Configurable LoRa, Relay, & ZMPT101B pin/cal macros
│   │   ├── relay_driver.h                       # Single-pin relay driver with ESP32 GPIO/polarity guard
│   │   └── zmpt_sensor.h                        # Calibrated AC RMS ZMPT101B sampler
│   └── src/ ...
└── test/
    ├── test_phase1/test_phase1.cpp
    ├── test_phase2/test_phase2.cpp
    ├── test_phase3/test_phase3.cpp
    ├── test_phase4/test_phase4.cpp
    └── test_phase5/test_phase5.cpp
```

---

## Required Libraries & Dependencies

- **Gateway (`gateway_esp32s3` — `esp32-s3-devkitc-1`, Arduino Core `3.3.12`):**
  - `bblanchon/ArduinoJson @ ^6.21.5` (resolved `6.21.6`)
  - `sandeepmistry/LoRa @ ^0.8.0` (resolved `0.8.0`)
  - `witnessmenow/UniversalTelegramBot @ ^1.3.0` (resolved `1.3.0`)
  - Built-in ESP32 libraries: `WiFi`, `Networking`, `NetworkClientSecure`, `HTTPClient`, `Update`, `LittleFS`, `Preferences`, `SPI`, `mbedTLS` (`gcm.h`)
- **Pole (`pole_esp32` — `esp32dev`, Arduino Core `3.3.12`):**
  - `sandeepmistry/LoRa @ ^0.8.0`
  - Built-in ESP32 libraries: `Preferences`, `SPI`, `Update`, `esp_ota_ops`, `mbedTLS` (`gcm.h`)
- **Native Host Unit Tests (`native`):**
  - `throwtheswitch/Unity @ ^2.6.1`

---

## Build, Test, & Provisioning Instructions

```powershell
# 1. Run all automated software & simulated mesh tests (Phases 1-5)
pio test -e native

# 2. Build ESP32-S3 Gateway firmware
pio run -e gateway_esp32s3

# 3. Build ESP32 DevKit Pole firmware (configure relay polarity & ZMPT101B calibration for physical hardware)
pio run -e pole_esp32
```

### USB Serial Provisioning (`115200` baud)

**Gateway:**
```text
SET_WIFI <ssid>|<password>
SET_TOKEN <telegram_bot_token>
SET_ADMIN <numeric_admin_chat_id>
SET_MESH_KEY <32_hex_aes128_key>
SET_TZ <offset_seconds>
SET_GW_OTA_URL <http_or_https_url>
SET_POLE_OTA_URL <http_or_https_url>
SET_GWID <gateway_id>
SHOW_CONFIG
```

**Pole:**
```text
SET_MESH_KEY <32_hex_aes128_key>
SHOW_CONFIG
```
