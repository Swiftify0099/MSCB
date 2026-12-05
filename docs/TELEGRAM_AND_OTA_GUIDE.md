# Telegram Menu, Control, & OTA Documentation

## 1. Main Menu (`/start`, `/menu`)

All keyboards are built through `TelegramPaginator` (`shared/src/telegram_paginator.cpp`) enforcing verified Telegram Bot API constraints (`callback_data` 1–64 bytes, text <= 4096 chars, <= 100 inline buttons/message, <= 8 buttons/row). Only the configured `authorizedAdminChatId` may execute commands.

Main Menu buttons:
- **Pole Directory (`N`)** (`cmd:poles:0`) — Paginated Active Registered Poles showing registered **Pole Name** and confirmed relay state (`[ON]`, `[OFF]`, `[Unconfirmed]`). Deleted/Pending Poles never appear here.
- **All Poles ON** (`cmd:all_on`) / **All Poles OFF** (`cmd:all_off`) — Dispatches encrypted commands across every Active Direct & Indirect Pole with per-Pole ACK tracking.
- **Command Status** (`cmd:cmds:0`) — Paginated per-Pole status (`Command Sent` / `Awaiting Target Pole ACK` / `Confirmed ON` / `Confirmed OFF` / `Command Superseded` / `Command Timeout` / `Command Failed`).
- **Pending Poles (`N`)** (`cmd:pending:0`) — Newly discovered Poles awaiting Name, Location, Parent selection (with link-quality recommendation), and explicit approval.
- **Deleted Poles (`N`)** (`cmd:deleted:0`) — Preserved deleted records (`*` indicates physically re-detected; requires explicit `Restore Previous` or `Re-register (Edit)`).
- **Mesh Topology** (`cmd:mesh:0`) — Active Parent/Child hierarchy, hop counts, and link scores.
- **OTA Firmware Update** (`cmd:ota`) — Gateway & Pole OTA menu.
- **Gateway Status** (`cmd:status`), **Wi-Fi Settings** (`cmd:wifi`), **LoRa Radio Info** (`cmd:lora`).

---

## 2. Pole Management, Monitoring, & Scheduling (`av:<poleId>`)

Clicking any Pole in **Pole Directory** displays:
- Pole ID, Pole Name, Online/Offline status, Location, Direct/Indirect + hops, Parent Pole.
- Confirmed Relay Output & Last SEQ.
- **Measured AC Voltage (Live)** vs **Last Known Voltage** (kept strictly separate; Offline or uncalibrated/disconnected sensors report `Unavailable`).
- RSSI, SNR, Link Quality, Last Heartbeat, Last Successful Comm Epoch, Schedule, and Pole Time Sync status.
- Actions:
  - `<Name> ON` / `<Name> OFF` (`ao:` / `af:`)
  - If Pole has registered descendants: `All Under <Name> ON` / `All Under <Name> OFF` (`bo:` / `bf:`) + clickable paginated Child & Sub-Child Pole buttons (`av:<childId>`) for arbitrary-depth nested management.
  - `Schedule` (`sc:`) -> Set `ON_HH:MM OFF_HH:MM`, `Enable`, `Disable` (AES-128-GCM encrypted `SCHEDULE_SET` -> `SCHEDULE_ACK`).
  - `Refresh Monitor`, `Mesh Ping`, `Delete Pole`.

---

## 3. Latest-Command Supersession & AES-128-GCM Security

- Every `RELAY_CMD` / `RELAY_ACK` / `SCHEDULE_SET` / `SCHEDULE_ACK` / `OTA_META` / `OTA_STATUS` uses **AES-128-GCM** (`mbedtls/gcm.h`) with 12-byte unique IVs and 17-byte AAD binding `(msgType, originId, finalDestId)`.
- When a newer command targets the same Pole (via individual, branch, or ALL), `CommandManager` immediately marks any older `QUEUED` or `SENT_AWAITING_ACK` command `SUPERSEDED`, prevents transmitting superseded queued entries, assigns a new strictly higher `SEQ` only to the latest command, and target Poles reject any `seq <= lastExecutedSeq`.

---

## 4. OTA Firmware Update Workflow (`cmd:ota`)

1. **Gateway OTA (`ota:gw`):**
   - Admin uploads an ESP32-S3 `.bin` directly in Telegram chat OR provides an `http(s)://` URL (optionally `<url> <sha256_64hex>`).
   - Gateway verifies ESP32-S3 image magic (`0xE9`) + chip ID (`0x0009`) + SHA-256, writes to inactive OTA partition via `Update`, sets `gwOtaPendingVerify = true` in NVS (preserving Wi-Fi, Telegram, Mesh key, and `LittleFS` Pole registry), and reboots.
   - Only after booting, reconnecting Wi-Fi, and verifying Telegram API (`getMe`) does the Gateway call `esp_ota_mark_app_valid_cancel_rollback()` and report `Gateway OTA Update CONFIRMED & Verified`.
2. **Pole OTA Staging (`ota:stage`):**
   - Admin uploads an ESP32 `.bin` in Telegram chat OR provides an `http(s)://` URL.
   - Gateway validates ESP32 chip ID (`0x0000`), computes authoritative SHA-256 & 64-byte chunk count, and stages `/mscb_pole_ota.bin` in `LittleFS`.
3. **Individual Pole OTA (`ota:ind:0`) & All Poles OTA (`ota:all` -> `ota:all_cfm`):**
   - Gateway transfers AES-128-GCM authenticated `OTA_META` and CRC16-protected 64-byte `OTA_CHUNK` frames across 1-hop or multi-hop `RouteEnvelope` paths (`Gateway -> Direct Parent -> Intermediate Pole -> Target Pole`).
   - Intermediate Poles only forward frames without modifying or installing them.
   - Target Pole detects missing chunks via sequential tracking + `OtaChunkTracker` bitmap and requests `MISSING_CHUNK_REQ(nextMissingChunk)`.
   - After receiving all chunks, Target Pole validates ESP32 header (`0xE9` / `0x0000`) and full `SHA-256` before calling `Update.end(false)` — corrupted/incomplete firmware is aborted.
   - Target Pole persists `ota_psess` alongside registration/schedule/SEQ/desired-relay in NVS, sends `READY_TO_REBOOT`, restarts, calls `esp_ota_mark_app_valid_cancel_rollback()`, and sends `INSTALLED_VERIFIED` back to Gateway to confirm update completion.
