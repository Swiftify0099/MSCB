# MSCB — Pole OTA Post-Reboot Verification Repair 01A Report

**Repository:** `https://github.com/Swiftify0099/MSCB.git`  
**Date:** `2026-12-06`  
**Scope:** Narrowly scoped reliability repair of the Pole OTA post-reboot verification lifecycle (`ota_psess` persistence, controlled retry, authenticated Gateway `OTA_VERIFY_ACK`, multi-hop ACK routing, verified NVS cleanup, and host unit/simulated-mesh tests).

---

## 1. Starting Git Branch and Commit

- **Branch:** `main` (tracking `origin/main`)
- **HEAD Commit:** `fa79cb599db65624f34c3a68906ce7eb4f454ade` (`fa79cb5 Initial commit`)

---

## 2. Initial Git Status (At Start of Repair 01A)

Preserved all existing uncommitted changes from Critical Repair 01:

```text
On branch main
Your branch is up to date with 'origin/main'.

Changes not staged for commit:
  (use "git add <file>..." to update what will be committed)
  (use "git restore <file>..." to discard changes in working directory)
	modified:   gateway/src/config_store.cpp
	modified:   pole/src/main.cpp

Untracked files:
  (use "git add <file>..." to include in what will be committed)
	GATEWAY_LORA_PIN_PROPOSAL.md
	MSCB_CRITICAL_REPAIR_01_REPORT.md
```

---

## 3. Original Root Cause

Four interrelated defects made Pole OTA post-reboot verification unreliable:

1. **Unverified Pre-Reboot Persistence (`pole/src/main.cpp`):**
   - `loop()` wrote `ota_psess` via `prefs.begin(...)` / `prefs.putUInt(...)` / `prefs.end()` without checking `prefs.begin()` success, written byte count, or readback, and then unconditionally called `ESP.restart()` even if NVS persistence failed.
2. **Premature NVS Clear During Boot (`pole/src/main.cpp`):**
   - `loadSavedConfig()` read `ota_psess` and **immediately cleared `ota_psess` to `0` in NVS** during startup before LoRa initialization, Parent attachment, or Gateway confirmation. Any reboot, brownout, missing Parent, or lost RF packet permanently erased the pending verification session.
3. **Single-Shot Optimistic Send Flag (`pole/src/pole_mesh_node.cpp`):**
   - `PoleMeshNode::tick()` called `sendOtaStatus()` (returning `void`) and immediately set `otaVerifySent_ = true` regardless of whether `sendOtaStatus()` actually queued a packet (`!selection_.hasParent`, `primaryParentId == 0`, `!codec_.isKeyConfigured()`, or queue capacity) and without any retry if the RF packet or Gateway ACK was lost.
4. **Missing Gateway-to-Pole Confirmation (`OTA_VERIFY_ACK`) & Non-Idempotent Campaign Advance (`gateway/src/gateway_mesh.cpp`, `shared/src/ota_protocol.cpp`):**
   - Step 14 did not exist in the protocol: `GatewayMesh::handleIncomingPacket()` accepted `INSTALLED_VERIFIED` and updated `OtaCampaignManager`, but sent **no authenticated acknowledgment** back to the Pole.
   - Furthermore, `OtaCampaignManager::handlePoleStatus()` called `advanceToNextJob(nowMs)` unconditionally on `INSTALLED_VERIFIED`, so a duplicate `INSTALLED_VERIFIED` retry for an already-confirmed Pole in a multi-Pole campaign would advance `activeIdx_` past the next queued Pole.

---

## 4. Original OTA Verification Execution Path (Verified Before Repair)

```text
1. PoleOtaReceiver::onChunk() verifies 24B ESP32 header + SHA-256 -> writer_->endCommit() -> rebootReady = true
2. PoleMeshNode::handleOtaChunk() queues READY_TO_REBOOT, sets otaPendingVerifySession_ & otaRebootPending_ = true
3. pole/src/main.cpp writes ota_psess (unverified) -> ESP.restart()
4. New firmware boots -> setup() calls loadSavedConfig()
5. loadSavedConfig() reads ota_psess and IMMEDIATELY sets ota_psess = 0 in NVS
6. PoleMeshNode::tick() calls sendOtaStatus(INSTALLED_VERIFIED) and IMMEDIATELY sets otaVerifySent_ = true
7. Gateway receives OTA_STATUS -> OtaCampaignManager marks CONFIRMED_UPDATED -> NO ACK SENT TO POLE
8. [MISSING STEP 14] Pole never receives Gateway confirmation -> if packet lost or Parent detached, verification is permanently lost
```

---

