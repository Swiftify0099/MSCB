# MSCB LoRa Multi-Hop Mesh Topology & Registration Documentation (Phase 2)

## 1. Radio & Pin Configuration

- **LoRa RF Parameters (locked across Gateway and Poles in `shared/include/lora_radio_config.h`):**
  - Frequency: `433E6` (433 MHz)
  - Spreading Factor: `SF7`
  - Bandwidth: `125E3` (125 kHz)
  - Coding Rate: `4/5`
  - TX Power: `20 dBm`
  - Sync Word: `0x12`
  - Payload CRC: Enabled
- **Gateway Pins:** Preserved verbatim in `gateway/include/gateway_pins.h` (`NSS=5, RST=14, DIO0=2, SCK=18, MISO=19, MOSI=23`; note ESP32-S3 GPIO 23 & GPIO 19 board conflicts remain audited and reported).
- **Pole Pins:** Configurable build-time macros in `pole/include/pole_pins.h` (`POLE_LORA_NSS`, `POLE_LORA_RST`, `POLE_LORA_DIO0`, `POLE_LORA_SCK`, `POLE_LORA_MISO`, `POLE_LORA_MOSI`) defaulting to standard ESP32 DevKit VSPI pins (`5, 14, 2, 18, 19, 23`) pending bench wiring confirmation.

---

## 2. Self-Forming Multi-Hop Mesh Architecture

- **Node Identities:**
  - Gateway reserves `kGatewayNodeId = 1`.
  - Every Pole uses its factory-unique 48-bit eFuse MAC (`normalizePoleIdFromMac(ESP.getEfuseMac())`) formatted as 12 uppercase hex chars (e.g., `A4CF12345678`).
- **Packet Framing (`shared/include/mesh_protocol.h`):**
  - 43-byte little-endian header (`magic=0x4D53`, `version=2`, `msgType`, `originId`, `finalDestId`, `prevHopId`, `nextHopId`, `packetId`, `hopCount`, `maxHops=8`, `payloadLen`) + payload (up to 176 bytes) + `CRC-16/CCITT` (2 bytes).
- **Bidirectional Routing:**
  - **Upstream (`Pole -> Parent -> ... -> Gateway`):** Every Pole maintains `primaryParentId` and `backupParentId`. Upstream messages (`DISCOVERY_REPORT`, `MESH_PONG`) set `nextHopId = primaryParentId` and keep `originId` and `finalDestId = GATEWAY` intact across hops.
  - **Downstream (`Gateway -> ... -> Target Pole`):** Gateway computes the loop-free path `[Hop1, Hop2, ..., Target]` from `PoleRegistry` and wraps `ROUTE_ASSIGN` / `MESH_PING` inside a `RouteEnvelope`. Each intermediate Pole advances `routeCursor` and forwards to `hops[routeCursor]` while preserving `originId` and `finalDestId`.
  - **Destination-Only Confirmation:** Intermediate Poles forward packets when `finalDestId != selfId` and never fabricate ACKs/PONGs on behalf of the destination.
- **Duplicate & Loop Suppression:**
  - `PacketDeduplicator` maintains a 48-entry `(originId, packetId)` ring cache on every node.
  - Neighbor beacon observation rejects candidates whose `parentId == selfId` or `hopCount + 1 >= kMaxMeshHops`.
  - Upstream forwarding refuses to send back to `prevHopId`; downstream route computation checks `wouldCreateCycle` and rejects non-`ACTIVE` intermediate parents.

---

## 3. Link-Quality-Based Parent Selection & Route Recovery

Implemented in `shared/include/link_quality.h` and `shared/src/link_quality.cpp`:
- **Composite Link Score (`0..100`):** `40%` normalized RSSI (`-120..-50 dBm`) + `40%` normalized SNR (`-15..+10 dB`) + `20%` EMA packet reliability.
- **End-to-End Path Score:** Blends local hop score with upstream bottleneck `pathScore` minus `10` points per hop.
- **Anti-Flap Hysteresis:** Keeps healthy current parent unless a new candidate's `pathScore` beats it by at least `+15` points across `>= 2` consecutive beacons.
- **Backup & Recovery:** Second-best viable candidate is tracked as `backupParentId`. On beacon timeout (`15s`) or `3` consecutive TX failures, the Pole fails over to its Backup Parent and sends an updated `DISCOVERY_REPORT` so Gateway routing updates automatically.

---

## 4. Persistent Pole Registry & Telegram Flows

Stored atomically in ESP32-S3 `LittleFS` (`/mscb_poles.json`) via `PoleRegistryStore`:
- **States:** `PENDING`, `ACTIVE`, `DELETED`.
- **Automatic Discovery:** New Poles enter `PENDING` and trigger a Telegram alert with direct/indirect status, link quality, and recommended Parent. Repeated beacons update live metrics without duplicating records.
- **Telegram Registration:** Admin provides `Pole Name` (1–32 chars), `Pole Location` (1–48 chars), chooses `Parent` (paginated list with link-quality recommendation), and confirms `Approve & Activate`. Duplicate `ACTIVE` registration for the same hardware ID is blocked.
- **Delete & Controlled Restoration:** Deleting removes the Pole from Active Directory and sets state `DELETED` while preserving its identity, name, location, and parent in flash. Re-detecting a deleted physical Pole flags `redetectedAfterDelete` and alerts Telegram **without** auto-activating it; admin must explicitly choose `Restore Previous` or `Re-register (Edit)`.
