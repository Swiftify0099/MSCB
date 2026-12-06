# MSCB — Security Repair 02: AES-GCM Nonce Uniqueness & Reboot-Safe Encryption Report

**Repository:** `https://github.com/Swiftify0099/MSCB.git`  
**Branch:** `main` (`fa79cb599db65624f34c3a68906ce7eb4f454ade`)  
**Date:** `2026-12-06`  
**Scope:** Complete cryptography audit, centralized thread-safe & reboot-safe 96-bit AES-GCM nonce allocator (`NonceManager`), fail-closed integration across all Gateway & Pole encryption paths, and dedicated automated security test suite.

---

## 1. Original Root Cause

The pre-repair codebase had **four critical AES-GCM nonce-uniqueness defects**:

1. **Multiple Independent Nonce Generators Under One Shared AES-128 Key:**
   - `SecureMeshCodec::nextIv()` generated IVs using `(nodeId_lo32, bootEpoch_, txCounter_++)`.
   - Simultaneously, `shared/src/ota_protocol.cpp` bypassed `SecureMeshCodec::nextIv()` and maintained three separate process-local static counters:
     - `sealOtaMeta()`: `static uint32_t sMetaNonce = 1;` with `[originId_lo32, meta.sessionId, sMetaNonce++]`
     - `sealOtaStatus()`: `static uint32_t sStNonce = 1;` with `[originId_lo32, st.sessionId, 0x80000000 | sStNonce++]`
     - `sealOtaVerifyAck()`: `static uint32_t sVerifyAckNonce = 1;` with `[originId_lo32, ack.sessionId, 0x40000000 | sVerifyAckNonce++]`
   - On Gateway reboot, `OtaCampaignManager::nextSessionId_` reset to `100` and `sMetaNonce`/`sVerifyAckNonce` reset to `1`, repeating identical IVs for `OTA_META` and `OTA_VERIFY_ACK`.
   - On Pole reboot during pending OTA verification (`ota_psess`), `sessionId` remained unchanged while `sStNonce` reset to `1`, repeating identical IVs on every reboot retry of `INSTALLED_VERIFIED`.
2. **Unverified / Non-Atomic `boot_epoch` Counter:**
   - `boot_epoch` in `gateway/src/config_store.cpp` and `pole/src/main.cpp` was incremented without write verification, readback verification, integrity CRC, or key-identity binding, and silently defaulted to `1` if `Preferences::begin()` failed.
3. **48-bit Pole ID Truncated to 32 Bits in IV:**
   - `nextIv()` and `ota_protocol.cpp` wrote `static_cast<uint32_t>(nodeId & 0xFFFFFFFFULL)`. Because Pole IDs are 48-bit eFuse MACs (`normalizePoleIdFromMac()`), two devices sharing identical lower 32 MAC bits (or a Pole with lower 32 bits `== 1`, matching `kGatewayNodeId`) could collide in the 32-bit IV sender prefix under the shared key.
4. **No Key Identity Binding or Missing/Corrupt State Guard:**
   - `mesh_key` had no cryptographic digest stored with nonce state; missing or corrupted counter state could silently reset to epoch `1`, and `originId` passed into `seal*()` was not verified against the local sender identity.

---

## 2. Complete AES-GCM Call-Site Inventory (Pre-Repair vs Post-Repair)

### Pre-Repair Inventory (Audited)

