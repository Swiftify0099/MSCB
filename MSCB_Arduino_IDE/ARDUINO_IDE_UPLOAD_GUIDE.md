# MSCB — Arduino IDE Step-by-Step Build & Upload Guide

> **STOP — READ BEFORE UPLOADING**  
> **DO NOT upload firmware to hardware until all unresolved hardware blockers and board settings in [GATEWAY_BOARD_CONFIGURATION_REQUIRED.md](./GATEWAY_BOARD_CONFIGURATION_REQUIRED.md) have been inspected and approved by the owner.**  
> You **may** safely compile (**Verify** button) in Arduino IDE without connecting or flashing any board.

---

## Before You Start: Required Board Package & Libraries

### A. ESP32 Board Package (Boards Manager)
1. Open Arduino IDE → **File → Preferences** (`Ctrl+,`).
2. In **Additional Boards Manager URLs**, ensure Espressif's URL is present:
   `https://espressif.github.io/arduino-esp32/package_esp32_index.json`
3. Open **Tools → Board → Boards Manager...** (`Ctrl+Shift+B`), search **`esp32` by Espressif Systems**:
   - **Recommended (exact match to PlatformIO):** version **`3.3.12`**
   - **Also supported (if already installed, e.g., on this PC):** version **`4.0.0`** (the Arduino sketches include an automatic `psa/crypto.h` AES-128-GCM fallback for core 4.0.0 when `mbedtls/gcm.h` is absent).

### B. Required Libraries (Library Manager)
Open **Tools → Manage Libraries...** (`Ctrl+Shift+I`) and install the **exact** versions used by PlatformIO:

| Library | Author | Required Version | Needed By | Notes |
|---|---|---|---|---|
| **ArduinoJson** | Benoit Blanchon | **`6.21.6`** (PlatformIO `^6.21.5`) | Gateway | **Do not use ArduinoJson 7.x unless tested.** If `7.x` is currently installed, downgrade to **`6.21.6`** in Library Manager for exact PlatformIO parity. |
| **LoRa** | Sandeep Mistry | **`0.8.0`** | Gateway & Pole | Matches PlatformIO `@ ^0.8.0` |
| **UniversalTelegramBot** | Brian Lough (`witnessmenow`) | **`1.3.0`** | Gateway | Matches PlatformIO `@ ^1.3.0` |

> **Important Note on Old Libraries:** Do **not** rely on any legacy `MSCBShared` library in `Documents\Arduino\libraries\`. Both `MSCB_Gateway` and `MSCB_Pole` bundle all current MSCB shared and target source files inside their own `src/` folder.

### C. Build Flags (`build_opt.h`)
Both sketch folders already include a `build_opt.h` file that automatically supplies:
- `-std=gnu++17`
- `-DMSCB_PHASE=5`
- `-DMSCB_FW_VERSION=\"5.0.0-phase5\"`

You do **not** need to edit Arduino IDE's `platform.txt`.

---

## Part 1: Gateway (`ESP32-S3`) Instructions