## 5. Exact Files Modified (In Repair 01A)

### Modified Code & Test Files
- `shared/include/mesh_protocol.h`
- `shared/include/ota_protocol.h`
- `shared/src/ota_protocol.cpp`
- `gateway/include/gateway_mesh.h`
- `gateway/src/gateway_mesh.cpp`
- `pole/include/pole_mesh_node.h`
- `pole/src/pole_mesh_node.cpp`
- `pole/src/main.cpp`
- `test/test_phase5/test_phase5.cpp`

### Report Created
- `MSCB_POLE_OTA_VERIFICATION_REPAIR_01A_REPORT.md`

*(Preserved from Critical Repair 01: `gateway/src/config_store.cpp`, `GATEWAY_LORA_PIN_PROPOSAL.md`, `MSCB_CRITICAL_REPAIR_01_REPORT.md`. Hardware pins, LoRa parameters, relay logic, ZMPT101B calibration, Telegram menus, and Wi-Fi logic were not altered.)*

---

## 6. Exact Functions Modified / Added

| File | Function / Symbol | Change Summary |
|---|---|---|
| `shared/include/mesh_protocol.h` | `enum class MeshMsgType` | Added `OTA_VERIFY_ACK = 0x12` |
| `shared/include/ota_protocol.h` | `OtaVerifyAckStatus`, `OtaVerifyAckPlain`, `OtaPoleJob`, `sealOtaVerifyAck`, `openOtaVerifyAck` | Added authenticated Gateway-to-Pole ACK struct/codecs and `timedOutAwaitingVerify` tracking |
| `shared/src/ota_protocol.cpp` | `sealOtaVerifyAck()`, `openOtaVerifyAck()`, `OtaCampaignManager::startCampaign()`, `OtaCampaignManager::handlePoleStatus()`, `OtaCampaignManager::checkTimeouts()` | Implemented AES-128-GCM `OTA_VERIFY_ACK` framing, idempotent duplicate `INSTALLED_VERIFIED` handling (no duplicate summary or `advanceToNextJob`), and timeout-recovery guard |
| `gateway/include/gateway_mesh.h` | `GatewayMesh::sendOtaVerifyAck()` | Declared Gateway-to-Pole ACK transmitter |
| `gateway/src/gateway_mesh.cpp` | `GatewayMesh::sendOtaVerifyAck()`, `GatewayMesh::handleIncomingPacket()` | Sends multi-hop `RouteEnvelope`-wrapped `OTA_VERIFY_ACK` whenever `OTA_STATUS(INSTALLED_VERIFIED)` is validated & matched |
| `pole/include/pole_mesh_node.h` | `IPoleOtaSessionStore`, `PoleMeshConfig`, `PoleMeshNode` | Added testable NVS abstraction, `otaVerifyRetryIntervalMs`, `kMaxTxQueueSize`, `sendOtaStatus() -> bool`, `handleOtaVerifyAck()`, and diagnostic/state accessors |
| `pole/src/pole_mesh_node.cpp` | `setOtaSessionStore()`, `setPendingOtaVerifySession()`, `consumeOtaPersistFailure()`, `cancelPendingOtaReboot()`, `clearPendingOtaVerify()`, `tick()`, `sendOtaStatus()`, `handleOtaChunk()`, `handleOtaVerifyAck()`, `handleLocalDestination()` | Persists `ota_psess` before `READY_TO_REBOOT`/reboot, retries `INSTALLED_VERIFIED` at controlled intervals until valid `OTA_VERIFY_ACK`, verifies NVS clear, and handles NVS failure safely |
| `pole/src/main.cpp` | `Esp32OtaSessionStore`, `loadSavedConfig()`, `setup()`, `loop()` | Implemented `Preferences`-backed `IPoleOtaSessionStore` with write/clear readback check, removed premature `ota_psess` clear in `loadSavedConfig()`, attached store to `gNode`, and added boot-partition revert guard if pre-reboot NVS persist fails |
| `test/test_phase5/test_phase5.cpp` | `MockOtaNvsStore`, `buildGwOtaVerifyAckPacket()`, `test_indirect_3hop_pole_ota_missing_chunk_recovery_and_reboot_verify()`, plus 3 new test suites | Added full unit + simulated 3-hop mesh coverage for all 16 required test scenarios |

---

## 7. Persistent Session Lifecycle After Repair

