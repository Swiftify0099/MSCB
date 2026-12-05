# Phase 4 Verification Report — MSCB Smart Street Light Management System

## 1. Validation Matrix (Section 11 Scenarios)

| # | Scenario | Verification Type | Result | Observed Evidence |
|---|---|---|---|---|
| 1–2 | Valid ZMPT101B sampling & individual Pole mapping | **Automated Host Test (`test_phase4`)** | **PASSED** | Sine wave RMS calculation returned ~230.0 V; uncalibrated/disconnected/invalid ADC pins honestly reported `UNCALIBRATED`/`DISCONNECTED`/`INVALID_PIN` (never fabricated 230V) |
| 3–6 | Direct/Indirect telemetry, heartbeat generation, Parent-Child heartbeat forwarding | **Simulated Multi-Hop Mesh** | **PASSED** | `test_parent_child_heartbeat_forwarding_and_loss` verified `Child -> Parent -> Gateway` `HEARTBEAT` forwarding & `CHILD_STATUS (HEARTBEAT_LOST)` detection |
| 7–11 | Confirmed Offline, false Offline prevention during route recovery, single Offline & single Recovery alerts, accurate last-known voltage | **Automated Host Test (`test_phase4`)** | **PASSED** | `P1` timed out -> single Offline alert, live voltage cleared while `231.0 V` preserved as Last Known; `Child-1` rerouted to `Backup-1B` with **zero** false Offline alerts; `P1` recovery emitted single alert |
| 12–15 | Individual scheduling, schedule persistence, previous command persistence, power restart recovery | **Automated Host + Sim Mesh** | **PASSED** | `restorePersistedState()` restored `ON` relay state & overnight `18:30-06:00` schedule; stale `SEQ=4 <= 5` rejected after reboot; NVS persistence compiled in `pole/src/main.cpp` & `LittleFS` in `gateway/src/pole_registry_store.cpp` |
| 16–17 | Gateway-to-Pole time sync & no fake live monitoring data | **Simulated Mesh + Host Test** | **PASSED** | Invalid `timeValid=0` response rejected; valid epoch `>= 1700000000` accepted (`timeValid=true`) and triggered schedule evaluation; Telegram view separates `Live` vs `Last Known` voltage |

---

## 2. Firmware Compilation & Host Test Results

- **Native Host Unit & Simulated Mesh Tests (`pio test -e native`):** **17 / 17 PASSED** (`test_phase1` 5/5, `test_phase2` 4/4, `test_phase3` 4/4, `test_phase4` 4/4)
- **Pole Firmware (`pio run -e pole_esp32`):** **PASSED** — RAM `6.9%` (`22,492 / 327,680` B), Flash `25.5%` (`334,104 / 1,310,720` B)
- **Gateway Firmware (`pio run -e gateway_esp32s3`):** **PASSED** — RAM `15.1%` (`49,424 / 327,680` B), Flash `34.9%` (`1,166,653 / 3,342,336` B)
- **Physical Hardware Status:** **NOT RUN** (no ESP32-S3, ESP32 DevKit, or physical ZMPT101B AC hardware connected; ZMPT101B calibration `POLE_ZMPT_CALIBRATION_VERIFIED` and `POLE_ZMPT_SENSITIVITY` remain unverified defaults until calibrated against a physical bench multimeter).
