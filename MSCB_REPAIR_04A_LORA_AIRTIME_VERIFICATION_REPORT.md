# MSCB — REPAIR 04A: LORA AIRTIME CONFIGURATION VERIFICATION & PACING CORRECTION REPORT

**Date:** 2026-12-06  
**Repository:** `C:\Users\panka\OneDrive\Desktop\MSCB`  
**Branch:** `main` (uncommitted working tree preserving Repairs 01, 01A, 02, 03, 04, and 04A)  
**Hardware Flashing:** NOT PERFORMED (strictly prohibited)  
**Commit / Push:** NOT PERFORMED  

---

## 1. Original Airtime Discrepancy Resolution

Repair 04 reported LoRa OTA packet airtimes of `165` ms (`OTA_STATUS`), `216` ms (1-hop `OTA_CHUNK`), `236` ms (3-hop `OTA_CHUNK`), and `298` ms (8-hop `OTA_CHUNK`), which match **SF7, BW 125 kHz, CR 4/5**, whereas an external hardware note also mentioned **SF10, BW 125 kHz, CR 4/5**.

Source-level audit across the entire repository (`gateway/`, `pole/`, `shared/`, `test/`, `platformio.ini`, `docs/`, and `.pio/libdeps/*/LoRa/src/LoRa.cpp`) confirms:

- Both Gateway and Pole firmware **actually configure `SF7`, `BW 125 kHz`, `CR 4/5`** from [lora_radio_config.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/lora_radio_config.h).
- `SF10` does **not** appear anywhere in the MSCB source code or repository configuration.
- Therefore, Repair 04's SF7 airtimes (`165`–`298` ms) were consistent with the actual runtime SX1278 settings, **not** an SF10 mismatch.
- However, the audit uncovered five concrete implementation defects in the calculator and configuration wiring that Repair 04A resolved without altering any agreed RF parameters:
  1. `calculateLoRaAirtimeMs()` in [ota_protocol.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/ota_protocol.h) used hardcoded literal defaults (`sf = 7`, `bandwidthHz = 125000L`, `codingRateDenom = 5`, `preambleSymbols = 8`, `implicitHeader = false`, `crcEnabled = true`) instead of referencing [lora_radio_config.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/lora_radio_config.h).
  2. Preamble length (`8` symbols) and header mode (`explicit`) were implicit SX1278 / `sandeepmistry/LoRa` library defaults rather than explicit fields in `lora_radio_config.h`, and `LoRa.setPreambleLength()` was not called during radio init.
  3. `calculateLoRaAirtimeMs()` returned `300` instead of rejecting invalid SF/BW inputs, silently coerced invalid coding rates (`< 5` or `> 8`) to `CR 4/5`, lacked SX1278 255-byte FIFO overflow protection (`int32_t` truncation risk on large `size_t`), and used `+ 0.999` floating-point rounding instead of exact ceiling integer arithmetic.
  4. `calculateOtaPacketPacingMs()` added `45 * hops` on top of `0` if `calculateLoRaAirtimeMs()` failed, rather than propagating `0` rejection.
  5. Radio TX pacing deadlines (`nextRadioTxAllowedMs_`, `nextOtaTxAllowedMs_`, `gNextTxAllowedMs`) were duplicated inline across `gateway_mesh.cpp` and `pole/src/main.cpp` and not directly exercisable as a shared unit in native tests.

---

## 2. Actual Gateway & Pole Radio Settings (Source Evidence)