- **Namespace / Key (preserved):** `mscb_pole` / `ota_psess`
- **Before Reboot (`PoleMeshNode::handleOtaChunk()` + `pole/src/main.cpp` `loop()`):**
  1. When `PoleOtaReceiver::onChunk()` finishes all chunks, verifies the 24-byte ESP32 header + full SHA-256, and commits flash (`res.rebootReady == true`), `PoleMeshNode::handleOtaChunk()` calls `otaSessionStore_->savePendingSession(chunk.sessionId)` **before** setting `otaRebootPending_ = true` or transmitting `READY_TO_REBOOT`.
  2. `Esp32OtaSessionStore::savePendingSession()` writes `ota_psess` via `Preferences::putUInt()` and reads it back (`prefs.getUInt() == sessionId`) before `prefs.end()`.
  3. If persistence fails: `PoleMeshNode` does **not** set `otaRebootPending_ = true`, does **not** send `READY_TO_REBOOT`, reports `FAILED_FLASH_WRITE`, and `pole/src/main.cpp` reverts the active boot partition via `esp_ota_set_boot_partition(esp_ota_get_running_partition())` so the device does not boot unverified into the new slot.
  4. Before calling `ESP.restart()`, `loop()` also verifies `gOtaSessionStore.loadPendingSession() == gNode->pendingOtaSessionId()`.
- **After Reboot (`loadSavedConfig()` in `pole/src/main.cpp`):**
  1. Opens `mscb_pole`, reads `reg_state`, `last_seq`, `des_relay`, schedule, `boot_epoch`, `mesh_key`, and `ota_psess` while open, then closes `prefs.end()`.
  2. **Does NOT clear `ota_psess` during boot.**
  3. Loads the AES-128-GCM mesh key (`node.setSecurityKeyHex(...)`) and restores persisted state **before** triggering verification.
  4. Calls `node.setPendingOtaVerifySession(pendingOtaSess)` when `pendingOtaSess != 0`.
  5. Repeated reboots before Gateway confirmation restore `ota_psess` cleanly without re-initiating firmware transfer.

---

## 8. Retry Implementation

In `PoleMeshNode::tick()` and `PoleMeshNode::sendOtaStatus()`:
- `sendOtaStatus()` returns `bool` and rejects queuing if `!selection_.hasParent`, `selection_.primaryParentId == 0`, `!codec_.isKeyConfigured()`, `txQueue_.size() >= kMaxTxQueueSize`, or `sealOtaStatus()` fails.
- `PoleMeshNode::tick()` only sets `otaVerifyTxAttempted_ = true`, updates `otaLastVerifyTxMs_ = nowMs`, and increments `otaVerifyAttemptCount_` when `sendOtaStatus()` returns `true`.
- If no Parent is available or `txQueue_` is full, `otaVerifyTxAttempted_` stays `false`, `ota_psess` stays in NVS, and transmission begins automatically once communication becomes available.
- Controlled retry interval: `PoleMeshConfig::otaVerifyRetryIntervalMs = 5000` ms prevents packet flooding while retrying across RF loss, temporary Parent outage, Gateway outage, or lost `OTA_VERIFY_ACK`.
- Each retry generates a fresh `MeshPacket` (`packetId = nextPacketId_++`) and fresh AES-128-GCM ciphertext (`sealOtaStatus`).
- Retries stop only when `otaVerifyConfirmed_` becomes `true` after a valid Gateway `OTA_VERIFY_ACK`.

---

## 9. Gateway Confirmation Implementation

1. `GatewayMesh::handleIncomingPacket()` receives `OTA_STATUS` (`finalDestId == kGatewayNodeId`), decrypts via `ota::openOtaStatus()`, and verifies `st.poleId == pkt.originId`.
2. `OtaCampaignManager::handlePoleStatus()` matches both `j.poleId == st.poleId` and `j.sessionId == st.sessionId`:
   - Rejects unknown Pole/Session combinations or jobs that previously failed for actual flash/hash/rollback errors (`return false`).
   - Transitions valid active/awaiting jobs to `OtaJobState::CONFIRMED_UPDATED`, emits the summary notice, and advances `activeIdx_` only if that job is the current active job.
   - Handles duplicate `INSTALLED_VERIFIED` for an already-`CONFIRMED_UPDATED` job **idempotently**: clears `outSummaryEvent` (no duplicate Telegram spam), does **not** call `advanceToNextJob()`, and returns `true`.
3. Whenever `handled == true` and `st.statusCode == INSTALLED_VERIFIED`, `GatewayMesh` calls `sendOtaVerifyAck(st.poleId, st.sessionId)` to send an authenticated `OTA_VERIFY_ACK` back to that exact Pole.

---

## 10. Multi-Hop Acknowledgment Routing

