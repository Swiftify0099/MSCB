# MSCB — REPAIR 04: OTA CHUNK TRANSFER RELIABILITY & MULTI-HOP RECOVERY REPORT

**Date:** 2026-12-06  
**Repository:** `C:\Users\panka\OneDrive\Desktop\MSCB`  
**Branch:** `main` (uncommitted working tree preserving Repairs 01, 01A, 02, 03, and 04)  
**Hardware Flashing:** NOT PERFORMED (prohibited by project constraints)  

---

## 1. Executive Summary

Repair 04 completed a root-cause audit and targeted repair of the MSCB LoRa mesh OTA transfer pipeline across shared protocol logic, Gateway campaign orchestration, and Pole chunk reception/forwarding/TX queuing.

Key defects eliminated:
1. **Unpaced/Under-spaced LoRa TX:** Gateway previously sent OTA steps every fixed `90` ms (`kOtaStepSpacingMs`) while actual SF7/BW125kHz/CR4-5 packet airtimes are `165` ms (`OTA_STATUS`) to `298` ms (8-hop `OTA_CHUNK`). Replaced with exact Semtech SX1278 LoRa airtime computation (`calculateLoRaAirtimeMs()` and `calculateOtaPacketPacingMs()`), Gateway RX-before-TX draining, and airtime-paced Pole `txQueue_` draining.
2. **Fire-and-Forget Chunk Advancement & Final-Chunk Deadlock:** Gateway previously incremented `nextChunkToSend` immediately after `LoRa.endPacket() == 1` with no destination ACK tracking. Replaced with destination-driven sliding-window ACK tracking (`kOtaWindowSize = 4`, `OtaPoleStatusCode::CHUNK_ACK = 11`, `peekNextChunkToSend()`, `markChunkTransmitted()`, `selectiveResendQueue`) so lost first/middle/final chunks are recovered without whole-image rewinds.
3. **One-Shot Missing-Chunk Suppression:** Removed `missingAlerted` / `missingAlertedForIdx_` / `missingAlertedIdx_` completely from `PoleOtaReceiver` so repeated `MISSING_CHUNK_REQ` retries can be issued across cooldowns (`otaMissingReqCooldownMs = 400` ms) whenever chunks or ACKs are lost.
4. **In-Order-Only Receiver & Unbuffered Out-of-Order Drops:** Added a bounded 4-slot static RAM reorder buffer (`reorderSlots_[4]`, `288` B) and a 64-entry SHA-256-free `CommittedChunkRecord` hash ring (`recentHistory_[64]`, `512` B) in `PoleOtaReceiver` for sequential flash commits, idempotent duplicate re-ACKing, and corrupted/conflicting duplicate rejection (`FAILED_BAD_IMAGE`).
5. **Post-Commit `READY_TO_REBOOT` Loss:** `PoleOtaReceiver` now retains `completedSessionId_` after commit/finalization so retransmitted `OTA_CHUNK` / `OTA_META` packets for the completed session idempotently re-emit `READY_TO_REBOOT` without touching flash.
6. **Silent TX Queue Drops, Missing Origin Checks & Transient Route Aborts:** Added 4 reserved high-priority TX queue slots in `PoleMeshNode::enqueueTx()` (`kMaxTxQueueSize = 32`), `txQueueDropCount_` / `otaTxDropCount_` counters, `pendingOtaStatusRetry_` retry-on-saturation, strict `originId == kGatewayNodeId && finalDestId == selfId_` verification in `handleOtaChunk()`, reboot-safe `seedSessionBase()` in `OtaCampaignManager`, and non-fatal `noteRouteUnavailable()` transient route pausing.

---

## 2. Phase A Root-Cause Audit Summary (Before vs After)

