# xbx-a01-plus-fw-patch

**English** | **[日本語 (Japanese)](README.ja.md)**

Custom MCU firmware patcher, macOS IOKit USB-HID flasher, Linux/Windows portable flasher, and shift telemetry diagnostic tool for **XREAL xbx a01+** (`helen_pro` / `P1012010`) AR glasses.

- **Base patch (`make patch`, v2)**: Keeps **Follow Stabilization (Screen Stabilization)** and **AI-HDR** enabled automatically on every plug-in — on **both macOS and iPhone Pro** — with **zero host-side software required**.
- **Optional stabilization & flicker-mitigation patches (`make patch-xonly` / `make patch-sync1px`)**:
  - **Deadzone Soft-Wall (`--follow-preset deadzone`)**: Eliminates large screen edge cutoffs when moving your head while keeping 100% stock response inside `±28px` (zero sitting wobble).
  - **High-Persistence OLED (`--no-bfi`)**: Keeps factory 94% continuous OLED drive (Mode 0/1, 14 brightness steps) instead of switching to 1%–31% low-persistence BFI strobe during stabilization.
  - **Clean Horizontal-Only 1px Shift (`--shift-mode x-only`)**: Dirty-checked 1px horizontal SeeYA stabilization (`Y=0`, `PX8618=0`, zero I2C writes when stationary) that eliminates vertical flicker/jitter completely.
  - **Synced 1px Vertical + Horizontal (`--shift-mode sync-1px`)**: Experimental L/R Y-synced + dirty-checked 1px (PX8618 + SeeYA) mode with live HID `CMD 0x0097` A/B modes (`0..6`).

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

In addition, live 120Hz telemetry (`ZDF0` via `CMD 0x0097`) and A/B hardware isolation uncovered two visual quality issues in stock Follow Stabilization:

4. **Large screen edge cutoffs**: Stock clamps allow up to `±1920px` (X) / `±100px` (Y) with very slow cubic return (`k0 = 0.0005`, `k2 = 0.486` yaw), so turning your head clips a large portion of the display and takes a long time to re-center.
5. **Vertical flicker / shimmer during stabilization**:
   - Stock switches the SeeYA OLED from 94% duty (Mode 0/1, `0x3C96C`) to 1%–31% low-persistence BFI strobe (Mode 3/4, `0x3C030`).
   - Because factory left/right display calibration differs by ~1px vertically (`R_Y = L_Y + 1`), stock shifts SeeYA OLED (2px vertical step via `0x9102/0x9103`) and PX8618 (`0xF1140008` `-1px` odd-line offset) out of phase between the left and right eyes (~40 flips/sec) and hammers all I2C registers every 120Hz frame even when stationary.
   - Live axis-isolation tests confirmed **1px horizontal SeeYA shifting (`0x9100/0x9101`) is completely flicker-free**, whereas vertical shifting (`0x9102/0x9103` + `PX8618` odd-line handoff) causes the remaining vertical shimmer/flicker.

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

### 1. Build the macOS IOKit Tools