| Component | Encryption Function | AES Key Source | Pre-Repair Nonce Source | Persistent State | Pre-Repair Risk |
|---|---|---|---|---|---|
| Shared Mesh (`secure_mesh.cpp`) | `sealRelayCommand()`, `sealRelayAck()`, `sealScheduleSet()`, `sealScheduleAck()` | Shared 128-bit `mesh_key` | `SecureMeshCodec::nextIv()`: `[nodeId_lo32, bootEpoch, txCounter++]` | Unverified `boot_epoch` in NVS | **HIGH:** 32-bit ID truncation, unverified `boot_epoch`, no key binding, no fail-closed NVS guard |
| Shared OTA (`ota_protocol.cpp`) | `sealOtaMeta()` | Shared 128-bit `mesh_key` | `static uint32_t sMetaNonce`: `[originId_lo32, sessionId, sMetaNonce++]` | **No** (RAM `sessionId=100`, RAM `sMetaNonce=1`) | **CRITICAL:** Guaranteed IV reuse across Gateway reboots |
| Shared OTA (`ota_protocol.cpp`) | `sealOtaStatus()` | Shared 128-bit `mesh_key` | `static uint32_t sStNonce`: `[originId_lo32, sessionId, 0x80000000 \| sStNonce++]` | **No** (`sessionId` persists across OTA reboot while `sStNonce` resets) | **CRITICAL:** Guaranteed IV reuse across Pole OTA reboots |
| Shared OTA (`ota_protocol.cpp`) | `sealOtaVerifyAck()` | Shared 128-bit `mesh_key` | `static uint32_t sVerifyAckNonce`: `[originId_lo32, sessionId, 0x40000000 \| sVerifyAckNonce++]` | **No** (RAM `sessionId=100`, RAM `sVerifyAckNonce=1`) | **CRITICAL:** Guaranteed IV reuse across Gateway reboots |
| Gateway (`gateway_mesh.cpp`) | Calls `sealRelayCommand`, `sealScheduleSet`, `sealOtaMeta`, `sealOtaVerifyAck` | `ConfigStore` (`mscb_gw_cfg:mesh_key`) | Delegated to above functions | `mscb_gw_cfg:boot_epoch` only | **CRITICAL:** Same as above |
| Pole (`pole_mesh_node.cpp`) | Calls `sealRelayAck`, `sealScheduleAck`, `sealOtaStatus` | `mscb_pole:mesh_key` | Delegated to above functions | `mscb_pole:boot_epoch` only | **CRITICAL:** Same as above |

### Post-Repair Call-Site Audit

Repo-wide search confirms **zero** legacy nonce generators (`nextIv`, `sMetaNonce`, `sStNonce`, `sVerifyAckNonce`, `setNonceState`) remain. All 7 `seal*()` functions obtain their 96-bit IV exclusively from `SecureMeshCodec::allocateNonce(originId, iv)` → `NonceManager::allocateNonce(originId, outIv)`. Forwarding paths (`PoleMeshNode::forwardUpstream()`, `PoleMeshNode::forwardDownstream()`) forward existing ciphertext without re-encrypting. Only the raw NIST SP 800-38D vector test in `test/test_phase3/test_phase3.cpp` invokes `encryptGcm()` directly with NIST's fixed test IV.

---

## 3. Existing Key Architecture (Verified)

- **Shared Key Model:** Gateway and all Poles share a single pre-shared 128-bit AES-GCM key (`32` hex characters, provisioned via build-time `MSCB_MESH_AES_KEY_HEX` bootstrap or Serial `SET_MESH_KEY <32hex>`).
- **Single-Key Across Message Types:** All 7 encrypted message types (`RELAY_CMD`, `RELAY_ACK`, `SCHEDULE_SET`, `SCHEDULE_ACK`, `OTA_META`, `OTA_STATUS`, `OTA_VERIFY_ACK`) use that same AES-128 key.
- **Unique Hardware Sender Identities:**
  - Gateway uses `mesh::kGatewayNodeId` (`1ULL`, 48-bit `0x000000000001`).
  - Each Pole uses `mesh::normalizePoleIdFromMac(ESP.getEfuseMac())` (48-bit factory eFuse MAC forced `>= 2` and `<= 0x0000FFFFFFFFFFFFULL`).

---

## 4. Final Nonce Format and Reasoning

Because MSCB uses a single shared AES-128 key across Gateway, all Poles, and all 7 encrypted message types, the 96-bit (12-byte) AES-GCM nonce is partitioned without truncation:

```text
Bytes [0..5]  (6 bytes, little-endian) : Validated 48-bit senderId (1 = Gateway, >= 2 = Pole eFuse MAC)
Bytes [6..11] (6 bytes, little-endian) : Strictly monotonic 48-bit persistent counter (1 .. 2^48 - 1)
```

- **Why 48-bit senderId + 48-bit counter:**
  - Preserves the **full 48-bit Pole eFuse MAC** (`0x000000000002..0x0000FFFFFFFFFFFF`) and Gateway ID (`1`) with zero lower-32-bit MAC collision risk.
  - Provides $2^{48} - 1 \approx 2.81 \times 10^{14}$ counters per sender/key before exhaustion.
  - Preserves the exact 12-byte (`kGcmIvBytes`) wire size so all existing 8-hop `RouteEnvelope` packets (`<= 176` bytes) remain 100% compatible.
  - Enforces `expectedSenderId == localSenderId_` inside `NonceManager::allocateNonce()` so untrusted/mismatched `originId` parameters are rejected fail-closed.