### Step 1 — Which Folder to Open
Open the Gateway sketch folder:
`MSCB_Arduino_IDE\Gateway\MSCB_Gateway\`

*(Arduino IDE requires the folder name `MSCB_Gateway` to match `MSCB_Gateway.ino`.)*

### Step 2 — Which `.ino` File to Open
In Arduino IDE: **File → Open...** and select:
`MSCB_Arduino_IDE\Gateway\MSCB_Gateway\MSCB_Gateway.ino`

### Step 3 — Board Package
Confirm **`esp32` by Espressif Systems** (`3.3.12` recommended, or `4.0.0`) is installed in **Boards Manager**.

### Step 4 — Libraries
Confirm **ArduinoJson (`6.21.6`)**, **LoRa (`0.8.0`)**, and **UniversalTelegramBot (`1.3.0`)** are installed in **Library Manager**.

*(Optional secrets setup)*: Never hardcode credentials into source code. You can either provision Wi-Fi/Telegram/AES keys after boot over Serial, or copy `secrets.h.example` to `secrets.h` inside `MSCB_Arduino_IDE\Gateway\MSCB_Gateway\` for local-only bench testing (and never commit `secrets.h`).

### Step 5 — Which Board Settings to Select (**Unresolved — Read Carefully**)
Select **Tools → Board → esp32 → ESP32S3 Dev Module**.

> **WARNING:** Gateway `Flash Size`, `PSRAM`, and `Partition Scheme` are **NOT YET APPROVED** (`HW-01`: PlatformIO uses `N8` / no-PSRAM while physical hardware is reported as `N16R8`). Check [GATEWAY_BOARD_CONFIGURATION_REQUIRED.md](./GATEWAY_BOARD_CONFIGURATION_REQUIRED.md) before uploading.

- **For compile-only verification (provisional PlatformIO-matching settings):**
  - **USB Mode:** `Hardware CDC and JTAG`
  - **USB CDC On Boot:** `Disabled`
  - **CPU Frequency:** `240MHz (WiFi)`
  - **Flash Mode:** `QIO 80MHz`
  - **Flash Size:** `8MB (64Mb)` *(PROVISIONAL — confirm N8 vs N16 before upload)*
  - **Partition Scheme:** `8M with spiffs (3MB APP/1.5MB SPIFFS)` *(PROVISIONAL)*
  - **PSRAM:** `Disabled` *(PROVISIONAL — if physical board is `N16R8` and PSRAM is enabled, you MUST select `OPI PSRAM`, never `QSPI PSRAM`)*
  - **Arduino Runs On:** `Core 1`
  - **Events Run On:** `Core 1`
  - **Upload Mode:** `UART0 / Hardware CDC`
  - **Upload Speed:** `460800` (or `115200` if unstable)
  - **Erase All Flash Before Sketch Upload:** `Disabled`

### Step 6 — How to Choose the Gateway COM Port & USB Connector (vs Pole COM Port)
1. **Only after hardware approval**, connect a USB data cable to the **UART0 / COM** Type-C port on the DOIT Dual Type-C ESP32-S3 Gateway board (do **not** plug into the native **USB / OTG** Type-C port while **USB CDC On Boot** is `Disabled`, or Serial output will not appear on USB CDC). If your board configuration intentionally uses `USB CDC On Boot: Enabled`, then use the **USB / OTG** Type-C port instead — never change board or PSRAM settings without inspecting the physical module.
2. **Distinguish Gateway COM port from Pole COM port:** Unplug all ESP32 boards, plug in **only the Gateway** first, and open **Tools → Port** to note the Gateway `COMx` number (e.g., `COM5`, distinct from the Pole DevKit port such as `COM10`). In Windows Device Manager (*Ports (COM & LPT)*), the Gateway UART0 port appears on its dedicated USB-UART bridge (or USB Serial Device if CDC is active).
3. Select that Gateway `COMx` port in **Tools → Port**.

### Step 7 — How to Compile (Verify)
Click the **Verify** (checkmark `✓`) button in the top-left toolbar (or press `Ctrl+R`).  
Wait for `Done compiling.` and memory usage summary in the bottom **Output** pane.

### Step 8 — How to Read Compilation Errors
- Click inside the bottom **Output** panel if it is collapsed.
- Scroll to the **first** line containing `error:` or `fatal error:` (warnings such as `cc1.exe: warning: command-line option '-std=gnu++17' is valid for C++/ObjC++ but not for C` or `B111 is deprecated` in `LoRa.cpp` are harmless).
- Common causes:
  - `ArduinoJson.h: No such file or directory` / `DynamicJsonDocument` errors → Check **ArduinoJson `6.21.6`** is installed in Library Manager.
  - `LoRa.h: No such file or directory` → Install **LoRa `0.8.0`** by Sandeep Mistry.
  - `UniversalTelegramBot.h: No such file or directory` → Install **UniversalTelegramBot `1.3.0`**.
  - `mbedtls/gcm.h: No such file or directory` → You are using an outdated copy; make sure you opened `MSCB_Arduino_IDE\Gateway\MSCB_Gateway\MSCB_Gateway.ino`.

### Step 9 — How to Upload (ONLY After Hardware Approval)
1. Confirm **all** Gateway hardware blockers (`HW-01`, `HW-02`, `HW-03`, `HW-08`, `HW-09`) in [GATEWAY_BOARD_CONFIGURATION_REQUIRED.md](./GATEWAY_BOARD_CONFIGURATION_REQUIRED.md) are approved and resolved, and a 433 MHz antenna is attached before enabling radio TX.
2. Confirm the approved **Tools** settings and **Tools → Port**.
3. Click **Upload** (right-arrow `→`, or `Ctrl+U`). If the board does not enter bootloader automatically, hold **BOOT**, tap **RST/EN**, then release **BOOT**.

### Step 10 — How to Open Gateway Serial Monitor & Issue `SHOW_CONFIG`
1. Click the **Serial Monitor** magnifying-glass icon in the top-right (`Ctrl+Shift+M`) while the Gateway `COMx` port is selected.
2. Set the baud dropdown to **`115200 baud`** and the line ending dropdown to **`Newline`** or **`Both NL & CR`**.
3. Tap **RST/EN** on the Gateway board and verify the Gateway startup banner appears:
   - `MSCB Smart Street Light Gateway (5.0.0-phase5)`
   - `[GatewayId] chip_mac=... usb_mode=... usb_cdc_on_boot=... baud=115200`
   - `[GatewayBoot] gw_id=... config_store=... pole_registry=... lora=... KEY_PRESENT/KEY_MISSING KEY_FINGERPRINT=... NONCE_MANAGER_... ota_boot_state=... gw_state=...`
   - `[Gateway] Serial CLI ready at 115200 baud ...`
   *(If you instead see `Pole <ID> | MSCB Smart Street Light Pole`, you are connected to a Pole COM port, not the Gateway COM port.)*
   *(If you see no text at all on Gateway Serial Monitor, re-check: correct Type-C connector `UART0` vs `USB/OTG`, `USB Mode: Hardware CDC and JTAG`, `USB CDC On Boot: Disabled`, and `115200 baud`.)*
4. Type **`SHOW_CONFIG`** in the Serial Monitor input box and press **Enter** (or click **Send**):
   - You will see `[SerialParser] Complete command received: cmd=SHOW_CONFIG ...`, `[Provision] ...`, `[GatewayConfig] ...`, `[GatewayMeshDiag] ...`, and `[GatewayCmd] ...` even if LoRa, Wi-Fi, Telegram, or OTA boot validation is degraded/halted.
   - You can also run **`SHOW_RELAY_DIAG`** for per-Pole relay command/ACK diagnostics.

---

## Part 2: Pole (`ESP32 DevKit`) Instructions

### Step 1 — Which Folder to Open
Open the Pole sketch folder:
`MSCB_Arduino_IDE\Pole\MSCB_Pole\`

*(Arduino IDE requires the folder name `MSCB_Pole` to match `MSCB_Pole.ino`.)*

### Step 2 — Which `.ino` File to Open
In Arduino IDE: **File → Open...** and select:
`MSCB_Arduino_IDE\Pole\MSCB_Pole\MSCB_Pole.ino`

### Step 3 — Board Package
Confirm **`esp32` by Espressif Systems** (`3.3.12` recommended, or `4.0.0`) is installed in **Boards Manager**.

### Step 4 — Libraries
Confirm **LoRa (`0.8.0`)** by Sandeep Mistry is installed in **Library Manager** (`ArduinoJson` and `UniversalTelegramBot` are not needed for Pole).

*(Optional secrets setup)*: Never hardcode keys in source code. Provision the AES-128-GCM mesh key over Serial (`SET_MESH_KEY <32hex>`) after boot, or copy `pole_secrets.h.example` to `pole_secrets.h` inside `MSCB_Arduino_IDE\Pole\MSCB_Pole\` for local-only bench provisioning.

### Step 5 — Which Board Settings to Select
Select **Tools → Board → esp32 → ESP32 Dev Module**, then set:
- **CPU Frequency:** `240MHz (WiFi/BT)`
- **Flash Mode:** `QIO`
- **Flash Frequency:** `80MHz`
- **Flash Size:** `4MB (32Mb)`
- **Partition Scheme:** `Default 4MB with spiffs (1.2MB APP/1.5MB SPIFFS)` *(required for dual OTA slots + rollback)*
- **PSRAM:** `Disabled`
- **Core Debug Level:** `None`
- **Upload Speed:** `460800` (or `115200` if upload sync fails)
- **Erase All Flash Before Sketch Upload:** `Disabled`

### Step 6 — How to Choose the COM Port
1. **Only after hardware approval**, connect the ESP32 DevKit USB cable to your PC.
2. Open **Tools → Port** and select the DevKit `COMx` port (check Windows Device Manager under *Ports (COM & LPT)* if unsure).

### Step 7 — How to Compile (Verify)
Click **Verify** (`✓` or `Ctrl+R`).  
Wait for `Done compiling.` and the flash/RAM usage summary.

### Step 8 — How to Read Compilation Errors
- Scroll to the first `error:` or `fatal error:` line in the bottom **Output** pane.
- Ignore benign warnings (`-std=gnu++17` on `.c` files, `B111`/`B1000` in `LoRa.cpp`).
- If `LoRa.h: No such file or directory` appears, verify **LoRa `0.8.0`** is installed in Library Manager.

### Step 9 — How to Upload (ONLY After Hardware Approval)
1. Confirm Pole hardware blockers (`HW-04`..`HW-10`: relay disconnected or polarity/driver verified, ZMPT mains disconnected or conditioned/calibrated, RA-02 powered by `3.3V` only with 433 MHz antenna attached) are resolved per [GATEWAY_BOARD_CONFIGURATION_REQUIRED.md](./GATEWAY_BOARD_CONFIGURATION_REQUIRED.md).
2. Click **Upload** (`→` or `Ctrl+U`). Note: `POLE_LORA_DIO0` is `GPIO 2` (owner-locked Pole hardware wiring; `NSS=5, RST=14, DIO0=2, SCK=18, MISO=19, MOSI=23, Relay=26`). If `esptool` fails to connect during upload when `DIO0=GPIO 2` is wired, hold the **BOOT** button during `Connecting...` or temporarily disconnect GPIO 2 while flashing if the board requires it.

### Step 10 — How to Open Pole Serial Monitor at 115200 Baud (One Pole at a Time)
1. **Capture one Pole Serial Monitor at a time** when diagnosing individual nodes (for example, `84C394F57630` vs `50D3F8F57630`). Do not merge logs across multiple Poles. Every Pole startup and diagnostic line begins with its hardware ID (`Pole <ID> | ...`, `[PoleConfig] id=<ID> ...`, `[PoleSec] id=<ID> ...`, `[PoleStats] id=<ID> ...`).
2. Open **Serial Monitor** (`Ctrl+Shift+M`) on that Pole's `COMx` port.
3. Select **`115200 baud`** and **`Newline`** (or **`Both NL & CR`**).
4. Tap **EN/RST** to view `Pole <ID> | MSCB Smart Street Light Pole (5.0.0-phase5)`, BootState, LoRa status, and relay/ZMPT safety status (`UNCONFIRMED/BLOCKED` and `UNCALIBRATED` until approved), then send **`SHOW_CONFIG`** (or **`SHOW_RELAY_DIAG`**).