```bash
make all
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

Downloads `19.1.01.125_20260624` directly from XREAL's public OTA API into `fw/mcu_stock.bin` and verifies size, MD5, and CRC-32.

### 3. Build & Disassembly-Verify Patched Images Offline

Choose one of the preconfigured presets (every build runs strict stock-byte assertions, container CRC-32 verification, and LLVM `objdump` Thumb-2/VFP disassembly checks):

| Make target | Flags | Output binary | `READ-MCU` version | Notes |
|---|---|---|---|---|
| `make patch` | *(base v2)* | `build/mcu_patched.bin` | `...20260630` | Auto FollowStab + AI-HDR persistence only (stock follow & BFI). |
| `make patch-xonly` | `--follow-preset deadzone --no-bfi --shift-mode x-only` | `build/mcu_patched_deadzone_nobfi_xonly.bin` | `...20260640` | **Recommended flicker-free build**: reduced edge cutoff (`±64px`, `±28px` stock deadzone), 94% high-persistence OLED, clean dirty-checked 1px horizontal stabilization (`Y=0`, `PX8618=0`). |
| `make patch-sync1px` | `--follow-preset deadzone --no-bfi --shift-mode sync-1px` | `build/mcu_patched_deadzone_nobfi_sync1px.bin` | `...20260639` | Experimental L/R-synced + dirty-checked 1px vertical & horizontal stabilization with live `CMD 0x0097` A/B modes `0..6`. |

Every run also emits `build/mcu_stage0_noop.bin` (**Stage 0 probe**: zero code changes, version suffix `...20260625`, CRC-32 `0x76C8CED6`).

### 4. Dry-Run Check (Read-Only)

```bash
./build/xbx_mcu_flasher --dry-run build/mcu_stage0_noop.bin
```

### 5. Recommended Two-Stage Flash

First, flash the zero-code-change **Stage 0 probe** to confirm your unit's bootloader accepts custom CRC-32 images and reboots cleanly:

```bash
./build/xbx_mcu_flasher --flash build/mcu_stage0_noop.bin
```

Once display output is confirmed and `READ-MCU` reports `19.1.01.125_20260625`, flash your chosen patched image — for example, the base build or the flicker-free X-only build:

```bash
# Base v2 (stock stabilization + AI-HDR persistence):
./build/xbx_mcu_flasher --flash build/mcu_patched.bin

# Or flicker-free X-only + deadzone soft-wall + 94% high-persistence OLED:
./build/xbx_mcu_flasher --flash build/mcu_patched_deadzone_nobfi_xonly.bin
```

After ~26 seconds, the glasses reboot automatically and verify the live `READ-MCU` string.

### 6. Restore Stock Firmware Anytime

```bash
./build/xbx_mcu_flasher --restore
```

(Works both from Kernel mode `0x0442` and directly from Bootloader mode `0x0441`.)

---

## Linux / Windows

A portable version of the flasher is available for Linux and Windows in
`src/xbx_mcu_flasher_portable.c`. It implements the same firmware validation,
HID protocol, and flash sequence with Linux hidraw / Windows HID transports.
It does not modify the macOS implementation.

```bash
make portable-linux
# build/xbx_mcu_flasher_portable

make portable-windows
# build/xbx_mcu_flasher_portable.exe
```

See [PORTABLE.md](PORTABLE.md) for Linux permissions, usage, and current test
status.

---

## Shift Telemetry & Live Diagnostic Tool (`xbx_shift_diag`)

`build/xbx_shift_diag` talks to the built-in MCU commands `CMD 0x0096` (`GET_SHIFT_DEBUG`) and `CMD 0x0097` (`SET_SHIFT_DEBUG`) over macOS IOKit HID without reflashing:

```bash
# Capture 2 seconds of 120Hz "ZDF0" shift telemetry (on HID interface 2) and auto-resume
./build/xbx_shift_diag 2.0

