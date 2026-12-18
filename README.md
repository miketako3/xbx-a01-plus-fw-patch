# xbx-a01-plus-fw-patch

**English** | **[日本語 (Japanese)](README.ja.md)**

Custom MCU firmware patcher and macOS IOKit USB-HID flasher for **XREAL xbx a01+** (`helen_pro` / `P1012010`) AR glasses that keeps **Follow Stabilization (Screen Stabilization)** and **AI-HDR** enabled automatically on every plug-in — on **both macOS and iPhone Pro** — with **zero host-side software required**.

> [!CAUTION]
> **Flashing modified MCU firmware carries a real risk of bricking your glasses.**
> This is an unofficial reverse-engineered modification with no warranty. Use strictly at your own risk.
> Never disconnect the USB-C cable while flashing (~25–30 seconds).
> No proprietary XREAL binaries are included in this repository — the patcher strictly validates the exact stock image (`19.1.01.125_20260624`) by size, MD5, CRC-32, and original instruction bytes before modifying anything.

---

## Why This Exists

On stock MCU firmware (`19.1.01.125_20260624`), unplugging and replugging the glasses resets both **Follow Stabilization** and **AI-HDR**:

1. **Follow Stabilization (`0x2000DE11`) is volatile RAM-only** — it is never persisted to Flash, so every replug resets it to OFF.
2. **AI-HDR (`DynamicRange = 3`) *is* saved in Flash (`0x5B3BE`, magic `0xBEEF`), but enabling stabilization actively destroys it**:
   - The OSD stabilization toggle (`0x28176`) unconditionally calls `save_hdr_nv(0)` (`0x2354A`), overwriting Flash `0x5B3BE` with `0 (SDR)`.
   - Stabilization enable (`0x22E26`), disable (`0x22E7A`), and fallback handlers (`0x23022`, `0x23088`, `0x230FA`) also unconditionally wipe RAM `0x2000DE0F = 0`.
3. Yet the underlying PX8618 PQ driver (`0x22B6A`) and OLED driver (`0x2F078`, explicitly selecting `lut_mode = 4` for `stab == 1 && (dr == 3 || dr == 5)`) **natively support Follow Stabilization + AI-HDR together**.

This patch fixes those exact behaviors directly inside the glasses' ARM Cortex-M MCU firmware.

---

## Compatibility

| Item | Requirement |
|---|---|
| Device | **XREAL xbx a01+** (`P1012010` / codename `helen_pro`) |
| USB IDs | VID `0x3318`, Kernel PID `0x0442`, Boot PID `0x0441` |
| Stock MCU Firmware | **`19.1.01.125_20260624`** (190,520 B, MD5 `71fae50e9030ff2ac4b9f6191e937951`) |
| Host OS for Flashing | macOS (Apple Silicon / Intel, Clang + IOKit + Python 3) |
| Verified Display Hosts | macOS (1080p@120Hz), iPhone Pro (USB-C DP Alt Mode: 60Hz initial → 120Hz in `dp_mode=6`) |

---

## Behavior After Patching

| Scenario | Behavior |
|---|---|
| **Mac plug-in** (1080p@120Hz) | Automatically switches to `dp_mode=6` (Follow Stabilization ON) + AI-HDR ON once per boot. |
| **iPhone Pro plug-in** (USB-C DP) | Initially links at 60Hz (`dp_mode=0`), auto-switches to `dp_mode=6` (120Hz stabilization EDID) → Follow Stabilization ON + AI-HDR ON automatically. |
| **60Hz-only host** (non-120Hz capable) | Attempts `dp_mode=6` once, stock `0x230A4` cleanly falls back to 60Hz normal 2D while preserving AI-HDR; one-shot flag (`0x2000DE16`) prevents any retry loop. |
| **Manual OSD toggle OFF** | Turning stabilization OFF in OSD keeps AI-HDR intact and does **not** re-enable stabilization until the glasses are unplugged and replugged. |
| **3D mode (3840×1080) / HDR10 (`5`)** | Skipped cleanly (`width == 1920`, `dp_mode == 0`, `DE0F != 5` guards). Enabling stabilization via OSD from HDR10 downgrades Flash `0x5B3BE` to AI-HDR (`3`) instead of SDR (`0`). |
| **First boot after flashing** | If stock firmware had previously overwritten Flash `0x5B3BE` with `0 (SDR)`, enable AI-HDR **once** in OSD after flashing; from then on it persists across every replug. |

