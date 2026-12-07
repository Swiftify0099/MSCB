# MSCB — Mesh AES-128 Key Provisioning & Fingerprint Verification Guide

> **Security Policy**
> - Never commit any real AES-128 key, Wi-Fi password, or Telegram token into Git.
> - All devices in the mesh (**Gateway**, **Pole 1**, **Pole 2**, and any future Poles) must be provisioned with the **same fresh 128-bit (32 hex character) AES-GCM key** stored in each device's local NVS flash.
> - **Credential Rotation Notice:** Any key, Wi-Fi password, or Telegram bot token previously committed to public Git history is permanently exposed in repository history. Rotate all previously exposed credentials and provision freshly generated values on every device.
> - Never share the AES key over LoRa or paste real keys into issues, logs, or documentation.

---

## 1. Generate a Fresh Secure 128-Bit AES Key Outside the Repository

Generate 16 cryptographically random bytes (32 hexadecimal characters) in an offline terminal outside the MSCB repository:

### Option A — PowerShell (.NET CSPRNG on Windows)
```powershell
$bytes = New-Object byte[] 16
[System.Security.Cryptography.RandomNumberGenerator]::Create().GetBytes($bytes)
($bytes | ForEach-Object { $_.ToString("X2") }) -join ""
```

### Option B — OpenSSL
```bash
openssl rand -hex 16
```

### Option C — Python (`secrets`)
```bash
python -c "import secrets; print(secrets.token_hex(16).upper())"
```

Keep the resulting 32-character hex string `<YOUR_32_HEX_KEY>` in a secure password manager or offline note (not inside this repository).

---

## 2. Open Gateway Serial Monitor

1. Connect the **Gateway (ESP32-S3)** over USB to your PC (use the UART0 Type-C port when `USB CDC On Boot` is `Disabled`).
2. Open **Arduino IDE → Tools → Port** and select the Gateway's `COMx` port.
3. Open **Tools → Serial Monitor** (`Ctrl+Shift+M`).
4. Set baud rate to **`115200`** and line ending to **`Newline`** (`\n`).
5. Press the **RST/EN** button once to confirm you see the Gateway boot banner (`MSCB Smart Street Light Gateway`).

---

## 3. Provision Gateway

In the Gateway Serial Monitor input box, send:

```text
SET_MESH_KEY <YOUR_32_HEX_KEY>
```

Expected confirmation on Serial Monitor (actual key is never printed):

```text
[Provision] AES-128 Mesh Key saved to NVS (redacted): KEY_PRESENT KEY_FINGERPRINT=<16_HEX_FP> NONCE_MANAGER_READY NONCE_FAILURE_REASON=NONE
```

*(If provisioning Gateway for the first time, also provision Wi-Fi and Telegram over Serial using `SET_WIFI <ssid>|<pass>`, `SET_TOKEN <token>`, and `SET_ADMIN <chat_id>`, or use local gitignored `secrets.h`.)*

Note down the Gateway's 16-character **`KEY_FINGERPRINT`** value (`<16_HEX_FP>`).

---

## 4. Open Pole 1 Serial Monitor

*(Example: Pole दवाखाना चौक — Hardware ID `F8E8E5FE8CE0`)*

1. Disconnect or note the Gateway COM port, then connect **Pole 1 (ESP32 DevKit)** via USB.
2. Select Pole 1's `COMx` port in **Tools → Port**.
3. Open Serial Monitor at **`115200` baud**, line ending **`Newline`**.
4. Tap **RST/EN** to verify the Pole 1 boot banner and Hardware ID.

---

## 5. Provision Pole 1

In Pole 1's Serial Monitor, send the **exact same 32-hex key**:

```text
SET_MESH_KEY <YOUR_32_HEX_KEY>
```

Expected confirmation:

```text
[PoleSec] KEY_PRESENT KEY_FINGERPRINT=<16_HEX_FP> NONCE_MANAGER_READY NONCE_FAILURE_REASON=NONE (saved to NVS, key redacted)
```

Verify that Pole 1's `KEY_FINGERPRINT` matches the Gateway's `KEY_FINGERPRINT`.

---

## 6. Open Pole 2 Serial Monitor

*(Example: Pole Chandoli vasaht — Hardware ID `50D3F8F57630`)*

1. Connect **Pole 2 (ESP32 DevKit)** via USB.
2. Select Pole 2's `COMx` port in **Tools → Port**.
3. Open Serial Monitor at **`115200` baud**, line ending **`Newline`**.
4. Tap **RST/EN** to verify the Pole 2 boot banner and Hardware ID.

---

## 7. Provision Pole 2

In Pole 2's Serial Monitor, send the **exact same 32-hex key**:

```text
SET_MESH_KEY <YOUR_32_HEX_KEY>
```

Expected confirmation:

```text
[PoleSec] KEY_PRESENT KEY_FINGERPRINT=<16_HEX_FP> NONCE_MANAGER_READY NONCE_FAILURE_REASON=NONE (saved to NVS, key redacted)
```

---

## 8. Run `SHOW_CONFIG` (and `SHOW_RELAY_DIAG`) on All Three Devices

On **Gateway**, **Pole 1**, and **Pole 2** Serial Monitors (at `115200` baud, `Newline`), send:

```text
SHOW_CONFIG
```

For deeper relay command and ACK path counters, also send:

```text
SHOW_RELAY_DIAG
```

Verify all three devices show:
- `KEY_PRESENT` (never `KEY_MISSING`)
- `KEY_FINGERPRINT=<16_HEX_FP>`
- `NONCE_MANAGER_READY` (never `NONCE_MANAGER_FAILED`)
- `NONCE_FAILURE_REASON=NONE`