# Pause / resume per-frame shift updates live while keeping FollowStabilization ON
./build/xbx_shift_diag --pause
./build/xbx_shift_diag --resume
```

On `sync-1px` (`...20260639`) builds, `--mode <0..6>` switches shift behavior in ~5 ms (resets to Mode 0 on replug):

- `0`: Synced + dirty-checked 1px X+Y (PX8618 + SeeYA, same frame)
- `1`: Pause shift updates + stream 120Hz `ZDF0` telemetry
- `2`: PX8618 1 frame early (SeeYA delayed 1 frame)
- `3`: SeeYA 1 frame early (PX8618 delayed 1 frame)
- `4`: PX8618-only 1px Y (`SeeYA Y = 0` fixed) + 1px X
- `5`: Horizontal-only 1px X (`Y = 0`, `PX8618 = 0`)
- `6`: Synced 1px X+Y with VBLANK-early write timing (`0x20000524 = 8.13 ms`)

---

## Technical Architecture

### Container Format & Bootloader Verification

- Payload begins at file offset `0x40`, mapped to Cortex-M4F VA `0x0000F000` (`file_offset = VA - 0xEFC0`).
- 64-byte header:
  - `0x00..0x03`: `headerCrc` (u32 LE) — non-reflected CRC-32 (`poly=0xF4ACFB13`, `init=0`, `xorout=0`) over `file[8 : 8 + fwLength]`
  - `0x04..0x07`: `fwLength` (`190,512 = fileSize - 8`)
  - `0x08..0x0B`: `projectCode` (`0x00001900`)
  - `0x0C..0x0F`: `fwType` (`1` = MCU)
  - `0x10..0x31`: ASCII `fwVersion` + `buildDate`
- No cryptographic signature is present or enforced by the `0x0441` bootloader (`MCU-FINISH` verifies the container CRC-32).

### Base Patches (122 Bytes, Always Applied)

Functions `0x22FD8..0x2303D` and `0x2303E..0x230A3` are byte-for-byte identical clones (with only a single caller at `0x2D228` referencing `0x2303E`). Replacing `0x2303E` with `b.w 0x22FD8` (4 bytes) opens **`0x23042..0x230A3` (98 bytes)** of clean executable `.text` space without moving any symbols, vectors, or scatterload tables.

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
| `0x1A87A` | `"24"` | `"30"` / `"39"` / `"40"` | Change `READ-MCU` version suffix for runtime identification. |

### Optional Stabilization & Display Patches

| Option | VA(s) | Purpose |
|---|---|---|
| `--follow-preset deadzone` | `0x12870..0x1287F`, `0x1D810`, `0x1D822`, `0x1D854..0x1D895`, `0x1D8BA..0x1D8BF`, `0x1D910`, `0x317E8..0x317EF` | Tightens output clamps (`X: ±64px`, `Y: ±44px`). Inside `±28px` (`0.011490 rad`), keeps 100% stock `k0 = 0.0005, k2 = 0.486` (avoiding sitting wobble against the `+16.7ms` pose predictor); outside `±28px`, adds linear soft-wall return `(|err| - dz) * 2.5` capped at `0.5` (Roll axis `r0 == 2` untouched). |
| `--no-bfi` | `0x2F080`, `0x2F096` | Replaces `bl 0x22ac6` (`is_follow_stab_on`) with `movs r0, #0; nop` inside SeeYA OLED mode setup (`0x2F078`), staying in factory 94% duty Mode 0/1 (`0x3C96C`, 14 steps) instead of 1%–31% low-persistence BFI (`0x3C030`). |
| `--shift-mode x-only` | `0x2FD34..0x2FD63`, `0x30182..0x30261` | Replaces the 120Hz shift apply block in-place with dirty-checked 1px horizontal SeeYA shifting (`Y=0`, `PX8618=0`), caching `last_key` in unused `.bss` padding `0x20015154` and resetting cache + `PX8618(0/1, 0)` on every shift toggle/wake (`0x2FD32`). |
| `--shift-mode sync-1px` | `0x1EFD8`, `0x1EFE4`, `0x2FD34..0x2FD63`, `0x2FE2A..0x2FE41`, `0x30182..0x30261` | Replaces `0x30182..0x30261` with L/R-synced, dirty-checked 1px vertical (`cur_sy = L_y >> 1`, `px = -(L_y & 1)`) + 1px horizontal shifting using unused `.bss` slots `0x20015104`, `0x20015154`, `0x2001515C`, plus live `CMD 0x0097` modes `0..6`. |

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
├── PORTABLE.md
├── scripts/
│   ├── fetch_stock_fw.py   # Downloads & verifies official 19.1.01.125_20260624 stock MCU image
│   └── build_patch.py      # Deterministic offline patch builder + LLVM objdump verifier
├── udev/
│   └── 99-xreal-xbx-a01.rules  # Linux hidraw access for xbx a01+ (kernel + bootloader)
└── src/
    ├── xbx_mcu_flasher.c          # macOS IOKit USB-HID flasher & recovery tool
    ├── xbx_mcu_flasher_portable.c # Linux/Windows portable flasher
    └── xbx_shift_diag.c           # macOS IOKit 120Hz ZDF0 shift telemetry & live mode switcher
```

## License

[MIT License](LICENSE)