| # | Area | Root Cause Before Repair 04 | Repair 04 Resolution |
|---|---|---|---|
| 1 | Gateway OTA Pacing | Fixed `kOtaStepSpacingMs = 90` ms; half-duplex collisions on 216–298 ms LoRa packets | Dynamic `calculateLoRaAirtimeMs()` + `calculateOtaPacketPacingMs()` gating `nextRadioTxAllowedMs_` and `nextOtaTxAllowedMs_` |
| 2 | Pole TX Drain | `pole/src/main.cpp` drained `txQueue_` in an unpaced tight `while` loop | Airtime-paced single-packet TX per loop (`gNextTxAllowedMs = millis() + calculateLoRaAirtimeMs(wireLen) + 25UL`) |
| 3 | Chunk Delivery Proof | `GatewayMesh::drivePoleOtaCampaign()` advanced `nextChunkToSend` upon local `LoRa.endPacket()` | Separated local TX scheduling (`peekNextChunkToSend()` / `markChunkTransmitted()`) from destination flash verification (`CHUNK_ACK` / `ackedUpTo`) |
| 4 | Final Chunk & Window Loss | Loss of final chunk (`totalChunks - 1`) left `nextChunkToSend == totalChunks` stalling until `UNREACHABLE` | Sliding window (`kOtaWindowSize = 4`) + timeout re-queue of `[ackedUpTo .. min(ackedUpTo + kOtaWindowSize, totalChunks) - 1]` |
| 5 | Retry Suppression | `missingAlertedForIdx_` blocked repeat `MISSING_CHUNK_REQ` if first request or retransmitted chunk was lost | Removed `missingAlerted*`; Pole issues rate-limited `MISSING_CHUNK_REQ` every `otaMissingReqCooldownMs = 400` ms |
| 6 | Out-of-Order / Go-Back-N | Any out-of-order chunk triggered full Go-Back-N `MISSING_CHUNK_REQ` and discarded packet | Bounded `reorderSlots_[4]` buffers out-of-order chunks within `[expectedNextChunk_, expectedNextChunk_ + 4)` and commits in order |
| 7 | Duplicates & Conflicts | Old/duplicate chunks (`< expectedNextChunk_`) ignored with no re-ACK or integrity diff check | 64-entry `CommittedChunkRecord` ring detects identical duplicates (returns cumulative `CHUNK_ACK`) vs altered data (`FAILED_BAD_IMAGE`) |
| 8 | Lost `READY_TO_REBOOT` | `PoleOtaReceiver` cleared `active_ = false` after image commit; lost `READY_TO_REBOOT` permanently stalled | Preserves `completedSessionId_` to re-emit `READY_TO_REBOOT` without re-writing flash |
| 9 | TX Queue Drops & Unchecked Sends | `handleOtaChunk()`/`handleOtaMeta()` ignored `sendOtaStatus() == false`; full queue dropped OTA status silently | `enqueueTx(pkt, highPriority)` reserves 4 of 32 slots for control/OTA; `queueOrScheduleOtaStatus()` retries via `pendingOtaStatusRetry_` |
| 10 | Origin & Length Validation | `handleOtaChunk()` missed `originId == kGatewayNodeId && finalDestId == selfId_` guard | Enforced origin/destination check plus strict `chunkLen` bounds vs `chunkSize` and `totalSize` |
| 11 | Transient Route Changes | `computeRouteTo()` failure immediately aborted Pole OTA as `UNREACHABLE` | `noteRouteUnavailable()` pauses campaign progression (`routePaused`) until route recovers or overall timeout expires |
| 12 | Session ID Collision Across Reboots | `OtaCampaignManager::nextSessionId_` reset to `100` on Gateway reboot | `GatewayMesh::begin()` calls `otaCampaign_.seedSessionBase(((meshBootEpoch & 0xFFFFUL) << 12) + 100UL)` |
| 13 | Gateway Poll Ordering | Gateway drove OTA TX before draining `radio_.receiveFrame()` | `GatewayMesh::poll()` drains inbound RX frames before driving OTA/TX |

---

## 3. Wire Framing, Packet Limits & Exact LoRa Airtimes