- `GatewayMesh::sendOtaVerifyAck()` computes the source route via `registry_.computeRouteTo(poleId, route)` (e.g., `GW -> P1 -> P2 -> P3`, with direct fallback `{poleId}` if empty).
- Wraps the sealed `OtaVerifyAckPlain` (`41` bytes) inside a `mesh::RouteEnvelope` (`<= 66` bytes for 8 hops, total `<= 107` bytes `<= 176` `kMaxMeshPayload`).
- Intermediate Poles receive `OTA_VERIFY_ACK` with `pkt.nextHopId == selfId_` and `pkt.finalDestId != selfId_`, so `PoleMeshNode::onReceivePacket()` routes it via `forwardDownstream()` without modifying `originId`, `finalDestId`, or sealed payload, and without interpreting it locally.
- Each retransmitted `OTA_VERIFY_ACK` receives a fresh `packetId = nextPacketId_++`, so intermediate and target `PacketDeduplicator` instances accept the retry.

---

## 11. Authentication and Session Validation

- `OTA_VERIFY_ACK` uses AES-128-GCM via `sealOtaVerifyAck()` / `openOtaVerifyAck()` with 17-byte AAD (`MeshMsgType::OTA_VERIFY_ACK`, `originId`, `finalDestId`).
- On the target Pole (`PoleMeshNode::handleOtaVerifyAck()`):
  1. Verifies `codec_.isKeyConfigured()`.
  2. Decrypts and authenticates GCM tag + AAD.
  3. Confirms `pkt.originId == mesh::kGatewayNodeId`.
  4. Confirms `pkt.finalDestId == selfId_` and `ack.targetPoleId == selfId_`.
  5. Confirms `ack.ackStatus == OtaVerifyAckStatus::CONFIRMED (1)`.
  6. Confirms `otaPendingVerifySession_ != 0` and `ack.sessionId == otaPendingVerifySession_` (benign duplicate ACKs matching `otaLastConfirmedSession_` after cleanup are safely ignored; unrelated or mismatched sessions increment `securityRejectCount_`).

---

## 12. NVS Cleanup Handling

- Only after all authentication and session validations pass in `handleOtaVerifyAck()`:
  - Sets `otaVerifyConfirmed_ = true` and `otaLastConfirmedSession_ = ack.sessionId` (stops `INSTALLED_VERIFIED` retries).
  - Calls `otaSessionStore_->clearPendingSession()` (which writes `0` to `ota_psess` and reads back `== 0` before `prefs.end()`).
  - If `clearPendingSession()` returns `true`: clears `otaPendingVerifySession_ = 0` and `otaNeedsNvsClear_ = false`.
  - If `clearPendingSession()` returns `false`: increments `otaNvsClearFailCount_`, sets `otaNeedsNvsClear_ = true`, **retains `otaPendingVerifySession_`** in RAM and `ota_psess` in NVS, retries NVS cleanup at controlled intervals in `tick()` (and on duplicate `OTA_VERIFY_ACK`), and recovers across reboot via idempotent Gateway ACK.

---

## 13. All New or Updated Test Cases (`test/test_phase5/test_phase5.cpp`)

| Test Function | Scenarios / Requirements Covered |
|---|---|
| `test_indirect_3hop_pole_ota_missing_chunk_recovery_and_reboot_verify` *(updated)* | Verified pre-reboot `ota_psess` save via `MockOtaNvsStore`, boot restore without clearing `ota_psess`, 3-hop `INSTALLED_VERIFIED` upstream (`P3 -> P2 -> P1 -> GW`), 3-hop `OTA_VERIFY_ACK` downstream (`GW -> P1 -> P2 -> P3`), NVS cleanup after valid ACK |
| `test_ota_nvs_persistence_no_parent_queue_full_and_controlled_retry` *(new)* | Pre-reboot NVS write failure aborts reboot & sends `FAILED_FLASH_WRITE`; startup preserves `ota_psess`; No Parent does not mark sent; saturated `txQueue_` does not lose session; retry resumes on Parent attachment; 5s controlled retry anti-flooding; repeated reboot simulations preserve `ota_psess` |
| `test_ota_lost_status_lost_ack_idempotent_multi_pole_and_nvs_clear_failure` *(new)* | Lost `INSTALLED_VERIFIED` retried & confirmed; lost `OTA_VERIFY_ACK` retried & idempotently re-ACKed in a 2-Pole campaign without skipping `P4` or emitting duplicate notices; `failClear = true` preserves pending cleanup state and stops retries; reboot recovers and clears `ota_psess` |
| `test_ota_verify_ack_rejects_wrong_pole_wrong_session_and_invalid_auth` *(new)* | Rejects wrong `targetPoleId`, wrong `sessionId`, wrong AES key, tampered GCM tag, spoofed non-Gateway `originId`, and invalid `ackStatus` without clearing `ota_psess`; clears only on valid ACK |