---

## 5. Persistent Counter Reservation Design

Implemented in `shared/include/nonce_manager.h` and `shared/src/nonce_manager.cpp`:

- **Two-Slot Ping-Pong NVS Records:**
  - Gateway NVS namespace: `mscb_gw_nonce` (`nc_0`, `nc_1`)
  - Pole NVS namespace: `mscb_pl_nonce` (`nc_0`, `nc_1`)
  - Record layout (`52` bytes): `magic (4B "MSNC")` + `version (2B)` + `flags (2B)` + `senderId (8B)` + `keyDigest (16B)` + `generation (8B)` + `highWaterCounter (8B)` + `crc32 (4B)`.
- **Block Reservation (`kDefaultNonceBlockSize = 64`):**
  1. On boot (`initExistingKey()`), read both slots; reject if either slot reports `IO_ERROR` or `CORRUPT_STATE`, or if no valid slot exists (`MISSING_STATE_FOR_EXISTING_KEY`).
  2. Select valid slot with highest `generation`; verify `senderId` and `keyDigest` match.
  3. Reserve next block `[highWater + 1 .. min(highWater + 64, 2^48 - 1)]` into the **alternate** slot (`generation + 1`).
  4. Write via `INonceStore::writeAndVerifySlot()` (which performs immediate NVS readback comparison) **and** re-read/verify all fields in `NonceManager::writeAndVerifySlotLocked()` (`READBACK_MISMATCH` if mismatch).
  5. Only after verification succeeds, issue counters `[nextCounter .. reservedEnd]`.
  6. On reboot or power loss (before, during, or after reservation), unused counters in the old block are permanently skipped; a new block is always reserved strictly above the persisted `highWaterCounter`.
- **Concurrency & Overflow Safety:**
  - Protected by a platform mutex (`SemaphoreHandle_t` on ESP32 FreeRTOS, `CRITICAL_SECTION` on Win32 native tests, `pthread_mutex_t` on POSIX).
  - Counter exhaustion (`reservedEnd >= 2^48 - 1`) transitions to `COUNTER_EXHAUSTED` and disables `SecureMeshCodec` (`ready_ = false`).

---

## 6. Key Identity and Recovery Design

- **Non-Plaintext Key Fingerprint:** `computeMeshKeyDigest()` computes the first 128 bits of `SHA-256("MSCB-MESH-KEY-ID-V1" || aesKey[16])`. Plaintext keys are never written to nonce metadata and never logged.
- **Fail-Closed Existing-Key Activation (`initExistingKey`):**
  - Missing counter state with an existing key fails closed (`MISSING_STATE_FOR_EXISTING_KEY`) — **never resets to zero**.
  - Corrupted slot fails closed (`CORRUPT_STATE`).
  - Mismatched key digest fails closed (`KEY_IDENTITY_MISMATCH`).
- **Atomic Key Provisioning & Safe Key Rotation (`provisionNewKey`):**
  - Both `ConfigStore` (Gateway) and `pole/src/main.cpp` (Pole) execute `provisionNewKey()` **before** persisting `mesh_key` to NVS, preventing a power-loss split between key and nonce state.
  - Re-provisioning the **same** key (`SET_MESH_KEY <same_key>`) is blocked from resetting the counter (`SAME_KEY_REPROVISION_BLOCKED` if state is missing/corrupt; continues monotonically if state is valid).
  - Rotating to a **genuinely different** key (`digest(K2) != digest(K1)`) safely cleans any corrupt slot and establishes a new nonce namespace starting at counter `1` under `K2`'s digest with `generation = maxGen + 1`.

---

## 7. Files Changed and Why