---

## Quick Start (macOS)

### 1. Build the macOS IOKit Flasher

```bash
make flasher
```

Verify your connected glasses (read-only):

```bash
./build/xbx_mcu_flasher --probe
```

Expected output on stock `xbx a01+`:

```text
[PROBE] Device is in KERNEL mode (0x3318:0x0442)
  READ-DEVICE  (0x00DF): "P1012010"
  READ-MCU     (0x0026): "19.1.01.125_20260624"
  READ-DP      (0x0016): "001C"
  READ-OSD     (0x00E1): "OSD.V0013"
```

### 2. Fetch & Verify Official Stock MCU Image

```bash
make fetch
```

This downloads `19.1.01.125_20260624` directly from XREAL's public OTA API into `fw/mcu_stock.bin` and verifies size, MD5, and CRC-32.

### 3. Build & Disassembly-Verify Patched Images Offline

```bash
make patch
```

`scripts/build_patch.py` produces two size-identical (`190,520 B`) images in `build/` and automatically verifies all patched regions and Thumb-2 branch targets via LLVM `objdump`:

- `build/mcu_stage0_noop.bin` — **Stage 0 probe**: zero code changes, only increments the `READ-MCU` version suffix (`...20260624` → `...20260625`) + updates CRC-32 (`0x76C8CED6`).
- `build/mcu_patched.bin` — **Stage 1 full patch**: AI-HDR persistence + one-shot auto stabilization (`...20260630`, CRC-32 `0x0D7EF5E9`).

### 4. Dry-Run Check (Read-Only)

```bash
./build/xbx_mcu_flasher --dry-run build/mcu_stage0_noop.bin
```

### 5. Recommended Two-Stage Flash

First, flash the zero-code-change **Stage 0 probe** to confirm your unit's bootloader accepts custom CRC-32 images and reboots cleanly:

```bash
./build/xbx_mcu_flasher --flash build/mcu_stage0_noop.bin
```

Once display output is confirmed and `READ-MCU` reports `19.1.01.125_20260625`, flash the **full patch**:

```bash
./build/xbx_mcu_flasher --flash build/mcu_patched.bin
```

After ~26 seconds, the glasses reboot automatically and report `19.1.01.125_20260630`.

### 6. Restore Stock Firmware Anytime

```bash
./build/xbx_mcu_flasher --restore
```

(Works both from Kernel mode `0x0442` and directly from Bootloader mode `0x0441`.)

---

## Technical Architecture

### Container Format & Bootloader Verification

- Payload begins at file offset `0x40`, mapped to Cortex-M VA `0x0000F000` (`file_offset = VA - 0xEFC0`).
- 64-byte header:
  - `0x00..0x03`: `headerCrc` (u32 LE) — non-reflected CRC-32 (`poly=0xF4ACFB13`, `init=0`, `xorout=0`) over `file[8 : 8 + fwLength]`
  - `0x04..0x07`: `fwLength` (`190,512 = fileSize - 8`)
  - `0x08..0x0B`: `projectCode` (`0x00001900`)
  - `0x0C..0x0F`: `fwType` (`1` = MCU)
  - `0x10..0x31`: ASCII `fwVersion` + `buildDate`
- No cryptographic signature is present or enforced by the `0x0441` bootloader (`MCU-FINISH` verifies the container CRC-32).

### Zero-Size-Change 98-Byte Code Cave

Functions `0x22FD8..0x2303D` and `0x2303E..0x230A3` are byte-for-byte identical clones (with only a single caller at `0x2D228` referencing `0x2303E`). Replacing `0x2303E` with `b.w 0x22FD8` (4 bytes) opens **`0x23042..0x230A3` (98 bytes)** of clean executable `.text` space without moving any symbols, vectors, or scatterload tables.