Radio configuration (`shared/include/lora_radio_config.h`, unchanged):
- Frequency: `433000000L` Hz (`433.0` MHz)
- Spreading Factor: `SF7` (`7`)
- Signal Bandwidth: `125000L` Hz (`125` kHz)
- Coding Rate: `CR 4/5` (`5`)
- TX Power: `20` dBm, Sync Word: `0x12`, Explicit Header, Hardware CRC enabled (`CRC=true`), Preamble: `8` symbols

Packet byte budgets (`shared/include/mesh_protocol.h` & `shared/include/ota_protocol.h`):
- SX1278 FIFO physical limit: `255` bytes
- Mesh wire maximum (`kMaxPacketBytes`): `221` bytes (`kPacketHeaderBytes = 43` + `kMaxMeshPayload = 176` + `kPacketCrcBytes = 2`)
- `RouteEnvelope`: `3 + 8 * hops` bytes (`11` B for 1 hop, `27` B for 3 hops, `67` B for 8 hops)
- Encrypted OTA inner sizes:
  - `OTA_META`: `79` bytes (`12` B nonce + `51` B plaintext + `16` B GCM tag)
  - `OTA_CHUNK` (64 B firmware slice): `73` bytes (`9` B header + `64` B data)
  - `OTA_STATUS`: `48` bytes (`12` B nonce + `20` B plaintext + `16` B GCM tag)
  - `OTA_VERIFY_ACK`: `41` bytes (`12` B nonce + `13` B plaintext + `16` B GCM tag)
- Worst-case 8-hop `OTA_CHUNK` mesh payload: `67 + 73 = 140` bytes (`<= 176` `kMaxMeshPayload`), total wire packet: `185` bytes (`<= 221` `kMaxPacketBytes` `<= 255` SX1278 FIFO).

Exact Semtech SX1278 LoRa airtime (`calculateLoRaAirtimeMs()`):
- 1-hop `OTA_STATUS` (`93` B total wire): `164.10` ms -> **`165` ms**
- 1-hop `OTA_CHUNK` (`129` B total wire): `215.30` ms -> **`216` ms**
- 3-hop `OTA_CHUNK` (`145` B total wire): `235.78` ms -> **`236` ms**
- 8-hop `OTA_CHUNK` (`185` B total wire): `297.22` ms -> **`298` ms**

---

## 4. Architecture & Implementation Changes

### Shared Protocol (`shared/`)
- [ota_protocol.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/ota_protocol.h) & [ota_protocol.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/ota_protocol.cpp)
  - Added `OtaPoleStatusCode::CHUNK_ACK = 11`.
  - Added `calculateLoRaAirtimeMs()` and `calculateOtaPacketPacingMs()` using Semtech SX1278 symbol duration / payload formula.
  - Updated `OtaPoleJob` with `ackedUpTo`, `highWaterSent`, `routePaused`, and `selectiveResendQueue` (bounded to `kOtaWindowSize = 4`), plus `OtaCampaignManager` constants `kOtaWindowSize = 4`, `kStepTimeoutMs = 4000`, and `kIndirectStepTimeoutMs = 6000`.
  - Implemented `seedSessionBase()`, `peekNextChunkToSend()`, `markChunkTransmitted()`, and `noteRouteUnavailable()`.
  - Updated `onPoleStatus()` to handle `CHUNK_ACK`, idempotent `READY_TO_REBOOT`, selective `MISSING_CHUNK_REQ` queueing, and terminal state protection; updated `checkTimeouts()` to re-queue unacknowledged window chunks `[ackedUpTo .. min(ackedUpTo + kOtaWindowSize, totalChunks) - 1]` up to retry exhaustion.

### Gateway (`gateway/`)
- [gateway_mesh.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_mesh.h) & [gateway_mesh.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_mesh.cpp)
  - Removed fixed `kOtaStepSpacingMs = 90` and replaced with `nextRadioTxAllowedMs_` and `nextOtaTxAllowedMs_` computed via `calculateLoRaAirtimeMs()` and `calculateOtaPacketPacingMs()`.
  - Seeded campaign session IDs across reboots in `begin()` via `otaCampaign_.seedSessionBase(((meshBootEpoch & 0xFFFFUL) << 12) + 100UL)`.
  - Updated `drivePoleOtaCampaign()` to check route availability (`noteRouteUnavailable()` on transient empty route), build/send `OTA_CHUNK` from `peekNextChunkToSend()`, and mark transmission only after `transmitPacket()` succeeds.
  - Updated `poll()` to drain inbound `radio_.receiveFrame()` before driving TX / OTA scheduling.

