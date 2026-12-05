# Final Integrated Verification Report — MSCB Smart Street Light Management System

**Firmware Versions Built:** `gateway_esp32s3` (`5.0.0-phase5`), `pole_esp32` (`5.0.0-phase5`)  
**Workspace:** `c:\Users\panka\OneDrive\Desktop\MSCB`

---

## 1. Integrated Build & Automated Test Summary

| Check | Command | Result | Observed Footprint / Counts |
|---|---|---|---|
| **All Automated Host & Simulated Mesh Suites** | `pio test -e native` | **PASSED (`21 / 21`)** | `test_phase1` (5/5), `test_phase2` (4/4), `test_phase3` (4/4), `test_phase4` (4/4), `test_phase5` (4/4) |
| **Gateway Firmware Build** | `pio run -e gateway_esp32s3` | **PASSED** | RAM `15.2%` (`49,936 / 327,680` B), Flash `36.5%` (`1,221,585 / 3,342,336` B) |
| **Pole Firmware Build** | `pio run -e pole_esp32` | **PASSED** | RAM `7.0%` (`22,820 / 327,680` B), Flash `26.2%` (`343,752 / 1,310,720` B) |
| **Physical Hardware Execution** | `pio device list` | **NOT RUN** | No ESP32-S3 or ESP32 DevKit boards connected to host |

---

## 2. 23-Scenario Integrated Validation Matrix

Every scenario is explicitly categorized by what was actually executed (**Automated Software Test**, **Simulated Communication Test**, or **Physical Hardware Test**). No physical hardware test is claimed as passed.

| # | Scenario | Automated Software Test | Simulated Communication Test | Physical Hardware Test | Observed Evidence |
|---:|---|---|---|---|---|
| 1 | Gateway startup and Telegram connection | `test_phase1` (`TelegramRouter` + `OnlineNotificationTracker`) | `TelegramService` Core 0 architecture compiled | **NOT RUN** | Requires `wifiConnected && getMe()`; prevents duplicate Online notices per session |
| 2 | Multiple direct Poles | `test_phase2` (`PoleRegistry`) | `test_phase2` multi-hop sim (`P1`, `P1B`) | **NOT RUN** | Both `P1` & `P1B` attached to Gateway (`hopCount=1`, `children=2`) |
| 3 | Multi-level indirect Poles | `test_phase2` (`computeRouteTo`) | `test_phase2` 3-hop sim (`GW->P1->P2->P3`) | **NOT RUN** | Verified `P2` (`hop=2`) & `P3` (`hop=3`) bidirectional `MESH_PING`/`MESH_PONG` |
| 4 | Dynamic registration | `test_phase2` (`TelegramRouter` flow) | `test_phase2` discovery -> `PENDING` -> `ACTIVE` | **NOT RUN** | Interactive Name -> Location -> Parent -> Approve flow verified |
| 5 | Duplicate device detection | `test_phase2` (`PoleRegistry`) | `test_phase2` repeated discovery reports | **NOT RUN** | Single record per hardware ID; second Active registration blocked |
| 6 | Deleted Pole re-detection | `test_phase2` (`deletePole`, `restoreDeletedPole`) | `test_phase2` `REDETECTED_DELETED` | **NOT RUN** | Remains `DELETED` on re-detection; explicit Restore reactivates without duplicate |
| 7 | Direct and Indirect ON/OFF control | `test_phase3` (`CommandManager`, `RelayDriver`) | `test_phase3` `GW->P1->P2` AES-GCM command | **NOT RUN** | `P1` forwards only; `P2` decrypts, toggles relay, returns encrypted ACK |
| 8 | Parent and Child group control | `test_phase3` (`test_telegram_directory_and_nested_pole_control`) | `CommandManager` branch dispatch | **NOT RUN** | Pole A menu exposes A ON/OFF, descendants (`Pole-C`, `Pole-E`), & `All Under Pole-A` |
| 9 | All Pole control | `test_phase3` (`CommandManager::enqueueTargets`) | `test_phase3` `ALL` batch (`P1` ACK, `P2` timeout) | **NOT RUN** | Individual per-Pole status tracked; parent ACK never confirms children |
| 10 | Latest command supersession | `test_phase3` (`CommandManager`) | `test_phase3` ON superseded by OFF (`SEQ=2`) | **NOT RUN** | Superseded `SEQ=1` never popped for TX; stale `SEQ=1` rejected at Pole |
| 11 | Real destination ACK | `test_phase3` (`onAckReceived`) | `test_phase3` `P2->P1->GW` encrypted ACK | **NOT RUN** | Lost ACK produces `TIMEOUT`; never fabricates `CONFIRMED_ON` |
| 12 | Invalid and replayed message rejection | `test_phase3` (NIST SP 800-38D TC4 + tamper) | `test_phase3` wrong key + replay `SEQ=1` | **NOT RUN** | Bit-flipped tag, wrong key, and `seq <= lastExecutedSeq` rejected |
| 13 | Parent failure and route recovery | `test_phase2` (`NeighborTable` failover) | `test_phase2` `P1<->P2` cut -> backup `P1B` | **NOT RUN** | `P2` fails over to `P1B`, updates Gateway registry, `P3` stays reachable |
| 14 | Child heartbeat loss | `test_phase4` (`OfflineMonitor`) | `test_phase4` (`test_parent_child_heartbeat_forwarding_and_loss`) | **NOT RUN** | Parent detects silent child and sends `CHILD_STATUS(HEARTBEAT_LOST)` |
| 15 | Child recovery | `test_phase4` (`OfflineMonitor`) | `test_phase4` (`onPoleCommunication` + grace) | **NOT RUN** | Route-recovery grace prevents false Offline during `P1` outage; single Recovery alert |
| 16 | Voltage data forwarding | `test_phase4` (`ZmptVoltageSensor`) | `test_phase4` `HEARTBEAT` & Telegram display | **NOT RUN** | Valid RMS sine wave ~230V; uncalibrated/disconnected never fabricate 230V |
| 17 | Individual scheduling | `test_phase4` (`PoleScheduler`) | `test_phase4` overnight `18:30-06:00` | **NOT RUN** | Per-Pole schedules validated & executed independently |
| 18 | Power restart recovery | `test_phase4` (`restorePersistedState`) | `test_phase4` post-reboot SEQ & state check | **NOT RUN** | Restores desired ON/OFF & schedule; rejects stale SEQ; NVS compiled for ESP32 |
| 19 | Time synchronization | `test_phase4` (`GatewayMesh` + `PoleMeshNode`) | `test_phase4` `TIME_SYNC_REQ`/`RESP` | **NOT RUN** | Rejects `timeValid=0`; accepts valid epoch `>= 1700000000` |
| 20 | Gateway OTA | `test_phase5` (ESP32-S3 header + SHA-256 + Telegram URL auth) | `GatewayOtaManager` ESP32-S3 `Update` flow compiled | **NOT RUN** | Rejects non-ESP32-S3 binaries; confirms only post-reboot (`gwOtaPendingVerify`) |
| 21 | Individual Pole OTA | `test_phase5` (`OtaCampaignManager`, `PoleOtaReceiver`) | `test_phase5` chunked transfer + SHA-256 | **NOT RUN** | Corrupted SHA-256 aborted; target ID verified |
| 22 | All Pole OTA | `test_phase5` (`OtaCampaignManager`, Telegram confirm) | `test_phase5` Direct + Indirect + Unreachable | **NOT RUN** | Tracks each Pole separately; marks unreachable Pole `UNREACHABLE` |
| 23 | Indirect Pole OTA | `test_phase5` (`OtaChunkTracker`) | `test_phase5` 3-hop `GW->P1->P2->P3` + drop chunk #3 | **NOT RUN** | Intermediates forward only; `P3` recovers chunk #3, verifies SHA-256, reboots, confirms |