### Summary of Patches (122 Bytes Total)

| VA | Original | Patched | Purpose |
|---|---|---|---|
| `0x2303E` | Duplicate fallback fn | `b.w 0x22FD8` + 98B cave | Deduplicate identical function to create executable cave (`0x23042..0x230A3`). |
| `0x22ED2` | `strb r0,[r4]; strb r0,[r1]` | `bl 0x23042` (`cave_init_de0f`) | Boot default `DE0F = 3` (AI-HDR) when Flash `0x5B3BE` is unset (keeps `r0 = 0`). |
| `0x28180` | `bl 0x2354a` (`save_hdr_nv(0)`) | `bl 0x2304a` (`cave_fix_hdr_on_stab`) | On OSD stab ON: leave AI-HDR (`3`) / SDR (`0`) untouched; downgrade HDR10 (`5`) → AI-HDR (`3`). |
| `0x22E26` | `strb r1, [r0]` (`DE0F = 0`) | `nop` | Stop `set_follow_stab_internal(1)` from wiping RAM `DE0F`. |
| `0x22E7A` | `movw r1, #0xde0f` | `movw r1, #0xde15` | Stop `set_follow_stab_internal(0)` from wiping `DE0F` while keeping shared `0x22E8E` path intact. |
| `0x23022` | `strb r6, [r0]` (`DE0F = 0`) | `nop` | Stop fallback `0x22FD8` (shared by `0x2303E`) from wiping `DE0F`. |
| `0x230FA` | `strb r4, [r0]` (`DE0F = 0`) | `nop` | Stop non-120Hz fallback `0x230A4` from wiping `DE0F`. |
| `0x2D320` | `bl 0x23116` | `bl 0x23062` (`cave_on_display_active`) | In State 3 `on_enter`: run `0x23116`, check unused `.bss` flag `0x2000DE16 == 0`, `DE0F != 5`, `DE11 == 0`, `width == 1920`, `dp_mode == 0`, set `DE16 = 1`, then call `0x234F0(1)`. |
| `0x1A87A` | `"24"` | `"30"` | Change `READ-MCU` version suffix to `19.1.01.125_20260630` for runtime verification. |

### Helen USB-HID OTA Protocol

- 64-byte HID Output/Input reports (`Report ID = 0`, `0xFD` header, IEEE CRC-32 `0xEDB88320` over `pkt[5 .. 5+len]`, `len = 17 + payload_len`, `msgId` at `pkt[15..16]`, payload at `pkt[22..63]`, max 42B payload per frame).
- **Kernel (`0x0442`, Interface 0)**: `JUMP-PREPARE (0x003E)` → `JUMP (0x0044)` → re-enumerates as Boot (`0x0441`).
- **Boot (`0x0441`, Interface 0)**: `MCU-START (0x003F)` (first 64B in `42B + 22B` chunks, 30s erase timeout) → `MCU-TRANSMIT (0x0040)` (remaining `190,456 B` in 4,535 chunks of ≤42B) → `MCU-FINISH (0x0041)` → `JUMP (0x0042)` → re-enumerates as Kernel (`0x0442`).

### Recovery Tip

Because `cave_on_display_active` only runs once DP video locks in State 3, if you ever modify the Display Active hook and encounter a display-time issue, connecting the glasses over a **USB-only (non-DP) cable/port** keeps USB HID (`0x0442`) alive without entering State 3, letting you run `./build/xbx_mcu_flasher --restore` cleanly.

---

## Repository Layout

```text
.
├── Makefile
├── LICENSE
├── README.md
├── README.ja.md
├── scripts/
│   ├── fetch_stock_fw.py   # Downloads & verifies official 19.1.01.125_20260624 stock MCU image
│   └── build_patch.py      # Deterministic offline patch builder + LLVM objdump verifier
└── src/
    └── xbx_mcu_flasher.c   # macOS IOKit USB-HID flasher & recovery tool
```

## License

[MIT License](LICENSE)