Both Gateway ([lora_radio.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/lora_radio.cpp#L45-L65)) and Pole ([main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp#L353-L377)) consume `mscb::lora::kActiveRadioConfig` from [lora_radio_config.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/lora_radio_config.h#L17-L47) and use `sandeepmistry/LoRa @ ^0.8.0` ([LoRa.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/.pio/libdeps/gateway_esp32s3/LoRa/src/LoRa.cpp)). No subsequent radio reconfiguration exists anywhere in the codebase.

| Parameter | Gateway actual value | Pole actual value | Source location |
|---|---|---|---|
| Frequency | `433000000L` Hz (`433 MHz`) | `433000000L` Hz (`433 MHz`) | [lora_radio_config.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/lora_radio_config.h#L17), [lora_radio.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/lora_radio.cpp#L47), [main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp#L360) |
| Spreading Factor | `7` (`SF7`) | `7` (`SF7`) | [lora_radio_config.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/lora_radio_config.h#L18), [lora_radio.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/lora_radio.cpp#L53), [main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp#L365) |
| Bandwidth | `125000L` Hz (`125 kHz`) | `125000L` Hz (`125 kHz`) | [lora_radio_config.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/lora_radio_config.h#L19), [lora_radio.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/lora_radio.cpp#L54), [main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp#L366) |
| Coding Rate | `4/5` (`codingRateDenom = 5`) | `4/5` (`codingRateDenom = 5`) | [lora_radio_config.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/lora_radio_config.h#L20), [lora_radio.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/lora_radio.cpp#L55), [main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp#L367) |
| Preamble length | `8` symbols (SX1278 reset default; now also set explicitly) | `8` symbols (SX1278 reset default; now also set explicitly) | [lora_radio_config.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/lora_radio_config.h#L25), [lora_radio.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/lora_radio.cpp#L56), [main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp#L368) |
| Header mode | Explicit header (`implicitHeader = false`) | Explicit header (`implicitHeader = false`) | [lora_radio_config.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/lora_radio_config.h#L26), [LoRa.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/.pio/libdeps/gateway_esp32s3/LoRa/src/LoRa.cpp#L174) (`beginPacket()` / `receive()` / `parsePacket()` call `explicitHeaderMode()`) |
| CRC | Enabled (`true`) | Enabled (`true`) | [lora_radio_config.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/lora_radio_config.h#L24), [lora_radio.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/lora_radio.cpp#L60), [main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp#L372) |
| Low data rate optimization | Disabled (`DE = 0`, $T_{\text{sym}} = 1.024\text{ ms} < 16\text{ ms}$) | Disabled (`DE = 0`, $T_{\text{sym}} = 1.024\text{ ms} < 16\text{ ms}$) | [LoRa.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/.pio/libdeps/gateway_esp32s3/LoRa/src/LoRa.cpp#L548-L559) (`setLdoFlag()`), [lora_radio_config.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/lora_radio_config.h#L40-L44) |
| TX power | `20` dBm (`PA_BOOST`, `PA_DAC = 0x87`, `OCP = 140 mA`) | `20` dBm (`PA_BOOST`, `PA_DAC = 0x87`, `OCP = 140 mA`) | [lora_radio_config.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/lora_radio_config.h#L22), [lora_radio.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/lora_radio.cpp#L57), [main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp#L369), [LoRa.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/.pio/libdeps/gateway_esp32s3/LoRa/src/LoRa.cpp#L438-L459) |
| Sync word | `0x12` | `0x12` | [lora_radio_config.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/lora_radio_config.h#L23), [lora_radio.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/lora_radio.cpp#L58), [main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp#L370) |

---

## 3. Gateway / Pole Compatibility Assessment

Gateway and Pole use **100% identical and compatible** LoRa RF modulation, framing, sync word, CRC, and header settings sourced from `mscb::lora::kActiveRadioConfig`. No mismatch exists between Gateway and Pole modulation settings.

---

## 4. Airtime Formula and Assumptions

Implemented in `calculateLoRaAirtimeMs()` ([ota_protocol.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/ota_protocol.cpp#L539-L580)) using the Semtech SX1276/SX1278 datasheet time-on-air equations with exact 64-bit integer ceiling arithmetic (zero floating-point rounding drift):

1. **Validation & Bounds:**
   - Rejects (`returns 0`) if `wirePacketBytes > 255` (SX1278 hardware FIFO limit), `sf < 6 || sf > 12`, `codingRateDenom < 5 || codingRateDenom > 8`, `preambleSymbols == 0`, or `bandwidthHz` is not a valid SX1278 bandwidth (`7800, 10400, 15600, 20800, 31250, 41700, 62500, 125000, 250000, 500000` Hz).
   - Accepts `wirePacketBytes == 0` as a valid 0-byte frame (`26` ms at active SF7/BW125/CR4-5 config).
2. **Symbol Duration & LDRO:**
   - $T_{\text{sym}} = 2^{\text{SF}} / \text{BW}$. At SF7, BW 125 kHz: $T_{\text{sym}} = 128 / 125000 = 1.024\text{ ms}$.
   - LDRO flag $\text{DE} = 1$ iff $2^{\text{SF}} \cdot 1000 \ge 16 \cdot \text{BW}$ ($T_{\text{sym}} \ge 16\text{ ms}$). For SF7 and SF10 at BW 125 kHz, $\text{DE} = 0$.
3. **Payload & Total Duration:**
   - $\text{CR} = \text{codingRateDenom} - 4 \in [1, 4]$, $\text{IH} \in \{0, 1\}$, $\text{CRC} \in \{0, 1\}$.
   - $\text{payloadBlocks} = \max\left(\left\lceil \frac{8 \cdot \text{PL} - 4 \cdot \text{SF} + 28 + 16 \cdot \text{CRC} - 20 \cdot \text{IH}}{4 \cdot (\text{SF} - 2 \cdot \text{DE})} \right\rceil, 0\right)$
   - $N_{\text{payload}} = 8 + \text{payloadBlocks} \cdot (\text{CR} + 4)$
   - Total quarter-symbols $Q = 4 \cdot N_{\text{preamble}} + 17 + 4 \cdot N_{\text{payload}}$ (representing $N_{\text{preamble}} + 4.25 + N_{\text{payload}}$ symbols).
   - Exact ceiling milliseconds: $\left\lceil \frac{Q \cdot 2^{\text{SF}} \cdot 1000}{4 \cdot \text{BW}} \right\rceil$.

---

## 5. Actual Packet-Size Breakdown (Measured via Serialization)

Wire framing layers (`mesh_protocol.cpp`, `ota_protocol.cpp`):
- **MeshPacket wire framing:** `43` B header (`kPacketHeaderBytes`) + `payloadLen` + `2` B CRC-16-CCITT (`kPacketCrcBytes`) = **`45 + payloadLen`** bytes passed to `LoRa.write()` (`LoraRadio::sendFrame()` / `pole/src/main.cpp`).
- **Downstream `RouteEnvelope` (`wrapRouteEnvelope()`):** `3` B (`routeLen`, `routeCursor`, `innerLen`) + `8 * H` B hop list + `innerLen` (`11` B overhead for 1 hop, `27` B for 3 hops, `67` B for 8 hops). Intermediate hops forward the identical packet size.
- **Upstream `OTA_STATUS`:** Sent directly via `nextHopId = primaryParentId` without `RouteEnvelope` (`0` B route envelope overhead); wire length is `93` B for any hop count (`1`, `3`, or `8`).
- **AES-128-GCM (`OTA_META`, `OTA_STATUS`, `OTA_VERIFY_ACK`):** `12` B nonce/IV (`kGcmIvBytes`) + plaintext + `16` B GCM tag (`kGcmTagBytes`) = `28` B security overhead. `OTA_CHUNK` carries `9` B `OtaChunkWire` header (`sessionId(4) + chunkIndex(2) + dataLen(1) + chunkCrc16(2)`) + up to `64` B firmware slice (`73` B total).

| Packet type | Hop count | Application bytes | Mesh/security overhead | Actual radio payload bytes |
|---|---:|---:|---:|---:|
| `OTA_STATUS` (`META_ACK`) | 1 | 20 B (`OtaStatusPlain`) | 28 B AES-GCM + 45 B Mesh hdr/CRC | **93 B** |
| `OTA_CHUNK` (64 B slice) | 1 | 64 B firmware + 9 B chunk hdr (`73` B) | 11 B RouteEnv + 45 B Mesh hdr/CRC | **129 B** |
| `OTA_CHUNK` (64 B slice) | 3 | 64 B firmware + 9 B chunk hdr (`73` B) | 27 B RouteEnv + 45 B Mesh hdr/CRC | **145 B** |
| `OTA_CHUNK` (64 B slice) | 8 | 64 B firmware + 9 B chunk hdr (`73` B) | 67 B RouteEnv + 45 B Mesh hdr/CRC | **185 B** |
| Missing request (`MISSING_CHUNK_REQ`) | 1 / 3 / 8 | 20 B (`OtaStatusPlain`) | 28 B AES-GCM + 45 B Mesh hdr/CRC | **93 B** |
| Chunk ACK (`CHUNK_ACK`) | 1 / 3 / 8 | 20 B (`OtaStatusPlain`) | 28 B AES-GCM + 45 B Mesh hdr/CRC | **93 B** |
| `READY_TO_REBOOT` | 1 / 3 / 8 | 20 B (`OtaStatusPlain`) | 28 B AES-GCM + 45 B Mesh hdr/CRC | **93 B** |
| `OTA_META` | 1 / 3 / 8 | 51 B (`OtaMetaPlain`) | 28 B AES-GCM + 11/27/67 B RouteEnv + 45 B Mesh hdr/CRC | **135 / 151 / 191 B** |
| `OTA_VERIFY_ACK` | 1 / 3 / 8 | 13 B (`OtaVerifyAckPlain`) | 28 B AES-GCM + 11/27/67 B RouteEnv + 45 B Mesh hdr/CRC | **97 / 113 / 153 B** |

---

## 6. Before / After Airtime & Pacing Values (SF7, BW 125 kHz, CR 4/5)

| Packet | Wire bytes | Exact Semtech airtime | Pre-Repair 04 pacing | Repair 04 airtime | Repair 04A verified airtime | Repair 04A post-TX OTA pacing (`calculateOtaPacketPacingMs`) |
|---|---:|---:|---:|---:|---:|---:|
| `OTA_STATUS` (all subtypes) | 93 B | 164.096 ms | N/A (unpaced Pole loop) | 165 ms | **165 ms** | N/A (Pole guard: `165 + 25 = 190` ms) |
| `OTA_VERIFY_ACK` (1-hop) | 97 B | 169.216 ms | N/A | N/A | **170 ms** | Gateway global guard: `170 + 20 = 190` ms |
| `OTA_CHUNK` (1-hop) | 129 B | 215.296 ms | 90 ms fixed | 216 ms | **216 ms** | `216 * 1 + 45 * 1 =` **261 ms** |
| `OTA_META` (1-hop) | 135 B | 225.536 ms | 90 ms fixed | 226 ms | **226 ms** | `max(271, 1200) =` **1200 ms** |
| `OTA_CHUNK` (3-hop) | 145 B | 235.776 ms | 90 ms fixed | 236 ms | **236 ms** | `236 * 3 + 45 * 3 =` **843 ms** |
| `OTA_META` (3-hop) | 151 B | 246.016 ms | 90 ms fixed | 247 ms | **247 ms** | `max(876, 1200) =` **1200 ms** |
| `OTA_CHUNK` (8-hop) | 185 B | 297.216 ms | 90 ms fixed | 298 ms | **298 ms** | `298 * 3 + 45 * 8 =` **1254 ms** |
| `OTA_META` (8-hop) | 191 B | 307.456 ms | 90 ms fixed | 308 ms | **308 ms** | **1284 ms** |

*SF10 BW 125 kHz CR 4/5 reference vectors (verified in unit tests only; not used by firmware):* `93 B` = `945 ms` (`944.128 ms`), `129 B` = `1231 ms` (`1230.848 ms`), `145 B` = `1395 ms` (`1394.688 ms`), `185 B` = `1723 ms` (`1722.368 ms`).

---

## 7. Scheduler, `endPacket()`, and Guard-Time Findings

1. **`LoRa.endPacket()` semantics ([LoRa.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/.pio/libdeps/gateway_esp32s3/LoRa/src/LoRa.cpp#L184-L203)):**
   - Default `async = false` is **blocking**: it switches the SX1278 to `MODE_TX`, busy-waits (`yield()`) until `IRQ_TX_DONE_MASK` asserts, clears the IRQ, and returns `1`.
   - Returning `1` confirms **local SX1278 transmission completion only**, never destination reception or ACK. Both Gateway ([lora_radio.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/lora_radio.cpp#L113)) and Pole ([main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp#L562)) immediately call `LoRa.receive()` to return to `MODE_RX_CONTINUOUS`.
2. **Global Radio Serialization & RX Window Preservation (`RadioTxPacer`):**
   - Because `LoRa.endPacket()` blocks during local TX, `txDoneMs = millis()` at completion is already `t_start + airMs`.
   - **Gateway (`kDefaultGatewayGuardMs = 20 ms`):** `onRadioTxComplete()` sets `nextRadioTxAllowedMs_ = txDoneMs + airMs + 20`. This enforces an RX listening / turnaround window after every transmission (`GATEWAY_BEACON`, `RELAY_CMD`, `ROUTE_ASSIGN`, `TIME_SYNC_RESP`, `OTA_VERIFY_ACK`, `OTA_META`, `OTA_CHUNK`) so peer ACKs (`165` ms) or repeater forwards can be received before Gateway beacons, commands, or OTA packets transmit again.
   - **Gateway OTA pacing (`onOtaTxComplete()`):** Sets `nextOtaTxAllowedMs_ = txDoneMs + calculateOtaPacketPacingMs(wireLen, routeHops)` (with `1200` ms floor for `OTA_META`), and `canTransmitOta()` requires **both** the global `nextRadioTxAllowedMs_` and `nextOtaTxAllowedMs_` to be satisfied.
   - **Pole (`kDefaultPoleGuardMs = 25 ms`):** `pole/src/main.cpp` pops at most one queued packet per `loop()` iteration when `gTxPacer.canTransmitRadio(millis())` is true and applies `airMs + 25` ms RX listening / turnaround window after `LoRa.receive()`, preventing tight TX bursts and preserving RX windows for downstream chunks and upstream ACKs.
   - **Gateway RX-before-TX ordering:** `GatewayMesh::poll()` drains all `radio_.receiveFrame()` packets before evaluating beacons, commands, or `drivePoleOtaCampaign()`.

---

## 8. Source Changes and Reasons

- [lora_radio_config.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/lora_radio_config.h): Added `kPreambleSymbols = 8`, `kImplicitHeader = false`, `kMaxRadioPayloadBytes = 255`, `struct LoRaRadioConfig`, and `kActiveRadioConfig` as the single authoritative RF configuration (without changing any RF values).
- [ota_protocol.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/include/ota_protocol.h) & [ota_protocol.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/shared/src/ota_protocol.cpp):
  - Bound `calculateLoRaAirtimeMs()` and `calculateOtaPacketPacingMs()` defaults to `lora_radio_config.h` (`kActiveRadioConfig`).
  - Replaced `300` fallback, silent CR clamping, `int32_t` truncation, and `+ 0.999` rounding with strict validation (`0` return on invalid SF/BW/CR/preamble or `wirePacketBytes > 255`) and exact 64-bit integer ceiling arithmetic.
  - Added `isValidLoRaRadioConfig()` and `RadioTxPacer` shared scheduler class.
- [lora_radio.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/lora_radio.cpp): Initialized Gateway SX1278 from `lora::kActiveRadioConfig` including explicit `LoRa.setPreambleLength(rf.preambleSymbols)`.
- [gateway_mesh.h](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/include/gateway_mesh.h) & [gateway_mesh.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/gateway/src/gateway_mesh.cpp): Integrated `ota::RadioTxPacer` so all Gateway TX paths update the global radio gate and OTA/beacon/command scheduling shares one unified pacer.
- [main.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/pole/src/main.cpp): Initialized Pole SX1278 from `mscb::lora::kActiveRadioConfig` (including explicit `LoRa.setPreambleLength(rf.preambleSymbols)`) and replaced inline `gNextTxAllowedMs` with `mscb::ota::RadioTxPacer`.
- [test_ota_chunk_reliability.cpp](file:///c:/Users/panka/OneDrive/Desktop/MSCB/test/test_ota_chunk_reliability/test_ota_chunk_reliability.cpp): Added `test_lora_radio_config_airtime_vectors_and_packet_sizes` and `test_radio_tx_pacer_and_ota_scheduler_deadlines`.

---

## 9. Test Cases and Exact Results (`pio test -e native`)

Executed sequentially with `PLATFORMIO_SRC_DIR=C:\Users\panka\OneDrive\Desktop\MSCB`:
- **Test Suites:** `8 / 8 PASSED`
- **Total Test Cases:** `43 / 43 PASSED` (`0 failed`, `0 skipped`, duration `00:01:11.801`):
  - `native:test_ota_boot_validation`: `6 / 6` PASSED (`00:00:11.981`)
  - `native:test_ota_chunk_reliability`: `6 / 6` PASSED (`00:00:11.335`)
  - `native:test_phase1`: `5 / 5` PASSED (`00:00:09.433`)
  - `native:test_phase2`: `4 / 4` PASSED (`00:00:12.631`)
  - `native:test_phase3`: `4 / 4` PASSED (`00:00:06.795`)
  - `native:test_phase4`: `4 / 4` PASSED (`00:00:10.673`)
  - `native:test_phase5`: `7 / 7` PASSED (`00:00:04.379`)
  - `native:test_security_nonce`: `7 / 7` PASSED (`00:00:04.573`)

---

## 10. Gateway & Pole Build Results, Memory Usage & Artifacts

### Gateway Build (`pio run -e gateway_esp32s3`)
- **Result:** `SUCCESS` (`00:01:19.705`, `0` errors, `0` warnings)
- **RAM:** `15.3%` (`50216` / `327680` bytes)
- **Flash:** `37.0%` (`1238205` / `3342336` bytes)
- **Firmware Binary:** `.pio\build\gateway_esp32s3\firmware.bin` (`1263360` bytes), `.pio\build\gateway_esp32s3\firmware.elf` (`19171368` bytes)

### Pole Build (`pio run -e pole_esp32`)
- **Result:** `SUCCESS` (`00:00:34.307`, `0` errors, `0` warnings)
- **RAM:** `7.0%` (`23052` / `327680` bytes)
- **Flash:** `27.5%` (`361056` / `1310720` bytes)
- **Firmware Binary:** `.pio\build\pole_esp32\firmware.bin` (`372256` bytes), `.pio\build\pole_esp32\firmware.elf` (`8353196` bytes)

### Configuration & Git Hygiene
- `git diff platformio.ini`: empty (`platformio.ini` unmodified)
- `git diff --check`: exited `0`

---

## 11. Unresolved Hardware & Configuration Blockers

- **Pre-Existing Gateway LoRa Pin Conflict:** Gateway supplied pins (`MISO=GPIO19`, `MOSI=GPIO23`) remain preserved verbatim and flagged by `validateGatewayLoraPins()` on ESP32-S3 ([GATEWAY_LORA_PIN_PROPOSAL.md](file:///c:/Users/panka/OneDrive/Desktop/MSCB/GATEWAY_LORA_PIN_PROPOSAL.md)).
- **Hardware / RF Verification:** No live SX1278 RF transmission or ESP32/ESP32-S3 OTA flashing was performed. Note that while the source code unambiguously uses **SF7, BW 125 kHz, CR 4/5**, if physical deployment range requires SF10 instead of SF7, changing `kSpreadingFactor` requires explicit owner approval in a separate change.

---

## 12. Explicit Safety Confirmations

- **RF settings unchanged:** Confirmed — `433 MHz`, `SF7`, `BW 125 kHz`, `CR 4/5`, `20 dBm`, `Sync 0x12`, `CRC ON`, `Explicit Header`, `Preamble 8` remain unchanged.
- **No hardware flashed:** Confirmed — zero hardware flashing commands were run.
- **No commit or push performed:** Confirmed — all prior repairs (`01`, `01A`, `02`, `03`, `04`) and Repair `04A` remain uncommitted in the local working tree.