| File | Purpose |
|---|---|
| `shared/include/nonce_manager.h`, `shared/src/nonce_manager.cpp` *(new)* | Central `NonceManager`, 52-byte CRC32 two-slot persistence format, `INonceStore`, `MemoryNonceStore`, `Esp32NonceStore`, and platform mutex |
| `shared/include/secure_mesh.h`, `shared/src/secure_mesh.cpp` | Replaced `nextIv()` / `bootEpoch_` / `txCounter_` with `NonceManager`; all `seal*()` paths enforce `allocateNonce(originId, iv)` |
| `shared/src/ota_protocol.cpp` | Removed `sMetaNonce`, `sStNonce`, `sVerifyAckNonce`; `sealOtaMeta()`, `sealOtaStatus()`, `sealOtaVerifyAck()` all call `codec.allocateNonce(originId, iv)` |
| `gateway/include/config_store.h`, `gateway/src/config_store.cpp` | Bound initial bootstrap and `saveMeshKeyHex()` to `INonceStore` before writing `mesh_key`; added `meshKeyRevision` sync |
| `gateway/include/gateway_app.h`, `gateway/src/gateway_app.cpp` | Instantiated `Esp32NonceStore("mscb_gw_nonce")` and wired to `ConfigStore` and `GatewayMesh` |
| `gateway/include/gateway_mesh.h`, `gateway/src/gateway_mesh.cpp` | Switched `syncSecurityKey()` to `activateExistingKeyHex()` and guarded `drivePoleOtaCampaign()` on `codec_.isKeyConfigured()` |
| `pole/include/pole_mesh_node.h`, `pole/src/pole_mesh_node.cpp` | Added `setNonceStore()`, `provisionNewMeshKeyHex()`, and fail-closed `activateExistingKeyHex()` |
| `pole/src/main.cpp` | Instantiated `Esp32NonceStore("mscb_pl_nonce")` and wired atomic key bootstrap, existing-key activation, and `SET_MESH_KEY` key rotation |
| `test/test_phase3/test_phase3.cpp`, `test/test_phase4/test_phase4.cpp`, `test/test_phase5/test_phase5.cpp` | Attached `MemoryNonceStore` to test nodes/codecs and updated spoof-sender test for strict `originId == senderId` enforcement |
| `test/test_security_nonce/test_security_nonce.cpp` *(new)* | Dedicated 7-test security suite verifying all 20 required nonce scenarios |

---

## 8. Tests Added (`test/test_security_nonce/test_security_nonce.cpp`)

1. `test_sequential_encryptions_and_all_7_message_types_share_central_allocator` — verifies counters `1..7` across all 7 `seal*()` message types and rejects mismatched `originId`.
2. `test_shared_key_sender_identities_48bit_never_collide` — verifies Gateway (`1`), lower-32-bit-colliding Poles (`0xAAAA11223344`, `0xBBBB11223344`), and `0xCAFE00000001` produce 20 disjoint 96-bit IVs.
3. `test_reboot_and_power_loss_block_reservation_never_reuses_nonces` — verifies reservation `[1..64]` -> reboot `[65..128]` (0 consumed, power loss) -> `[129..192]` -> `[193..256]` never reuses any IV.
4. `test_nvs_write_failure_and_readback_mismatch_fail_closed` — verifies `WRITE_FAILED` and `READBACK_MISMATCH` prevent nonce issuance and disable `isKeyConfigured()`.
5. `test_corrupt_missing_key_mismatch_and_rotation_recovery` — verifies `MISSING_STATE_FOR_EXISTING_KEY`, `SAME_KEY_REPROVISION_BLOCKED`, `KEY_IDENTITY_MISMATCH`, `CORRUPT_STATE`, non-resetting same-key provision, and clean rotation to `K2`.
6. `test_counter_overflow_and_invalid_sender_fail_closed` — verifies `senderId == 0`, `senderId > 48-bit`, and exhaustion at `kMaxNonceCounter` (`COUNTER_EXHAUSTED`) fail closed.
7. `test_concurrent_allocation_produces_zero_duplicate_nonces` — runs 4 concurrent OS threads × 250 allocations across 8-counter block boundaries (1,000 total IVs, 1,000 unique IVs).

---

## 9. Exact Test and Build Results (Sequential Execution)

*(Note: Host environment had `VSCODE_CWD` pointing to the IDE binary folder; `PLATFORMIO_SRC_DIR` was explicitly set to `C:\Users\panka\OneDrive\Desktop\MSCB` for sequential runs.)*

### Native Unit & Security Tests (`pio test -e native`)
- **Exit Code:** `0`
- **Total Suites:** `6 / 6` PASSED (`31 / 31` test cases passed, `0` failed, `31.284s`):
  - `native:test_phase1`: `5 / 5` (`5.204s`)
  - `native:test_phase2`: `4 / 4` (`3.979s`)
  - `native:test_phase3`: `4 / 4` (`6.879s`)
  - `native:test_phase4`: `4 / 4` (`3.574s`)
  - `native:test_phase5`: `7 / 7` (`7.955s`)
  - `native:test_security_nonce`: `7 / 7` (`3.692s`)

