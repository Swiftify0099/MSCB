# Phase 3 Verification Report — MSCB Smart Street Light Management System

## 1. Security & Relay Hardware Audit

- **Authenticated Encryption:** Standard **AES-128-GCM** (`mbedtls/gcm.h` on ESP32 / ESP32-S3; NIST SP 800-38D verified reference in host tests).
  - 12-byte IV (`[nodeId32][bootEpoch32][txCounter32]`), 17-byte AAD (`msgType + originId + finalDestId`), 16-byte GCM authentication tag.
  - Pre-shared 128-bit key stored in NVS (`SET_MESH_KEY <32hex>`); never hardcoded in committed source.
- **Pole Relay Hardware Validation (`pole/include/pole_pins.h`, `pole/src/relay_driver.cpp`):**
  - **GPIO 26** is valid in ESP32 `SOC_GPIO_VALID_OUTPUT_GPIO_MASK`; **GPIO 28** is invalid (`BIT28` excluded from `SOC_GPIO_VALID_GPIO_MASK` on ESP32 DevKit) and rejected if configured.
  - Single configurable `POLE_RELAY_PIN` (default `26`); `POLE_RELAY_POLARITY` defaults to `MSCB_RELAY_POLARITY_UNCONFIRMED` so active-high vs active-low is never silently assumed and requires explicit confirmation (`1` or `2`).

---

## 2. Validation Matrix (Section 11 Scenarios)

| # | Scenario | Verification Type | Result | Observed Evidence |
|---|---|---|---|---|
| 1–3 | Dynamic Pole Directory, >= 3 Poles, Pagination | **Automated Host Test** | **PASSED** | `test_telegram_directory_and_nested_pole_control` verified Active-only Pole Names, excluded Deleted/Pending, paginated within Telegram limits |
| 4–7 | Direct/Indirect ON/OFF, Parent/Child, All Child ON/OFF | **Automated Host + Sim Mesh** | **PASSED** | `Pole-A` menu exposes `ao:`/`af:`, `bo:`/`bf:` (All Under Pole A), and clickable `Pole-C`/`Pole-E` buttons |
| 8 | All Registered Poles ON/OFF | **Automated Host + Code Audit** | **PASSED** | `cmd:all_on` / `cmd:all_off` creates individual per-Pole `CommandManager` records; `Command Status` reports each Pole separately |
| 9–10 | Mesh forwarding & target Pole identity verification | **Simulated Multi-Hop Mesh** | **PASSED** | `Gateway -> P1 -> P2` forwarded without P1 executing; `P2` verified `originId == GATEWAY && targetPoleId == P2` |
| 11 | Secure message validation (AES-128-GCM) | **NIST Vector + Tamper Test** | **PASSED** | NIST SP 800-38D Test Case 4 byte-for-byte match; wrong key and bit-flipped tag rejected (`securityRejectCount=1`) |
| 12 | Replay rejection | **Simulated Multi-Hop Mesh** | **PASSED** | Replayed/stale `SEQ=1` after `SEQ=2` rejected at `P2` (`staleSeqRejectCount=1`), relay unchanged |
| 13–14 | Latest-command supersession & new SEQ assignment | **Automated Host Test** | **PASSED** | Enqueueing `OFF` while `ON` pending marks `ON` `SUPERSEDED`, never pops/transmits `ON`, assigns `SEQ=2` to `OFF` |
| 15–17 | Actual destination ACK, no fake success on lost ACK, no execution of superseded cmd | **Simulated Multi-Hop Mesh** | **PASSED** | `P2` ACK travelled `P2 -> P1 -> Gateway` to confirm `CONFIRMED_OFF`; lost ACK transitioned to `TIMEOUT`, never `CONFIRMED_ON` |

---

## 3. Build & Test Results

- **Native Host Unit & Simulated Mesh Tests (`pio test -e native`):** **13 / 13 PASSED** (`test_phase1` 5/5, `test_phase2` 4/4, `test_phase3` 4/4)
- **Pole Firmware (`pio run -e pole_esp32`):** **PASSED** — RAM `6.8%` (`22,396 / 327,680` B), Flash `24.4%` (`319,580 / 1,310,720` B)
- **Gateway Firmware (`pio run -e gateway_esp32s3`):** **PASSED** — RAM `15.0%` (`49,208 / 327,680` B), Flash `33.5%` (`1,119,413 / 3,342,336` B)
- **Physical Hardware Status:** **NOT RUN** (no ESP32-S3 or ESP32 DevKit boards connected; physical lamp illumination feedback via ZMPT101B is scoped to Phase 4).