---

## 9. Compare Fingerprints

- `KEY_FINGERPRINT` is computed from the shared SHA-256 digest (`"MSCB-MESH-KEY-ID-V1" || AES_KEY`, first 8 bytes as 16 uppercase hex characters).
- **Pass rule:** Gateway `KEY_FINGERPRINT`, Pole 1 `KEY_FINGERPRINT`, and Pole 2 `KEY_FINGERPRINT` must be **character-for-character identical** (16 hex chars, not `NONE`).
- **Mismatch rule:** If any device shows a different 16-hex fingerprint or `NONE`, encrypted `RELAY_CMD` / `RELAY_ACK` packets will fail AES-128-GCM authentication (`AES_GCM_AUTH_FAILED`) and be rejected silently without plaintext fallback. Re-provision that device with the exact matching 32-hex key.

---

## 10. Reboot and Verify NVS Persistence

On each device (**Gateway**, **Pole 1**, **Pole 2**):

1. Press **RST/EN** (or power-cycle via USB).
2. Confirm the boot log prints:
   - Gateway: `[MeshSec] KEY_PRESENT KEY_FINGERPRINT=<16_HEX_FP> NONCE_MANAGER_READY NONCE_FAILURE_REASON=NONE`
   - Pole 1 & Pole 2: `[PoleSec] KEY_PRESENT KEY_FINGERPRINT=<16_HEX_FP> NONCE_MANAGER_READY NONCE_FAILURE_REASON=NONE`
3. Run `SHOW_CONFIG` again after reboot and confirm:
   - `KEY_PRESENT` remains set
   - `KEY_FINGERPRINT` is unchanged
   - `NONCE_MANAGER_READY` and `NONCE_FAILURE_REASON=NONE`
   - Gateway retains sender identity (`GATEWAY` / `1`), and each Pole retains its own hardware MAC identity (`F8E8E5FE8CE0`, `50D3F8F57630`) and device-specific nonce namespace (`mscb_gw_nonce` vs `mscb_pl_nonce`).

---

## 11. What to Do When `NonceManager` Reports Failure

`NonceManager` is **fail-closed** to prevent AES-GCM nonce/IV reuse across reboots or key mismatches. If `SHOW_CONFIG` reports `NONCE_MANAGER_FAILED`, check `NONCE_FAILURE_REASON`:

| `NONCE_FAILURE_REASON` | Meaning | Safe Recovery Action |
|---|---|---|
| `KEY_MISSING` | No 32-hex key is stored in NVS. | Run `SET_MESH_KEY <YOUR_32_HEX_KEY>`. |
| `CORRUPT_KEY_IN_NVS` | Stored `mesh_key` string in NVS is malformed/corrupted. | Run `SET_MESH_KEY <YOUR_FRESH_32_HEX_KEY>`. |
| `SAME_KEY_REPROVISION_BLOCKED` | You attempted to re-provision the **same** key while its persistent nonce counter state in NVS (`mscb_gw_nonce` / `mscb_pl_nonce`) was missing. Reusing the same key from counter `1` would cause catastrophic AES-GCM IV reuse. | **Generate a brand-new 32-hex key** and provision that **new key** across Gateway and all Poles (`SET_MESH_KEY <NEW_32_HEX_KEY>`). |
| `MISSING_STATE_FOR_EXISTING_KEY` | A key exists in config NVS, but its nonce high-water slots (`nc_0`/`nc_1`) are missing (e.g., partial NVS erase). | Rotate to a **brand-new 32-hex key** via `SET_MESH_KEY <NEW_32_HEX_KEY>` on all devices. |
| `KEY_IDENTITY_MISMATCH` | Config NVS key digest does not match the digest stored in `NonceManager` NVS slots. | Provision a **brand-new 32-hex key** via `SET_MESH_KEY <NEW_32_HEX_KEY>` on all devices. |
| `CORRUPT_STATE` | Both/active CRC32-protected `NonceManager` NVS slots failed integrity verification. | Rotate to a **brand-new 32-hex key** (`SET_MESH_KEY <NEW_32_HEX_KEY>`). If `CORRUPT_STATE` persists with no prior key, inspect flash health or perform a full NVS erase followed by fresh key generation and provisioning. |
| `NVS_UNAVAILABLE` / `WRITE_FAILED` / `READBACK_MISMATCH` / `NVS_WRITE_FAILED` | NVS partition could not be opened, written, or verified on readback. | Check ESP32 flash partition table (`default_8MB` for Gateway / `default` 4 MB with spiffs for Pole), power stability, and retry; do not trust a failed write. |
| `COUNTER_EXHAUSTED` | 48-bit nonce counter reached ceiling (`2^48 - 1`). | Rotate immediately to a **brand-new 32-hex key** on Gateway and all Poles. |
| `INVALID_SENDER_ID` | Hardware MAC / sender ID validation failed or did not match stored slot owner. | Check board identity / NVS integrity; re-provision a new key after confirming hardware eFuse MAC. |

---

## Note on GPIO26 Relay Polarity

Provisioning the AES-128 mesh key enables authenticated `RELAY_CMD` / `RELAY_ACK` exchanges, **but does not change relay polarity**. Until relay module polarity (`ACTIVE_LOW` vs `ACTIVE_HIGH`) is physically verified on hardware and explicitly confirmed by the owner, `POLE_RELAY_POLARITY` remains `UNCONFIRMED`, GPIO26 stays disabled, and authenticated commands return `RELAY_UNCONFIGURED` instead of `Command Timeout`.