---

## 3. Remaining Blockers & Hardware-Dependent Items

1. **Gateway ESP32-S3 LoRa Pin Conflict (`MOSI = GPIO 23`, `MISO = GPIO 19`):**
   - Preserved verbatim in `gateway/include/gateway_pins.h` without silent remapping.
   - `GPIO 23` does not exist in ESP32-S3 silicon (`SOC_GPIO_VALID_GPIO_MASK`), and `GPIO 19` conflicts with native USB D-.
   - **Action required before physical RF test:** Approve rewiring `MOSI` and `MISO` to valid ESP32-S3 FSPI pins (e.g. `MOSI=11, MISO=13, SCK=12, NSS=10` or keeping `NSS=5, RST=14, DIO0=2, SCK=18` with valid `MISO`/`MOSI` GPIOs).
2. **Pole Hardware Configuration Before Bench Flashing:**
   - Verify Pole LoRa RA-02 wiring (`POLE_LORA_*` in `pole/include/pole_pins.h`).
   - Confirm Pole Relay module polarity and set `-DPOLE_RELAY_POLARITY=1` (`ACTIVE_HIGH`) or `2` (`ACTIVE_LOW`); default `0` (`UNCONFIRMED`) safely blocks unconfirmed switching.
   - Calibrate ZMPT101B against a physical AC voltmeter/multimeter and set `-DPOLE_ZMPT_CALIBRATION_VERIFIED=1 -DPOLE_ZMPT_SENSITIVITY=<value>`.
3. **Physical Bench Tests Pending Hardware Connection:**
   - Flashing `gateway_esp32s3` and `pole_esp32` to physical boards, provisioning Wi-Fi / Telegram Token / Admin Chat ID / 128-bit Mesh AES Key, and executing live over-the-air multi-hop mesh, ZMPT101B, relay switching, NTP sync, and OTA reboot tests.