### Gateway Firmware Build (`pio run -e gateway_esp32s3`)
- **Exit Code:** `0` (`SUCCESS`, `00:03:46.950`)
- **Errors:** `0` | **Warnings:** `1` pre-existing GCC 14 `-Warray-bounds=` in `shared/src/link_quality.cpp:251`
- **RAM Usage:** `15.3%` (`50,024 / 327,680` bytes)
- **Flash Usage:** `36.7%` (`1,228,301 / 3,342,336` bytes)
- **Binaries:**
  - `C:\Users\panka\OneDrive\Desktop\MSCB\.pio\build\gateway_esp32s3\firmware.bin` (`1,252,736` bytes)
  - `C:\Users\panka\OneDrive\Desktop\MSCB\.pio\build\gateway_esp32s3\firmware.elf` (`18,899,912` bytes)

### Pole Firmware Build (`pio run -e pole_esp32`)
- **Exit Code:** `0` (`SUCCESS`, `00:01:50.532`)
- **Errors:** `0` | **Warnings:** `1` pre-existing GCC 14 `-Warray-bounds=` in `shared/src/link_quality.cpp:251`
- **RAM Usage:** `7.0%` (`22,860 / 327,680` bytes)
- **Flash Usage:** `26.8%` (`351,824 / 1,310,720` bytes)
- **Binaries:**
  - `C:\Users\panka\OneDrive\Desktop\MSCB\.pio\build\pole_esp32\firmware.bin` (`362,304` bytes)
  - `C:\Users\panka\OneDrive\Desktop\MSCB\.pio\build\pole_esp32\firmware.elf` (`8,130,472` bytes)

---

## 10. Security Guarantees Established (Within Code & Host-Verified Scope)

1. All 7 encrypted message types on Gateway and Pole allocate 96-bit AES-GCM IVs exclusively from one thread-safe, fail-closed `NonceManager`.
2. 48-bit sender IDs prevent lower-32-bit MAC collisions across Gateway (`1`) and Poles (`>= 2`).
3. Two-slot CRC32-checked block reservation with NVS readback verification prevents counter reuse across reboots and power failures.
4. Missing, corrupted, readback-mismatched, write-failed, key-mismatched, invalid-sender, and overflowed states all fail closed without plaintext fallback or fake acknowledgments.
5. Re-provisioning the same AES key cannot reset the counter; only rotating to a genuinely new key creates a new nonce namespace.
6. Repair 01 NVS fixes and Repair 01A `OTA_VERIFY_ACK` / `ota_psess` behavior remain intact and pass all Phase 1–5 regression tests.

---

## 11. Remaining Risks and Blockers

1. **Physical Hardware & Flash Verification Pending:** No physical ESP32-S3 or ESP32 boards were flashed; real ESP-IDF NVS power-loss behavior and live multi-hop encrypted RF traffic remain unverified on hardware.
2. **Pre-Shared Key Operational Discipline:** Gateway and all Poles share the same pre-shared AES-128 key; key rotation via `SET_MESH_KEY <new32hex>` must be applied consistently to Gateway and all Poles, and a device factory-erased (`nvs_flash_erase`) must be provisioned with a **fresh, unused** AES-128 key (never re-provisioned with an already-used key after full NVS wipe).
3. **Unresolved Project Hardware/Deferred Items:**
   - Gateway ESP32-S3 LoRa pin conflict (`GPIO 19` / `GPIO 23`) awaiting owner wiring approval (`GATEWAY_LORA_PIN_PROPOSAL.md`).
   - Pole relay polarity confirmation and ZMPT101B calibration pending bench hardware.
   - Pole `esp_ota_mark_app_valid_cancel_rollback()` timing in `pole/src/main.cpp` and OTA chunk pacing/recovery remain deferred to their scheduled repair phases.

---

## 12. Hardware & Git Safety Confirmation

- **No physical ESP32/ESP32-S3 hardware was flashed.**
- **No `git commit` or `git push` was performed.**
- **All prior uncommitted changes from Repair 01 and Repair 01A were preserved.**