### Pole (`pole/`)
- [pole_ota_receiver.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_ota_receiver.h) & [pole_ota_receiver.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/pole_ota_receiver.cpp)
  - Removed `missingAlertedForIdx_` / `missingAlertedIdx_`.
  - Added 4-slot static RAM `reorderSlots_[4]` (`288` B) and 64-entry `CommittedChunkRecord` ring `recentHistory_[64]` (`512` B).
  - Enforced strict chunk length validation against `chunkSize` and `totalSize`, cumulative `CHUNK_ACK` emission (`kAckEveryNChunks = 4`, gap-drain, or valid duplicate), and `completedSessionId_` retention to re-emit `READY_TO_REBOOT` idempotently.
- [pole_mesh_node.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/include/pole_mesh_node.h) & [pole_mesh_node.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/pole_mesh_node.cpp)
  - Added `otaMissingReqCooldownMs = 400`, `enqueueTx(pkt, highPriority)` preserving 4 reserved high-priority slots inside `kMaxTxQueueSize = 32`, `txQueueDropCount_`, `otaTxDropCount_`, `queueOrScheduleOtaStatus()`, and `pendingOtaStatusRetry_`.
  - Added `originId == kGatewayNodeId && finalDestId == selfId_` validation in `handleOtaChunk()` and armed missing-chunk cooldown only when `sendOtaStatus()` returns `true`.
- [main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp)
  - Replaced tight `while (gNode->popTxPacket(txPkt))` burst with airtime-paced single-packet TX gated by `gNextTxAllowedMs = millis() + calculateLoRaAirtimeMs(wireLen) + 25UL`.

### Tests (`test/`)
- [test_ota_chunk_reliability.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/test/test_ota_chunk_reliability/test_ota_chunk_reliability.cpp)
  - Added 4 comprehensive Unity test functions covering: 1-hop/2-hop/3-hop end-to-end delivery, no intermediate fake ACKs, first/middle/final chunk loss recovery, lost `READY_TO_REBOOT` recovery, repeated `MISSING_CHUNK_REQ` emission, duplicates/conflicting duplicates/out-of-order buffering/stale-session rejection/tampered AES-GCM auth/SHA-256 verification, queue saturation retry, dynamic parent failover during OTA, airtime math assertions, retry exhaustion, and Gateway/Pole reboot isolation.

---

## 5. Static Memory & Concurrency Overhead

- `PoleOtaReceiver`: `+288` B (`reorderSlots_[4]`, `4 * 72` B) + `+512` B (`recentHistory_[64]`, `64 * 8` B) = `+800` B static RAM inside receiver struct (zero heap allocation).
- `OtaPoleJob`: `selectiveResendQueue` bounded to `<= kOtaWindowSize` (`4 * uint16_t`).
- `PoleMeshNode`: `txQueue_` bounded to `kMaxTxQueueSize = 32` (with 4 reserved high-priority slots) + 1 `pendingOtaStatusRetry_` struct (`OtaStatusPlain`).
- `OtaCampaignManager`: maintains sequential per-Pole execution (`activeIdx_`), keeping one active OTA Pole job in flight at a time.

---

## 6. Verification & Build Results