*Note: Host tests exercise `MockOtaNvsStore` (simulated NVS) and in-memory packet routing (simulated LoRa mesh), not physical ESP32 flash/RF hardware.*

---

## 14. Actual Test Results (Sequential Execution)

**Command:** `pio test -e native`  
**Exit Code:** `0`  
**Baseline Comparison:** Upgraded from `21 / 21` to **`24 / 24`** passed tests (`0` failed) across `5 / 5` suites (`47.906s` total):

| Suite | Passed / Total | Duration |
|---|---:|---:|
| `native:test_phase1` | `5 / 5` | `14.307s` |
| `native:test_phase2` | `4 / 4` | `6.025s` |
| `native:test_phase3` | `4 / 4` | `11.312s` |
| `native:test_phase4` | `4 / 4` | `8.603s` |
| `native:test_phase5` | `7 / 7` | `7.658s` |

---

## 15. Gateway and Pole Firmware Builds (Sequential Execution)

### Gateway (`pio run -e gateway_esp32s3`)
- **Exit Code:** `0` (`SUCCESS`, `00:01:10.390`)
- **Compiler Errors:** `0`
- **Compiler Warnings:** `1` pre-existing warning in `shared/src/link_quality.cpp:251:14` (`-Warray-bounds=` inside `std::sort` on `list[12]`)
- **Memory Usage:**
  - **RAM:** `15.2%` (`49,936` / `327,680` bytes)
  - **Flash:** `36.6%` (`1,222,509` / `3,342,336` bytes)

### Pole (`pio run -e pole_esp32`)
- **Exit Code:** `0` (`SUCCESS`, `00:00:39.964`)
- **Compiler Errors:** `0`
- **Compiler Warnings:** `1` pre-existing warning in `shared/src/link_quality.cpp:251:14` (`-Warray-bounds=` inside `std::sort` on `list[12]`)
- **Memory Usage:**
  - **RAM:** `7.0%` (`22,836` / `327,680` bytes)
  - **Flash:** `26.3%` (`345,368` / `1,310,720` bytes)

---

## 16. Remaining Known OTA Issues (Out of Scope for Repair 01A)

1. **Pole Rollback-Cancellation Timing (`pole/src/main.cpp:228`):**
   - `setup()` currently calls `esp_ota_mark_app_valid_cancel_rollback()` immediately after `loadSavedConfig()`, **before** LoRa radio initialization, mesh attachment, or Gateway confirmation succeeds. Per Section 10 of Repair Prompt 01A, this timing was intentionally preserved and remains deferred to the appropriate follow-up repair.
2. **AES-GCM OTA Nonce Reuse Risk (`shared/src/ota_protocol.cpp`):**
   - `sealOtaMeta()`, `sealOtaStatus()`, and `sealOtaVerifyAck()` use process-local `static uint32_t` counters (`sMetaNonce`, `sStNonce`, `sVerifyAckNonce`) combined with `sessionId` rather than a reboot-monotonic `bootEpoch` counter in `SecureMeshCodec`. Deferred to the dedicated AES-GCM OTA Nonce Reuse repair phase.
3. **OTA Chunk Recovery & Transmission Pacing:**
   - Out-of-order missing-chunk windowing and LoRa airtime pacing improvements remain deferred to their dedicated repair phases.
4. **Gateway Reboot During Active Pole OTA Verification:**
   - Because `OtaCampaignManager` state lives in Gateway RAM, if the Gateway itself reboots while a Pole is rebooting to verify, the Gateway will no longer hold the active campaign job in RAM to match `(poleId, sessionId)` (requires Gateway-side campaign persistence if reboot resilience on Gateway is later desired).

---

## 17. Physical Hardware Tests Still Pending

The following have **NOT** been executed on physical hardware (no hardware connected or flashed):
- Physical ESP32-S3 Gateway + ESP32 Pole flashing (blocked on Gateway ESP32-S3 LoRa pin approval & physical rewiring per `GATEWAY_LORA_PIN_PROPOSAL.md`).
- Real ESP32 NVS `Preferences` persistence and power-cycle verification across `ESP.restart()` / brownout.
- Live 433 MHz LoRa multi-hop OTA transfer, real `Update` flash write/partition swap, live `INSTALLED_VERIFIED` retry, and multi-hop `OTA_VERIFY_ACK` round-trip.
- Pole relay polarity confirmation and physical ZMPT101B AC calibration.
