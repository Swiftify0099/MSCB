# Phase 2 Verification Report — MSCB Smart Street Light Management System

## 1. Verification Matrix (Section 11 Scenarios)

| # | Scenario | Verification Type | Result | Observed Evidence |
|---|---|---|---|---|
| 1 | One direct Pole | **Simulated Mesh + Host Test** | **PASSED** | `test_registration_duplicate_protection_delete_redetect_and_restore` & multi-hop sim verified 1-hop discovery & activation |
| 2 | Multiple direct Poles | **Simulated Mesh + Host Test** | **PASSED** | `test_multihop_mesh_3_levels_bidirectional_and_route_recovery` attached `P1` & `P1B` directly to Gateway (`children=2`) |
| 3 | One indirect Pole | **Simulated Mesh + Host Test** | **PASSED** | `P2` attached via `P1` (`hopCount=2`) in `test_multihop_mesh_3_levels_bidirectional_and_route_recovery` |
| 4 | Multiple levels of indirect Poles | **Simulated Mesh + Host Test** | **PASSED** | 3-hop chain `Gateway <-> P1 <-> P2 <-> P3` (`hopCount=3`) verified end-to-end |
| 5 | Parent/Child relationship maintenance | **Automated Host Test** | **PASSED** | `getChildrenOf()`, `computeRouteTo()`, and `wouldCreateCycle()` verified |
| 6 | Link-quality-based Parent selection | **Automated Host Test** | **PASSED** | `test_link_quality_parent_selection_and_hysteresis` verified clean-SNR/reliable Pole B beats higher-RSSI/poor-SNR Pole A and resists single-beacon flapping |
| 7 | Parent failure and route recovery | **Simulated Mesh + Host Test** | **PASSED** | Disabling `P1<->P2` link + 3 TX failures triggered failover to backup `P1B`, updated Gateway registry, and kept 3-hop `P3` ping working |
| 8 | Automatic discovery | **Simulated Mesh + Host Test** | **PASSED** | Unregistered Poles automatically transition into `PENDING` registry entries |
| 9 | Pending registration | **Automated Host Test** | **PASSED** | `TelegramRouter` interactive flow (`pv:` -> `pr:` -> Name -> Location -> Parent -> `pc:`) verified |
| 10 | Administrator approval | **Automated Host Test** | **PASSED** | Pole transitions `PENDING -> ACTIVE` only after explicit `pc:<id>` confirmation |
| 11 | Duplicate registration prevention | **Automated Host Test** | **PASSED** | Second `registerPendingPole` on Active ID rejected; repeated discovery never creates a second record |
| 12 | Pole deletion | **Automated Host Test** | **PASSED** | `deletePole` removes from `ACTIVE`, moves to `DELETED`, preserves identity & metadata |
| 13 | Deleted Pole re-detection | **Automated Host Test** | **PASSED** | `onDiscoveryReport` on Deleted ID returns `REDETECTED_DELETED`, keeps state `DELETED`, sets `redetectedAfterDelete=true` |
| 14 | Explicit restoration | **Automated Host Test** | **PASSED** | `restoreDeletedPole` reactivates existing record without duplication |
| 15 | Bidirectional forwarding + dedup/TTL | **Simulated Mesh + Host Test** | **PASSED** | Downstream `MESH_PING` + upstream `MESH_PONG` confirmed `P3` answered (`pongSentCount=1`), intermediates forwarded (`>=2`), duplicates & max-hop loops dropped |

---

## 2. Firmware Compilation & Host Test Results

- **Native Host Unit & Simulated Mesh Tests (`pio test -e native`):** **9 / 9 PASSED**
  - `test_phase1` (`5/5` passed)
  - `test_phase2` (`4/4` passed)
- **Pole Firmware Build (`pio run -e pole_esp32`):** **PASSED**
  - Target: `esp32dev` (Arduino ESP32 `3.3.12`, `LoRa @ 0.8.0`, `Preferences`, `SPI`)
  - Footprint: RAM `6.8%` (`22,356 / 327,680` bytes), Flash `22.3%` (`291,960 / 1,310,720` bytes)
- **Gateway Firmware Build (`pio run -e gateway_esp32s3`):** **PASSED**
  - Target: `esp32-s3-devkitc-1` (`ArduinoJson @ 6.21.6`, `LoRa @ 0.8.0`, `UniversalTelegramBot @ 1.3.0`, `LittleFS`, `Preferences`, `WiFi`, `NetworkClientSecure`, `SPI`)
  - Footprint: RAM `15.0%` (`49,072 / 327,680` bytes), Flash `32.9%` (`1,099,313 / 3,342,336` bytes)

---

## 3. Physical Hardware Boundary

- **Physical RF / Hardware Tests:** **NOT RUN** (no ESP32-S3 Gateway or ESP32 DevKit Pole boards connected to the host).
- Phase 1's ESP32-S3 GPIO conflict (`MOSI = GPIO 23` invalid on ESP32-S3, `MISO = GPIO 19` shared with USB D-) remains preserved and safely guarded until you approve hardware pin remapping on the Gateway side.