### Native Unit Test Suite (`pio test -e native`)
Executed with `PLATFORMIO_SRC_DIR=C:\Users\panka\OneDrive\Desktop\MSCB`:
- **Exit Code:** `0` (`45.625s`)
- **Result:** `8 / 8` test suites PASSED, `41 / 41` test cases PASSED (`0` failed, `0` skipped):
  - `native:test_ota_boot_validation`: `6 / 6` (`00:00:05.762`)
  - `native:test_ota_chunk_reliability`: `4 / 4` (`00:00:08.098`)
  - `native:test_phase1`: `5 / 5` (`00:00:04.263`)
  - `native:test_phase2`: `4 / 4` (`00:00:05.455`)
  - `native:test_phase3`: `4 / 4` (`00:00:08.968`)
  - `native:test_phase4`: `4 / 4` (`00:00:04.185`)
  - `native:test_phase5`: `7 / 7` (`00:00:05.474`)
  - `native:test_security_nonce`: `7 / 7` (`00:00:03.419`)

### Gateway Firmware Build (`pio run -e gateway_esp32s3`)
- **Exit Code:** `0` (`SUCCESS`, `00:04:48.378`)
- **RAM:** `15.3%` (`50192` / `327680` bytes)
- **Flash:** `37.0%` (`1237817` / `3342336` bytes)
- **Artifact:** `.pio\build\gateway_esp32s3\firmware.bin` (`1262944` bytes), `.pio\build\gateway_esp32s3\firmware.elf` (`19162396` bytes)
- **Compiler Warnings:** `0` errors; 1 pre-existing warning in [link_quality.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/link_quality.cpp#L251) (`-Warray-bounds=`).

### Pole Firmware Build (`pio run -e pole_esp32`)
- **Exit Code:** `0` (`SUCCESS`, `00:01:56.643`)
- **RAM:** `7.0%` (`23020` / `327680` bytes)
- **Flash:** `27.5%` (`360716` / `1310720` bytes)
- **Artifact:** `.pio\build\pole_esp32\firmware.bin` (`371888` bytes), `.pio\build\pole_esp32\firmware.elf` (`8343084` bytes)
- **Compiler Warnings:** `0` errors; 1 pre-existing warning in [link_quality.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/link_quality.cpp#L251) (`-Warray-bounds=`).

### Final Source & Git Hygiene Audit
- `missingAlerted`, `kOtaStepSpacingMs`, `sMetaNonce`, `sStNonce`, `sVerifyAckNonce`, `nextIv`: `0` matches across `gateway/`, `pole/`, `shared/`, and `test/`.
- `esp_ota_mark_app_valid_cancel_rollback` and `esp_ota_mark_app_invalid_rollback_and_reboot`: present only in [ota_boot_validator.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/ota_boot_validator.cpp) (Repair 03 intact).
- `git diff --check`: exited `0` (clean whitespace).
- `git diff platformio.ini`: empty (`platformio.ini` untouched).

---

## 7. Preserved Previous Repairs & Unresolved Hardware Blockers

### Preserved Uncommitted Work
- **Repair 01:** Gateway and Pole NVS read-order fixes.
- **Repair 01A:** Authenticated `OTA_VERIFY_ACK` & persistent `ota_psess` lifecycle.
- **Repair 02:** Central reboot-safe `NonceManager`.
- **Repair 03:** `OtaBootValidator` trial boot health validation & rollback lifecycle.

### Important Verification Boundary & Pre-Existing Blockers
- **Simulation vs Physical RF:** All protocol, multi-hop forwarding, loss/corruption, queue saturation, and failover scenarios in `test_ota_chunk_reliability` ran in host-native unit tests with simulated mesh links, simulated LoRa drops/corruptions, and mock flash/session stores. Over-the-air SX1278 RF endurance, real multipath fading, and ESP32/ESP32-S3 hardware flashing/OTA validation have **not** been tested on physical hardware (hardware flashing is prohibited).
- **Pre-Existing Hardware Blockers (Unchanged):**
  - Gateway LoRa pin conflict (`GPIO 19` / `23`, documented in [GATEWAY_LORA_PIN_PROPOSAL.md](file:///c:/Users/panka/OneDrive/Desktop/MSCB/GATEWAY_LORA_PIN_PROPOSAL.md)).
  - Pole relay polarity unconfirmed on physical hardware and ZMPT101B calibration not yet performed.
