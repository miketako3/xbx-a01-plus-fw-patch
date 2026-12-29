# Linux / Windows Portable Flasher

`src/xbx_mcu_flasher_portable.c` implements the MCU flasher for **Linux** and
**Windows**. It uses the same Helen USB-HID OTA protocol, firmware-image
validation, and two-stage flash flow as the macOS tool, but replaces the
IOKit transport with:

- Linux: `/dev/hidraw*`, sysfs enumeration, `poll()`
- Windows: SetupAPI + the built-in HID class driver, overlapped I/O

The macOS flasher (`src/xbx_mcu_flasher.c`) and the 120 Hz shift telemetry tool
(`src/xbx_shift_diag.c`) are unchanged and remain the default `make all`
targets on macOS.

## Requirements

- Linux: a C compiler and `make`; no extra runtime libraries are needed.
- Windows build: MinGW-w64 (cross-compile from Linux, or use MSYS2).
- Python 3 for `make fetch` / `make patch*`.
- `llvm-objdump` is optional and only used by the patch builder's disassembly
  verification.

## Build

```bash
# Linux
make portable-linux
# -> build/xbx_mcu_flasher_portable

# Windows (cross-compile from Linux)
make portable-windows
# -> build/xbx_mcu_flasher_portable.exe
```

On MSYS2, use the native MinGW compiler:

```bash
make portable-windows WINDOWS_CC=gcc
```

The portable source deliberately fails to compile on non-Linux, non-Windows
platforms. Use the existing `src/xbx_mcu_flasher.c` on macOS.

## Fetch and patch firmware

The same commands as the macOS flow build the images:

```bash
make fetch          # downloads and verifies official 19.1.01.125_20260624
make patch          # base persistence patch
make patch-xonly    # optional deadzone / no-BFI / horizontal-only 1px build
```

No XREAL firmware is committed to this repository. `fw/` and `build/` are
gitignored; the official stock image is downloaded directly from XREAL's OTA
API and validated by size, MD5, and CRC-32 before it is patched.

## Linux permissions

The test unit exposes three hidraw nodes (HID interfaces 0, 1, and 2). Only
interface 0 carries the vendor `0xFD` report protocol; the portable flasher
selects that interface.

Run with appropriate access to the hidraw node. Either install the supplied
udev rule:

```bash
sudo cp udev/99-xreal-xbx-a01.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules
sudo udevadm trigger
```

or run the tool with `sudo`.

## Usage

```bash
./build/xbx_mcu_flasher_portable --check build/mcu_patched.bin
./build/xbx_mcu_flasher_portable --probe
./build/xbx_mcu_flasher_portable --dry-run build/mcu_stage0_noop.bin
./build/xbx_mcu_flasher_portable --flash build/mcu_stage0_noop.bin
./build/xbx_mcu_flasher_portable --flash build/mcu_patched.bin
./build/xbx_mcu_flasher_portable --restore
```

- `--check <fw.bin>` validates an image offline (size, header, CRC-32, vector
  table, embedded version strings) without touching USB. This is a portable-tool
  addition.
- `--probe` reads `READ-DEVICE`, `READ-MCU`, `READ-DP`, `READ-OSD`, and
  `READ-ID`, and works in Kernel (`0x0442`) or Boot (`0x0441`) mode.
- `--dry-run` validates the image and performs the same read-only probe, then
  prints the transfer plan.
- `--flash` implements the same Kernel → Bootloader → MCU write → Kernel flow
  as the macOS tool. It supports resuming when the device is already in Boot
  mode.
- `--restore` flashes `fw/mcu_stock.bin` (run `make fetch` first if missing).

The flasher polls for the device after the mode switch; the glasses may
re-enumerate from PID `0x0442` to `0x0441` during the flash. The stage0
workflow is recommended on a first flash:

1. `--probe` and check `P1012010`;
2. `--dry-run build/mcu_stage0_noop.bin`;
3. `--flash build/mcu_stage0_noop.bin`;
4. `--probe` to confirm the booted version (`..._20260625`);
5. `--flash build/mcu_patched.bin`;
6. `--probe` to confirm the final version (`..._20260630`).

## Windows

The Windows build uses SetupAPI and the operating system's HID class driver;
no separate USB driver is required. Run the executable from cmd or PowerShell,
then start with `--probe`. The executable has been cross-compiled with
MinGW-w64 but has **not** been tested on physical hardware.

## Status

- Linux x86_64 (Arch Linux): tested on an xbx a01+ (`P1012010`) from stock
  `19.1.01.115_20260611` → official `19.1.01.125_20260624` → stage0
  `19.1.01.125_20260625` → base patch `19.1.01.125_20260630`. Each stage
  rebooted to Kernel mode with the expected `READ-MCU` value, and follow
  stabilization / AI-HDR behavior was reported working.
- Windows x86_64: cross-compiled only; not hardware-tested.
- macOS: original IOKit implementation, not touched.

## Notes

- This is an unofficial reverse-engineered modification. Flashing modified
  MCU firmware can brick the glasses; use at your own risk. Never unplug during
  the ~25–30 second write.
- The portable implementation is intentionally additive: it does not modify
  the macOS tool or the patch builder. The protocol, validation, and flash
  sequence are shared with the upstream implementation; only the HID transport
  differs.
- The portable tool does not port `xbx_shift_diag`, which remains macOS IOKit
  only.
