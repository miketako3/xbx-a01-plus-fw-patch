#!/usr/bin/env python3
"""
Deterministic offline MCU firmware patcher & verifier for XREAL xbx a01+ (helen_pro / P1012010).

Target stock MCU image ONLY:
  - Version : 19.1.01.125_20260624
  - Size    : 190,520 bytes
  - MD5     : 71fae50e9030ff2ac4b9f6191e937951
  - CRC-32  : 0x47F864C8 (poly=0xF4ACFB13, init=0, non-reflected, xorout=0)

Base patches (always applied to patched image):
  - Sets boot default DynamicRange to AI-HDR (3) when Flash 0x5B3BE is unset
  - Stops FollowStabilization ON/OFF/fallback paths from wiping DynamicRange
    in RAM (0x2000DE0F) or Flash (0x5B3BE); only downgrades HDR10 (5) -> AI-HDR (3)
    when enabling stabilization via OSD
  - Auto-enables FollowStabilization ONCE per boot when 1920x1080 normal 2D
    (dp_mode=0, non-HDR10) locks, supporting both 120Hz hosts (Mac) and
    hosts that start at 60Hz and switch to 120Hz in dp_mode=6 (iPhone Pro)
  - Non-120Hz hosts cleanly fall back via stock 0x230A4 while preserving AI-HDR,
    and the one-shot .bss flag (0x2000DE16) prevents retry loops and respects
    subsequent manual OSD toggles

Optional stabilization & flicker-mitigation patches:
  - --follow-preset deadzone (or gentle / balanced / tight):
      Eliminates large screen edge cutoffs during FollowStabilization.
      `deadzone` keeps 100% stock k0=0.0005 / k2=0.486 inside ±28px (zero sitting wobble)
      and applies a smooth soft-wall return (k_wall=2.5, max_rate=0.5) outside,
      clamped at X=±64px, Y=±44px.
  - --no-bfi:
      Keeps factory 94% high-persistence OLED drive (Mode 0/1, 14 steps) instead of
      switching to 1%-31% low-persistence BFI strobe during FollowStabilization.
  - --shift-mode {stock, x-only, sync-1px, no-px}:
      * x-only   : Permanent clean 1px horizontal-only SeeYA shift (Y=0, PX8618=0,
                   dirty-checked zero I2C writes when stationary) — zero vertical flicker.
      * sync-1px : L/R Y-synced + dirty-checked 1px vertical (PX8618 + SeeYA) + 1px
                   horizontal shift, with live HID CMD 0x0097 diagnostic modes (0..6).
      * no-px    : Pure single-chip SeeYA shifting (disables per-frame PX8618 writes).

This tool is strictly offline and never touches connected hardware.
"""

from __future__ import annotations

import argparse
import hashlib
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

EXPECTED_SIZE = 190520
EXPECTED_MD5 = "71fae50e9030ff2ac4b9f6191e937951"
EXPECTED_STOCK_CRC = 0x47F864C8

PAYLOAD_FILE_OFF = 0x40
LOAD_VA = 0x0000F000
VA_TO_OFF_DELTA = LOAD_VA - PAYLOAD_FILE_OFF  # 0xEFC0

FOLLOW_PRESETS = {
    "stock": None,
    "deadzone": dict(mode="deadzone", max_x=64.0, max_y=44.0, deadzone_px=28.0, k_wall=2.5, suffix="33"),
    "gentle":   dict(mode="const",    max_x=64.0, max_y=36.0, k0_pitch=0.0012, k0_yaw=0.0012, k2_pitch=60.0,  k2_yaw=25.0, suffix="32"),
    "balanced": dict(mode="const",    max_x=48.0, max_y=28.0, k0_pitch=0.0015, k0_yaw=0.0015, k2_pitch=100.0, k2_yaw=45.0, suffix="31"),
    "tight":    dict(mode="const",    max_x=32.0, max_y=20.0, k0_pitch=0.0020, k0_yaw=0.0020, k2_pitch=160.0, k2_yaw=80.0, suffix="31"),
}


def va_to_off(va: int) -> int:
    off = va - VA_TO_OFF_DELTA
    assert PAYLOAD_FILE_OFF <= off < EXPECTED_SIZE, f"VA 0x{va:X} out of payload bounds"
    return off


def xreal_crc32(data: bytes) -> int:
    """XREAL firmware container CRC-32: poly=0xF4ACFB13, init=0, non-reflected, xorout=0."""
    poly = 0xF4ACFB13
    crc = 0
    for b in data:
        crc ^= (b << 24)
        for _ in range(8):
            if crc & 0x80000000:
                crc = ((crc << 1) ^ poly) & 0xFFFFFFFF
            else:
                crc = (crc << 1) & 0xFFFFFFFF
    return crc


# ---------------------------------------------------------------------------
# Minimal Thumb-2 instruction encoders (all verified by objdump after build)
# ---------------------------------------------------------------------------

def h16(val: int) -> bytes:
    return struct.pack("<H", val & 0xFFFF)


def h32(hw1: int, hw2: int) -> bytes:
    return struct.pack("<HH", hw1 & 0xFFFF, hw2 & 0xFFFF)


def enc_bl(pc_va: int, target_va: int) -> bytes:
    """Thumb-2 BL (T1): 32-bit PC-relative call."""
    imm = target_va - (pc_va + 4)
    assert imm % 2 == 0 and -(1 << 24) <= imm < (1 << 24), f"BL out of range: {imm}"
    s = (imm >> 24) & 1
    i1 = (imm >> 23) & 1
    i2 = (imm >> 22) & 1
    j1 = (~(i1 ^ s)) & 1
    j2 = (~(i2 ^ s)) & 1
    imm10 = (imm >> 12) & 0x3FF
    imm11 = (imm >> 1) & 0x7FF
    hw1 = 0xF000 | (s << 10) | imm10
    hw2 = 0xD000 | (j1 << 13) | (j2 << 11) | imm11
    return h32(hw1, hw2)


def enc_b_w(pc_va: int, target_va: int) -> bytes:
    """Thumb-2 B.W (T4): 32-bit unconditional branch."""
    imm = target_va - (pc_va + 4)
    assert imm % 2 == 0 and -(1 << 24) <= imm < (1 << 24), f"B.W out of range: {imm}"
    s = (imm >> 24) & 1
    i1 = (imm >> 23) & 1
    i2 = (imm >> 22) & 1
    j1 = (~(i1 ^ s)) & 1
    j2 = (~(i2 ^ s)) & 1
    imm10 = (imm >> 12) & 0x3FF
    imm11 = (imm >> 1) & 0x7FF
    hw1 = 0xF000 | (s << 10) | imm10
    hw2 = 0x9000 | (j1 << 13) | (j2 << 11) | imm11
    return h32(hw1, hw2)


def enc_b16(pc_va: int, target_va: int) -> bytes:
    """Thumb 16-bit unconditional B (T2)."""
    imm = target_va - (pc_va + 4)
    assert -2048 <= imm <= 2046 and imm % 2 == 0, f"B16 out of range: {imm}"
    imm11 = (imm >> 1) & 0x7FF
    return h16(0xE000 | imm11)


def enc_movw(rd: int, imm16: int) -> bytes:
    """Thumb-2 MOVW (T3)."""
    assert 0 <= rd <= 12 and 0 <= imm16 <= 0xFFFF
    imm4 = (imm16 >> 12) & 0xF
    i = (imm16 >> 11) & 1
    imm3 = (imm16 >> 8) & 0x7
    imm8 = imm16 & 0xFF
    hw1 = 0xF240 | (i << 10) | imm4
    hw2 = (imm3 << 12) | (rd << 8) | imm8
    return h32(hw1, hw2)


def enc_movt(rd: int, imm16: int) -> bytes:
    """Thumb-2 MOVT (T1)."""
    assert 0 <= rd <= 12 and 0 <= imm16 <= 0xFFFF
    imm4 = (imm16 >> 12) & 0xF
    i = (imm16 >> 11) & 1
    imm3 = (imm16 >> 8) & 0x7
    imm8 = imm16 & 0xFF
    hw1 = 0xF2C0 | (i << 10) | imm4
    hw2 = (imm3 << 12) | (rd << 8) | imm8
    return h32(hw1, hw2)


def enc_cbnz(pc_va: int, target_va: int, rn: int) -> bytes:
    """Thumb-2 CBNZ (16-bit, forward 0..126 even)."""
    imm = target_va - (pc_va + 4)
    assert 0 <= rn <= 7 and 0 <= imm <= 126 and imm % 2 == 0, f"CBNZ bad imm {imm}"
    i = (imm >> 6) & 1
    imm5 = (imm >> 1) & 0x1F
    return h16(0xB900 | (i << 9) | (imm5 << 3) | rn)


def enc_b_cond16(pc_va: int, target_va: int, cond: int) -> bytes:
    """Thumb 16-bit B<cond> (T1): cond 0=EQ, 1=NE, 13=LE."""
    imm = target_va - (pc_va + 4)
    assert -256 <= imm <= 254 and imm % 2 == 0, f"B<cond> out of range: {imm}"
    imm8 = (imm >> 1) & 0xFF
    return h16(0xD000 | (cond << 8) | imm8)


def enc_ldrb_imm5(rt: int, rn: int, imm5: int) -> bytes:
    assert 0 <= rt <= 7 and 0 <= rn <= 7 and 0 <= imm5 <= 31
    return h16(0x7800 | (imm5 << 6) | (rn << 3) | rt)


def enc_strb_imm5(rt: int, rn: int, imm5: int) -> bytes:
    assert 0 <= rt <= 7 and 0 <= rn <= 7 and 0 <= imm5 <= 31
    return h16(0x7000 | (imm5 << 6) | (rn << 3) | rt)


def enc_ldr_imm5(rt: int, rn: int, byte_off: int) -> bytes:
    assert 0 <= rt <= 7 and 0 <= rn <= 7 and byte_off % 4 == 0 and 0 <= byte_off <= 124
    imm5 = byte_off // 4
    return h16(0x6800 | (imm5 << 6) | (rn << 3) | rt)


def enc_movs_imm8(rd: int, imm8: int) -> bytes:
    assert 0 <= rd <= 7 and 0 <= imm8 <= 255
    return h16(0x2000 | (rd << 8) | imm8)


def enc_cmp_imm8(rn: int, imm8: int) -> bytes:
    assert 0 <= rn <= 7 and 0 <= imm8 <= 255
    return h16(0x2800 | (rn << 8) | imm8)


def apply_patch(buf: bytearray, va: int, expected_hex: str, new_bytes: bytes, label: str, ranges: list) -> None:
    """Strictly assert original stock bytes before applying any patch."""
    off = va_to_off(va)
    exp = bytes.fromhex(expected_hex)
    assert len(exp) == len(new_bytes), f"[{label}] length mismatch: exp={len(exp)} new={len(new_bytes)}"
    actual = bytes(buf[off : off + len(exp)])
    assert actual == exp, (
        f"[{label}] stock byte mismatch at VA 0x{va:05X} (off 0x{off:05X}):\n"
        f"  expected: {exp.hex()}\n"
        f"  actual:   {actual.hex()}"
    )
    buf[off : off + len(new_bytes)] = new_bytes
    ranges.append((off, off + len(new_bytes), va, label))


def build_elf(bin_bytes: bytes, elf_path: Path) -> None:
    """Wrap raw payload (bin_bytes[0x40:]) in a minimal 32-bit ARM ELF for objdump verification."""
    payload = bin_bytes[PAYLOAD_FILE_OFF:]
    ehdr_size = 52
    phdr_size = 32
    shstr = b"\x00.text\x00.shstrtab\x00"
    text_off = 0x100
    shstr_off = text_off + len(payload)
    shdr_off = (shstr_off + len(shstr) + 3) & ~3

    ehdr = struct.pack(
        "<16sHHIIIIIHHHHHH",
        b"\x7fELF\x01\x01\x01" + b"\x00" * 9,
        2, 40, 1, LOAD_VA | 1,
        ehdr_size, shdr_off, 0x05000000,
        ehdr_size, phdr_size, 1, 40, 3, 2,
    )
    phdr = struct.pack(
        "<IIIIIIII",
        1, text_off, LOAD_VA, LOAD_VA,
        len(payload), len(payload), 5, 4,
    )
    sh_null = b"\x00" * 40
    sh_text = struct.pack("<IIIIIIIIII", 1, 1, 6, LOAD_VA, text_off, len(payload), 0, 0, 4, 0)
    sh_shstr = struct.pack("<IIIIIIIIII", 7, 3, 0, 0, shstr_off, len(shstr), 0, 0, 1, 0)

    out = bytearray(ehdr + phdr)
    out.extend(b"\x00" * (text_off - len(out)))
    out.extend(payload)
    out.extend(shstr)
    out.extend(b"\x00" * (shdr_off - len(out)))
    out.extend(sh_null + sh_text + sh_shstr)
    elf_path.write_bytes(bytes(out))


def find_objdump() -> list[str] | None:
    """Locate an LLVM objdump binary capable of Thumbv7E-M + Cortex-M4 FPU disassembly."""
    for candidate in ("/usr/bin/objdump", "llvm-objdump", "objdump"):
        path = shutil.which(candidate) if not candidate.startswith("/") else (candidate if Path(candidate).exists() else None)
        if not path:
            continue
        try:
            res = subprocess.run([path, "--version"], capture_output=True, text=True, check=False)
            if "LLVM" in res.stdout or "Apple" in res.stdout:
                return [path, "-d", "--triple=thumbv7em-none-eabihf", "--mcpu=cortex-m4"]
        except OSError:
            continue
    return None


def objdump_range(objdump_cmd: list[str], elf_path: Path, start_va: int, stop_va: int) -> str:
    cmd = objdump_cmd + [
        f"--start-address=0x{start_va:x}",
        f"--stop-address=0x{stop_va:x}",
        str(elf_path),
    ]
    res = subprocess.run(cmd, check=True, capture_output=True, text=True)
    return res.stdout


def main() -> int:
    parser = argparse.ArgumentParser(description="Build & verify XREAL xbx a01+ MCU firmware patches.")
    parser.add_argument("--input", "-i", type=Path, default=Path("fw/mcu_stock.bin"),
                        help="Path to unmodified stock MCU image 19.1.01.125_20260624 (default: fw/mcu_stock.bin)")
    parser.add_argument("--out-dir", "-o", type=Path, default=Path("build"),
                        help="Output directory for patched binaries (default: build)")
    parser.add_argument("--out", type=Path, default=None,
                        help="Explicit output path for the patched binary (overrides auto naming in --out-dir)")
    parser.add_argument("--follow-preset", choices=list(FOLLOW_PRESETS.keys()), default="stock",
                        help="FollowStabilization edge-cutoff & return tuning (default: stock; recommended: deadzone)")
    parser.add_argument("--max-x", type=float, default=None, help="Override max X pixel shift (1..1920)")
    parser.add_argument("--max-y", type=float, default=None, help="Override max Y pixel shift (1..100)")
    parser.add_argument("--k0-pitch", type=float, default=None, help="Override pitch base return rate k0[0] (const mode)")
    parser.add_argument("--k0-yaw", type=float, default=None, help="Override yaw base return rate k0[1] (const mode)")
    parser.add_argument("--k2-pitch", type=float, default=None, help="Override pitch cubic return gain k2[0] (const mode)")
    parser.add_argument("--k2-yaw", type=float, default=None, help="Override yaw cubic return gain k2[1] (const mode)")
    parser.add_argument("--no-bfi", action="store_true",
                        help="Keep 94%% high-persistence OLED drive (Mode 0/1) during FollowStabilization instead of 1-31%% BFI")
    parser.add_argument("--shift-mode", choices=["stock", "x-only", "sync-1px", "no-px"], default="stock",
                        help="OLED/PX8618 shift pipeline mode (default: stock; recommended flicker-free: x-only)")
    parser.add_argument("--suffix", type=str, default=None, help="2-digit READ-MCU version suffix override (e.g. 40)")
    parser.add_argument("--no-objdump", action="store_true",
                        help="Skip LLVM objdump disassembly verification")
    args = parser.parse_args()

    follow_cfg = dict(FOLLOW_PRESETS[args.follow_preset]) if FOLLOW_PRESETS[args.follow_preset] else None
    if any(v is not None for v in (args.max_x, args.max_y, args.k0_pitch, args.k0_yaw, args.k2_pitch, args.k2_yaw)):
        if follow_cfg is None:
            follow_cfg = dict(FOLLOW_PRESETS["balanced"])
        if args.max_x is not None:
            follow_cfg["max_x"] = args.max_x
        if args.max_y is not None:
            follow_cfg["max_y"] = args.max_y
        if args.k0_pitch is not None:
            follow_cfg["k0_pitch"] = args.k0_pitch
        if args.k0_yaw is not None:
            follow_cfg["k0_yaw"] = args.k0_yaw
        if args.k2_pitch is not None:
            follow_cfg["k2_pitch"] = args.k2_pitch
        if args.k2_yaw is not None:
            follow_cfg["k2_yaw"] = args.k2_yaw

    if follow_cfg is not None:
        assert 1.0 <= follow_cfg["max_x"] <= 1920.0, "max_x out of safe range (1..1920)"
        assert 1.0 <= follow_cfg["max_y"] <= 100.0, "max_y out of safe range (1..100)"
        if follow_cfg.get("mode") != "deadzone":
            assert 0.0001 <= follow_cfg["k0_pitch"] <= 0.05 and 0.0001 <= follow_cfg["k0_yaw"] <= 0.05
            assert 0.1 <= follow_cfg["k2_pitch"] <= 250.0 and 0.1 <= follow_cfg["k2_yaw"] <= 250.0

    # Determine version suffix & output filename
    if args.shift_mode == "x-only":
        default_suffix = "40"
    elif args.shift_mode == "sync-1px":
        default_suffix = "39"
    elif args.shift_mode == "no-px":
        default_suffix = "35"
    elif args.no_bfi:
        default_suffix = "34"
    elif follow_cfg is not None:
        default_suffix = follow_cfg["suffix"]
    else:
        default_suffix = "30"
    ver_suffix = args.suffix or default_suffix
    assert len(ver_suffix) == 2 and ver_suffix.isascii(), "suffix must be 2 ASCII characters"

    if not args.input.is_file():
        print(f"[ERROR] Stock firmware not found: {args.input}", file=sys.stderr)
        print("        Run `python3 scripts/fetch_stock_fw.py` first or pass --input <path>.", file=sys.stderr)
        return 1

    stock = args.input.read_bytes()
    if len(stock) != EXPECTED_SIZE:
        print(f"[ERROR] Unexpected stock size: {len(stock)} (expected {EXPECTED_SIZE})", file=sys.stderr)
        return 1

    stock_md5 = hashlib.md5(stock).hexdigest()
    if stock_md5 != EXPECTED_MD5:
        print(f"[ERROR] Stock MD5 mismatch: {stock_md5} (expected {EXPECTED_MD5})", file=sys.stderr)
        print("        This patch targets ONLY 19.1.01.125_20260624 for xbx a01+ (P1012010).", file=sys.stderr)
        return 1

    hdr_crc, fw_len, proj_code, fw_type = struct.unpack("<IIII", stock[:16])
    assert fw_len == EXPECTED_SIZE - 8, f"Unexpected fwLength: {fw_len}"
    assert proj_code == 0x1900 and fw_type == 1, f"Unexpected header: proj=0x{proj_code:X} type={fw_type}"
    calc_crc = xreal_crc32(stock[8 : 8 + fw_len])
    assert hdr_crc == EXPECTED_STOCK_CRC and calc_crc == EXPECTED_STOCK_CRC, (
        f"Stock CRC mismatch: hdr=0x{hdr_crc:08X} calc=0x{calc_crc:08X}"
    )

    args.out_dir.mkdir(parents=True, exist_ok=True)
    stage0_bin = args.out_dir / "mcu_stage0_noop.bin"
    if args.out is not None:
        patched_bin = args.out
        patched_bin.parent.mkdir(parents=True, exist_ok=True)
    elif args.follow_preset == "stock" and not args.no_bfi and args.shift_mode == "stock":
        patched_bin = args.out_dir / "mcu_patched.bin"
    else:
        parts = ["mcu_patched"]
        if args.follow_preset != "stock":
            parts.append(args.follow_preset)
        if args.no_bfi:
            parts.append("nobfi")
        if args.shift_mode != "stock":
            parts.append(args.shift_mode.replace("-", ""))
        patched_bin = args.out_dir / ("_".join(parts) + ".bin")
    patched_elf = patched_bin.with_suffix(".elf")

    print(f"[OK] Verified stock {args.input}: {len(stock)} bytes, MD5={stock_md5}, CRC=0x{calc_crc:08X}")

    # =======================================================================
    # Stage 0: Zero-code-change bootloader CRC acceptance probe
    # =======================================================================
    stage0 = bytearray(stock)
    s0_ranges: list = []
    apply_patch(stage0, 0x1A87B, "34", b"\x35", "stage0 version suffix 4->5", s0_ranges)
    s0_crc = xreal_crc32(bytes(stage0[8 : 8 + fw_len]))
    struct.pack_into("<I", stage0, 0, s0_crc)
    stage0_bin.write_bytes(bytes(stage0))
    assert xreal_crc32(bytes(stage0[8 : 8 + fw_len])) == struct.unpack("<I", stage0[:4])[0]
    print(f"[OK] Built Stage 0 probe  : {stage0_bin} (CRC=0x{s0_crc:08X}, MD5={hashlib.md5(stage0).hexdigest()})")

    # =======================================================================
    # Base patches (v2): AI-HDR persistence + one-shot auto FollowStabilization
    # =======================================================================
    patched = bytearray(stock)
    p_ranges: list = []

    # 98-byte code cave opened by deduplicating identical clone function 0x2303E -> 0x22FD8
    CAVE_START = 0x23042
    CAVE_END = 0x230A4

    VA_CAVE_INIT_DE0F = 0x23042       # 8B  : boot default DynamicRange = 3 (AI-HDR)
    VA_CAVE_FIX_HDR_STAB = 0x2304A    # 24B : OSD stab toggle preserves AI-HDR/SDR, downgrades HDR10->AI-HDR
    VA_CAVE_ON_ACTIVE = 0x23062       # 58B : one-shot auto-enable FollowStabilization on 1080p normal 2D lock

    # 1) cave_init_de0f (0x23042, 8 bytes)
    cave_init = (
        enc_strb_imm5(0, 1, 0) +      # *(u8*)0x2000DE10 = 0
        enc_movs_imm8(2, 3) +         # r2 = 3 (AI-HDR)
        enc_strb_imm5(2, 4, 0) +      # *(u8*)0x2000DE0F = 3
        h16(0x4770)                   # bx lr (preserves r0=0, r4=0x2000DE0F)
    )
    assert len(cave_init) == 8

    # 2) cave_fix_hdr_on_stab (0x2304A, 24 bytes)
    cave_fix_hdr = bytearray()
    cave_fix_hdr += enc_movw(1, 0xDE0F)
    cave_fix_hdr += enc_movt(1, 0x2000)
    cave_fix_hdr += enc_ldrb_imm5(2, 1, 0)
    cave_fix_hdr += enc_cmp_imm8(2, 5)
    cave_fix_hdr += h16(0xBF18)       # it ne
    cave_fix_hdr += h16(0x4770)       # bxne lr
    cave_fix_hdr += enc_movs_imm8(0, 3)
    cave_fix_hdr += enc_strb_imm5(0, 1, 0)
    cave_fix_hdr += enc_b_w(VA_CAVE_FIX_HDR_STAB + len(cave_fix_hdr), 0x2354A)
    assert len(cave_fix_hdr) == 24

    # 3) cave_on_display_active (0x23062, 58 bytes)
    RET_VA = 0x2309A
    cave_active = bytearray()

    def cur_va() -> int:
        return VA_CAVE_ON_ACTIVE + len(cave_active)

    cave_active += h16(0xB508)                               # push {r3, lr}
    cave_active += enc_bl(cur_va(), 0x23116)                 # bl 0x23116 (original apply_stab_pending_state)
    cave_active += enc_movw(3, 0xDE0F)                       # r3 = 0x2000DE0F
    cave_active += enc_movt(3, 0x2000)
    cave_active += enc_ldrb_imm5(0, 3, 7)                    # DE16 (auto_stab_done)
    cave_active += enc_cbnz(cur_va(), RET_VA, 0)             # already ran this boot -> exit
    cave_active += enc_ldrb_imm5(0, 3, 0)                    # DE0F (DynamicRange)
    cave_active += enc_cmp_imm8(0, 5)                        # HDR10?
    cave_active += enc_b_cond16(cur_va(), RET_VA, 0)         # beq .ret
    cave_active += enc_ldrb_imm5(0, 3, 2)                    # DE11 (stab requested/active)
    cave_active += enc_cbnz(cur_va(), RET_VA, 0)
    cave_active += enc_movw(1, 0x0BE8)                       # r1 = 0x20000BE8 (dp_timing)
    cave_active += enc_movt(1, 0x2000)
    cave_active += enc_ldr_imm5(0, 1, 0)                     # width
    cave_active += h32(0xF5B0, 0x6FF0)                       # cmp.w r0, #0x780 (1920)
    cave_active += enc_b_cond16(cur_va(), RET_VA, 1)         # bne .ret (skip 3D 3840x1080)
    cave_active += enc_ldrb_imm5(0, 1, 0x15)                 # dp_mode
    cave_active += enc_cbnz(cur_va(), RET_VA, 0)             # normal 2D (0) only
    cave_active += enc_movs_imm8(0, 1)                       # r0 = 1
    cave_active += enc_strb_imm5(0, 3, 7)                    # DE16 = 1 BEFORE calling 0x234f0
    cave_active += enc_bl(cur_va(), 0x234F0)                 # set_follow_stab(1)
    assert cur_va() == RET_VA, f"RET_VA mismatch: 0x{cur_va():X} != 0x{RET_VA:X}"
    cave_active += h16(0xBD08)                               # pop {r3, pc}
    assert len(cave_active) == 58

    pad_len = (CAVE_END - CAVE_START) - len(cave_init) - len(cave_fix_hdr) - len(cave_active)
    assert pad_len >= 0 and pad_len % 2 == 0
    cave_blob = bytes(cave_init + cave_fix_hdr + cave_active + h16(0xBF00) * (pad_len // 2))
    assert CAVE_START + len(cave_blob) == CAVE_END

    orig_clone = bytes(stock[va_to_off(0x2303E) : va_to_off(0x230A4)])
    assert orig_clone[:4] == bytes.fromhex("70b54df6") and orig_clone[-2:] == bytes.fromhex("70bd")

    # Apply base surgical patches with strict original-byte verification
    apply_patch(patched, 0x2303E, orig_clone.hex(), enc_b_w(0x2303E, 0x22FD8) + cave_blob, "dedup 0x2303E + 98B code cave", p_ranges)
    apply_patch(patched, 0x22ED2, "20700870", enc_bl(0x22ED2, VA_CAVE_INIT_DE0F), "boot default AI-HDR hook", p_ranges)
    apply_patch(patched, 0x28180, "fbf7e3f9", enc_bl(0x28180, VA_CAVE_FIX_HDR_STAB), "OSD stab HDR preserve hook", p_ranges)
    apply_patch(patched, 0x22E26, "0170", h16(0xBF00), "stab ON: keep RAM DE0F", p_ranges)
    apply_patch(patched, 0x22E7A, "4df60f61", enc_movw(1, 0xDE15), "stab OFF: target DE15 not DE0F", p_ranges)
    apply_patch(patched, 0x23022, "0670", h16(0xBF00), "fallback 22fd8: keep RAM DE0F", p_ranges)
    apply_patch(patched, 0x230FA, "0470", h16(0xBF00), "fallback 230a4: keep RAM DE0F", p_ranges)
    apply_patch(patched, 0x2D320, "f5f7f9fe", enc_bl(0x2D320, VA_CAVE_ON_ACTIVE), "State 3 auto-stab hook", p_ranges)
    apply_patch(patched, 0x1A87A, "3234", ver_suffix.encode("ascii"), f"version suffix 24->{ver_suffix}", p_ranges)

    # =======================================================================
    # Optional Patch 7: FollowStabilization edge-cutoff & return tuning
    # =======================================================================
    if follow_cfg is not None:
        mx = follow_cfg["max_x"]
        my = follow_cfg["max_y"]
        apply_patch(
            patched, 0x12870,
            "0000f04400008744000087c40000f0c4",
            struct.pack("<ffff", mx, my, -my, -mx),
            f"follow pixel clamp X=±{mx:g}px Y=±{my:g}px",
            p_ranges,
        )

        if follow_cfg.get("mode") == "deadzone":
            # Deadzone Soft-Wall (in-place inside 0x1D748 loop):
            #   |err| <= deadzone_rad (~28px): 100% stock k0=0.0005, k2=0.486 (zero sitting wobble)
            #   |err| >  deadzone_rad        : rate += (|err| - dz) * 2.5, clamped <= 0.5
            #   Roll axis (r0 == 2)          : untouched 1.0
            dz_rad = follow_cfg["deadzone_px"] / 2437.0
            apply_patch(patched, 0x317E8, "00002041fed4f83e", struct.pack("<ff", 0.486, 0.486),
                        "follow k2 symmetric stock 0.486 inside deadzone", p_ranges)
            apply_patch(patched, 0x1D910, "fed4f83e", struct.pack("<f", dz_rad),
                        f"deadzone_rad={dz_rad:.6f} ({follow_cfg['deadzone_px']:g}px)", p_ranges)
            apply_patch(patched, 0x1D810, "f0ee084a", h32(0xEEF6, 0x4A00), "s9 = 0.5f max-rate clamp", p_ranges)
            apply_patch(patched, 0x1D822, "b2ee044a", h32(0xEEB0, 0x4A04), "s8 = 2.5f soft-wall gain", p_ranges)

            dz_block = bytearray()
            dz_base = 0x1D854

            def dz_va() -> int:
                return dz_base + len(dz_block)

            DONE_VA = 0x1D88C
            dz_block += h32(0xEDD2, 0x7A02)                     # vldr s15, [r2, #8]     (k0[i])
            dz_block += h32(0xEDD2, 0x5A05)                     # vldr s11, [r2, #20]    (k2[i])
            dz_block += h32(0xEE27, 0x5A07)                     # vmul.f32 s10, s14, s14 (err^2)
            dz_block += h32(0xEEE5, 0x7A25)                     # vfma.f32 s15, s10, s11 (stock rate)
            dz_block += enc_cmp_imm8(0, 2)                      # cmp r0, #2             (roll?)
            dz_block += enc_b_cond16(dz_va(), DONE_VA, 0)       # beq 0x1d88c
            dz_block += h32(0xEEB0, 0x6AC7)                     # vabs.f32 s12, s14      (|err|)
            dz_block += h32(0xEE36, 0x6A63)                     # vsub.f32 s12, s12, s7  (|err|-dz)
            dz_block += h32(0xEEB5, 0x6AC0)                     # vcmpe.f32 s12, #0
            dz_block += h32(0xEEF1, 0xFA10)                     # vmrs APSR_nzcv, fpscr
            dz_block += enc_b_cond16(dz_va(), DONE_VA, 13)      # ble 0x1d88c
            dz_block += h32(0xEEE6, 0x7A04)                     # vfma.f32 s15, s12, s8  (rate += ex*2.5)
            dz_block += h32(0xEEF4, 0x7AE4)                     # vcmpe.f32 s15, s9      (rate > 0.5?)
            dz_block += h32(0xEEF1, 0xFA10)                     # vmrs APSR_nzcv, fpscr
            dz_block += h16(0xBFC8)                             # it gt
            dz_block += h32(0xEEF0, 0x7A64)                     # vmovgt.f32 s15, s9     (clamp <= 0.5)
            assert dz_va() == DONE_VA
            dz_block += h32(0xEE67, 0x7A87)                     # vmul.f32 s15, s15, s14 (step = rate*err)
            dz_block += h32(0xECE5, 0x7A01)                     # vstmia r5!, {s15}
            dz_block += enc_b16(dz_va(), 0x1D8BA)               # b 0x1d8ba
            assert len(dz_block) == 66

            orig_dz_block = bytes(stock[va_to_off(0x1D854) : va_to_off(0x1D896)])
            assert orig_dz_block[:2] == bytes.fromhex("30b9") and orig_dz_block[-2:] == bytes.fromhex("14d0")
            apply_patch(patched, 0x1D854, orig_dz_block.hex(), bytes(dz_block), "deadzone soft-wall loop body", p_ranges)

            tail_block = h16(0x3001) + enc_cmp_imm8(0, 3) + enc_b_cond16(0x1D8BE, 0x1D896, 1)
            apply_patch(patched, 0x1D8BA, "c4ed063ad1e7", tail_block, "deadzone loop tail", p_ranges)
        else:
            k0_p, k0_y = follow_cfg["k0_pitch"], follow_cfg["k0_yaw"]
            k2_p, k2_y = follow_cfg["k2_pitch"], follow_cfg["k2_yaw"]
            apply_patch(patched, 0x317DC, "6f12033a6f12033a", struct.pack("<ff", k0_p, k0_y),
                        f"follow k0 pitch={k0_p:g} yaw={k0_y:g}", p_ranges)
            apply_patch(patched, 0x317E8, "00002041fed4f83e", struct.pack("<ff", k2_p, k2_y),
                        f"follow k2 pitch={k2_p:g} yaw={k2_y:g}", p_ranges)
            apply_patch(patched, 0x1D854, "30b9", enc_b16(0x1D854, 0x1D864),
                        "follow pitch k2 symmetric", p_ranges)

    # =======================================================================
    # Optional Patch 8: 94% High-Persistence OLED (disable 1-31% BFI strobe)
    # =======================================================================
    if args.no_bfi:
        movs_r0_0_nop = enc_movs_imm8(0, 0) + h16(0xBF00)
        apply_patch(patched, 0x2F080, "f3f721fd", movs_r0_0_nop, "no-bfi: skip low-persistence 0x3c030 init", p_ranges)
        apply_patch(patched, 0x2F096, "f3f716fd", movs_r0_0_nop, "no-bfi: select 94% high-persistence mode 0/1", p_ranges)

    # =======================================================================
    # Optional Patch 9: Shift pipeline modes (no-px / x-only / sync-1px)
    # =======================================================================
    def patch_shift_toggle_reset(label: str) -> None:
        """Rewrite 0x2FD34..0x2FD63 (48B): enable/disable SeeYA shift, reset caches & PX8618(0/1, 0)."""
        rst = bytearray()
        rst_base = 0x2FD34

        def rst_va() -> int:
            return rst_base + len(rst)

        rst += h16(0x4601)                             # mov r1, r0
        rst += enc_movw(0, 0x0A50)                     # movw r0, #0xa50
        rst += enc_movt(0, 0x2000)                     # movt r0, #0x2000
        rst += enc_ldr_imm5(2, 0, 0x48)                # ldr r2, [r0, #0x48]
        rst += h16(0x4790)                             # blx r2
        rst += h32(0xEA4F, 0x74E0)                     # asr.w r4, r0, #31
        rst += enc_movw(0, 0x5104)                     # movw r0, #0x5104
        rst += enc_movt(0, 0x2001)                     # movt r0, #0x2001
        rst += enc_movs_imm8(1, 0)                     # movs r1, #0
        rst += h16(0x6001)                             # str r1, [r0, #0]    (prev_sy = prev_px = 0)
        rst += h16(0x6501)                             # str r1, [r0, #0x50] (last_seeya_key = 0)
        rst += h16(0x6581)                             # str r1, [r0, #0x58] (last_px = 0)
        rst += enc_movs_imm8(0, 0)                     # movs r0, #0
        rst += enc_bl(rst_va(), 0x2AD92)               # bl 0x2ad92 (px8618(0, 0))
        rst += enc_movs_imm8(0, 1)                     # movs r0, #1
        rst += enc_movs_imm8(1, 0)                     # movs r1, #0
        rst += enc_bl(rst_va(), 0x2AD92)               # bl 0x2ad92 (px8618(1, 0))
        assert len(rst) == 48
        orig_rst = bytes(stock[va_to_off(0x2FD34) : va_to_off(0x2FD64)])
        assert orig_rst[:4] == bytes.fromhex("40f65021") and orig_rst[-4:] == bytes.fromhex("fbf717f8")
        apply_patch(patched, 0x2FD34, orig_rst.hex(), bytes(rst), label, p_ranges)

    if args.shift_mode == "no-px":
        movs_r0_0_nop = enc_movs_imm8(0, 0) + h16(0xBF00)
        apply_patch(patched, 0x30186, "28b9", enc_b16(0x30186, 0x30194), "no-px: left symmetric abs_y>>1", p_ranges)
        apply_patch(patched, 0x301A4, "28b9", enc_b16(0x301A4, 0x301B2), "no-px: right symmetric abs_y>>1", p_ranges)
        apply_patch(patched, 0x301EC, "faf7d1fd", movs_r0_0_nop, "no-px: skip PX8618 chip 0 line_move", p_ranges)
        apply_patch(patched, 0x30200, "faf7c7fd", movs_r0_0_nop, "no-px: skip PX8618 chip 1 line_move", p_ranges)

    elif args.shift_mode == "x-only":
        patch_shift_toggle_reset("x-only: reset cache + PX8618(0) on shift toggle")

        xo_base = 0x30182
        xo = bytearray()

        def xo_va() -> int:
            return xo_base + len(xo)

        xo += h32(0xF89D, 0x0092)                      # ldrb.w r0, [sp, #0x92] (L_dir_x)
        xo += h32(0xF8BD, 0x1094)                      # ldrh.w r1, [sp, #0x94] (L_abs_x)
        xo += enc_cmp_imm8(1, 0)                       # cmp r1, #0
        xo += h16(0xBF08)                              # it eq
        xo += enc_movs_imm8(0, 1)                      # moveq r0, #1 (canonical dir_x=1 for abs_x==0)
        xo += enc_movs_imm8(2, 1)                      # movs r2, #1 (dir_y = 1)
        xo += enc_movs_imm8(3, 0)                      # movs r3, #0 (seeya_y = 0)
        xo += h32(0xEA43, 0x2582)                      # orr.w r5, r3, r2, lsl #10
        xo += h32(0xEA45, 0x25C1)                      # orr.w r5, r5, r1, lsl #11
        xo += h32(0xEA45, 0x5580)                      # orr.w r5, r5, r0, lsl #22
        xo += enc_movw(4, 0x5104)                      # movw r4, #0x5104
        xo += enc_movt(4, 0x2001)                      # movt r4, #0x2001
        xo += h32(0xF8D4, 0xC050)                      # ldr.w r12, [r4, #0x50]
        xo += h16(0x4565)                              # cmp r5, r12
        xo += enc_b_cond16(xo_va(), 0x30262, 0)        # beq 0x30262 (ZERO I2C writes when unchanged)
        xo += h16(0x6525)                              # str r5, [r4, #0x50]
        xo += h16(0x9200)                              # str r2, [sp, #0]  (dir_y = 1)
        xo += h16(0x9301)                              # str r3, [sp, #4]  (seeya_y = 0)
        xo += h16(0x9002)                              # str r0, [sp, #8]  (save dir_x)
        xo += h16(0x9103)                              # str r1, [sp, #12] (save abs_x)
        xo += enc_movw(5, 0x0A50)                      # movw r5, #0xa50
        xo += enc_movt(5, 0x2000)                      # movt r5, #0x2000
        # Eye 0
        xo += h32(0xF8D5, 0xC08C)                      # ldr.w r12, [r5, #0x8c]
        xo += h16(0x4602)                              # mov r2, r0
        xo += h16(0x460B)                              # mov r3, r1
        xo += h16(0x4628)                              # mov r0, r5
        xo += enc_movs_imm8(1, 0)                      # movs r1, #0
        xo += h16(0x47E0)                              # blx r12
        # Eye 1
        xo += h32(0xF8D5, 0xC08C)                      # ldr.w r12, [r5, #0x8c]
        xo += h16(0x9A02)                              # ldr r2, [sp, #8]
        xo += h16(0x9B03)                              # ldr r3, [sp, #12]
        xo += h16(0x4628)                              # mov r0, r5
        xo += enc_movs_imm8(1, 1)                      # movs r1, #1
        xo += h16(0x47E0)                              # blx r12
        # Counter at 0x200150FC ([r4, #-8])
        xo += h32(0xF854, 0x0C08)                      # ldr.w r0, [r4, #-8]
        xo += h16(0x3001)                              # adds r0, #1
        xo += h32(0xF844, 0x0C08)                      # str.w r0, [r4, #-8]
        assert len(xo) <= 224 and len(xo) % 2 == 0
        while len(xo) < 224:
            xo += h16(0xBF00)
        orig_xo = bytes(stock[va_to_off(0x30182) : va_to_off(0x30262)])
        apply_patch(patched, 0x30182, orig_xo.hex(), bytes(xo), "x-only: permanent clean 1px horizontal SeeYA shift (Y=0)", p_ranges)

    elif args.shift_mode == "sync-1px":
        patch_shift_toggle_reset("sync-1px: reset caches + PX8618 on shift toggle")

        # Allow HID CMD 0x0097 modes 0..6 (0=sync1px, 1=pause+ZDF0, 2=PX early, 3=SeeYA early, 4=PX-only Y, 5=X-only, 6=VBLANK early)
        apply_patch(patched, 0x1EFD8, "0128", enc_cmp_imm8(0, 6), "sync-1px: CMD 0x0097 allow 0..6", p_ranges)
        apply_patch(patched, 0x1EFE4, "002818bf0120", h16(0xBF00) * 3, "sync-1px: pass raw mode 0..6", p_ranges)

        dm = bytearray()
        dm += enc_movs_imm8(3, 0x5C)                   # 6.03ms (stock)
        dm += enc_cmp_imm8(0, 6)                       # mode 6?
        dm += h16(0xBF08)                              # it eq
        dm += enc_movs_imm8(3, 0x7C)                   # 8.13ms (VBLANK-early)
        dm += h16(0x041B)                              # lsls r3, r3, #16 (invalid sentinel for both caches)
        dm += h16(0x654B)                              # str r3, [r1, #0x54] (last_seeya_key = sentinel)
        dm += h16(0x65CB)                              # str r3, [r1, #0x5c] (last_px = sentinel)
        dm += enc_movw(2, 0x0524)                      # movw r2, #0x524
        dm += enc_movt(2, 0x2000)                      # movt r2, #0x2000
        dm += h16(0x6013)                              # str r3, [r2]
        assert len(dm) == 24
        orig_dm = bytes(stock[va_to_off(0x2FE2A) : va_to_off(0x2FE42)])
        apply_patch(patched, 0x2FE2A, orig_dm.hex(), bytes(dm), "sync-1px: mode setter + force resync + mode 6 VBLANK", p_ranges)

        s1_base = 0x30182
        s1 = bytearray()

        def s1_va() -> int:
            return s1_base + len(s1)

        s1 += h32(0xF8BD, 0x0094)                      # ldrh.w r0, [sp, #0x94]
        s1 += h32(0xF89D, 0x2092)                      # ldrb.w r2, [sp, #0x92]
        s1 += enc_cmp_imm8(2, 0)
        s1 += h16(0xBF08)
        s1 += h16(0x4240)                              # rsbeq r0, r0, #0
        s1 += h32(0xF8BD, 0x1098)                      # ldrh.w r1, [sp, #0x98]
        s1 += h32(0xF89D, 0x2096)                      # ldrb.w r2, [sp, #0x96]
        s1 += enc_cmp_imm8(2, 0)
        s1 += h16(0xBF08)
        s1 += h16(0x4249)                              # rsbeq r1, r1, #0
        s1 += h16(0x104A)                              # asrs r2, r1, #1 (cur_sy = floor(L_y / 2))
        s1 += h32(0xF001, 0x0301)                      # and.w r3, r1, #1
        s1 += h16(0x425B)                              # rsbs r3, r3, #0 (cur_px = -(L_y & 1))
        s1 += enc_movw(4, 0x5104)
        s1 += enc_movt(4, 0x2001)
        s1 += h32(0xF814, 0x5C04)                      # ldrb.w r5, [r4, #-4] (mode)
        s1 += h32(0xF9B4, 0xC000)                      # ldrsh.w r12, [r4, #0] (prev_sy)
        s1 += h32(0xF9B4, 0x1002)                      # ldrsh.w r1, [r4, #2]  (prev_px)
        s1 += h16(0x8022)                              # strh r2, [r4, #0]
        s1 += h16(0x8063)                              # strh r3, [r4, #2]
        s1 += enc_cmp_imm8(5, 2)                       # Mode 2: PX 1 frame early
        s1 += h16(0xBF08)
        s1 += h16(0x4662)                              # moveq r2, r12
        s1 += enc_cmp_imm8(5, 3)                       # Mode 3: SeeYA 1 frame early
        s1 += h16(0xBF08)
        s1 += h16(0x460B)                              # moveq r3, r1
        s1 += enc_cmp_imm8(5, 4)                       # Mode 4: PX8618-only Y
        s1 += h16(0xBF08)
        s1 += enc_movs_imm8(2, 0)
        s1 += enc_cmp_imm8(5, 5)                       # Mode 5: X-only
        s1 += h16(0xBF04)
        s1 += enc_movs_imm8(2, 0)
        s1 += enc_movs_imm8(3, 0)
        s1 += h16(0x6DA1)                              # ldr r1, [r4, #0x58] (last_px)
        s1 += h16(0x428B)                              # cmp r3, r1
        beq_skip_px_off = len(s1)
        s1 += h16(0xBF00)
        s1 += h16(0x65A3)                              # str r3, [r4, #0x58]
        s1 += h16(0x9002)                              # str r0, [sp, #8]
        s1 += h16(0x9203)                              # str r2, [sp, #12]
        s1 += h16(0x461D)                              # mov r5, r3
        s1 += enc_movs_imm8(0, 0)
        s1 += h16(0x4629)
        s1 += enc_bl(s1_va(), 0x2AD92)                 # PX8618 chip 0
        s1 += enc_movs_imm8(0, 1)
        s1 += h16(0x4629)
        s1 += enc_bl(s1_va(), 0x2AD92)                 # PX8618 chip 1
        s1 += h16(0x9802)
        s1 += h16(0x9A03)
        s1[beq_skip_px_off : beq_skip_px_off + 2] = enc_b_cond16(s1_base + beq_skip_px_off, s1_va(), 0)
        s1 += h16(0x4601)
        s1 += enc_cmp_imm8(1, 0)
        s1 += h16(0xBFB4)
        s1 += enc_movs_imm8(0, 0)
        s1 += enc_movs_imm8(0, 1)
        s1 += h16(0xBFB8)
        s1 += h16(0x4249)
        s1 += h16(0x4613)
        s1 += enc_cmp_imm8(3, 0)
        s1 += h16(0xBFB4)
        s1 += enc_movs_imm8(2, 0)
        s1 += enc_movs_imm8(2, 1)
        s1 += h16(0xBFB8)
        s1 += h16(0x425B)
        s1 += h32(0xEA43, 0x2582)
        s1 += h32(0xEA45, 0x25C1)
        s1 += h32(0xEA45, 0x5580)
        s1 += h32(0xF8D4, 0xC050)
        s1 += h16(0x4565)
        s1 += enc_b_cond16(s1_va(), 0x30262, 0)
        s1 += h16(0x6525)
        s1 += h16(0x9200)
        s1 += h16(0x9301)
        s1 += h16(0x9002)
        s1 += h16(0x9103)
        s1 += enc_movw(5, 0x0A50)
        s1 += enc_movt(5, 0x2000)
        s1 += h32(0xF8D5, 0xC08C)
        s1 += h16(0x4602)
        s1 += h16(0x460B)
        s1 += h16(0x4628)
        s1 += enc_movs_imm8(1, 0)
        s1 += h16(0x47E0)
        s1 += h32(0xF8D5, 0xC08C)
        s1 += h16(0x9A02)
        s1 += h16(0x9B03)
        s1 += h16(0x4628)
        s1 += enc_movs_imm8(1, 1)
        s1 += h16(0x47E0)
        s1 += h32(0xF854, 0x0C08)
        s1 += h16(0x3001)
        s1 += h32(0xF844, 0x0C08)
        assert len(s1) == 224
        orig_s1 = bytes(stock[va_to_off(0x30182) : va_to_off(0x30262)])
        apply_patch(patched, 0x30182, orig_s1.hex(), bytes(s1), "sync-1px: synced dirty-checked 1px PX8618+SeeYA + modes 0..6", p_ranges)

    # Update container CRC-32
    p_crc = xreal_crc32(bytes(patched[8 : 8 + fw_len]))
    struct.pack_into("<I", patched, 0, p_crc)
    patched_bin.write_bytes(bytes(patched))

    # Offline diff & container audit
    assert len(patched) == EXPECTED_SIZE
    assert xreal_crc32(bytes(patched[8 : 8 + fw_len])) == struct.unpack("<I", patched[:4])[0]
    assert patched[4:64] == stock[4:64], "Header bytes [4..64] unexpectedly modified!"

    allowed = set(range(0, 4))
    for s_off, e_off, _, _ in p_ranges:
        allowed.update(range(s_off, e_off))
    actual_diffs = {i for i in range(EXPECTED_SIZE) if patched[i] != stock[i]}
    unexpected = actual_diffs - allowed
    assert not unexpected, f"Unexpected modified offsets: {[hex(x) for x in sorted(unexpected)[:16]]}"

    print(f"[OK] Built patched image  : {patched_bin} (ver=19.1.01.125_202606{ver_suffix}, CRC=0x{p_crc:08X}, MD5={hashlib.md5(patched).hexdigest()})")
    print(f"[OK] Diff audit           : {len(actual_diffs)} total bytes modified across {len(p_ranges)} patches + 4B CRC (0 unexpected bytes)")

    if not args.no_objdump:
        objdump_cmd = find_objdump()
        if not objdump_cmd:
            print("[WARN] LLVM objdump not found; skipping disassembly check (pass --no-objdump to silence).")
            return 0

        build_elf(bytes(patched), patched_elf)
        verify_regions = [
            ("Patch 2: Boot default AI-HDR (0x22EC0..0x22EE4)", 0x22EC0, 0x22EE4),
            ("Patch 4a: stab ON keep DE0F (0x22E1C..0x22E30)", 0x22E1C, 0x22E30),
            ("Patch 4b: stab OFF target DE15 (0x22E76..0x22E94)", 0x22E76, 0x22E94),
            ("Patch 4c: fallback 22fd8 keep DE0F (0x2301A..0x2302A)", 0x2301A, 0x2302A),
            ("Patch 1 + Code Cave (0x2303E..0x230A4)", 0x2303E, 0x230A4),
            ("Patch 4d: fallback 230a4 keep DE0F (0x230F2..0x23104)", 0x230F2, 0x23104),
            ("Patch 3: OSD stab toggle (0x28176..0x2819A)", 0x28176, 0x2819A),
            ("Patch 5: State 3 on_enter (0x2D31A..0x2D328)", 0x2D31A, 0x2D328),
        ]
        if follow_cfg is not None:
            if follow_cfg.get("mode") == "deadzone":
                verify_regions.append(("Patch 7: Deadzone init (0x1D80C..0x1D828)", 0x1D80C, 0x1D828))
                verify_regions.append(("Patch 7: Deadzone loop + tail (0x1D84C..0x1D8C4)", 0x1D84C, 0x1D8C4))
            else:
                verify_regions.append(("Patch 7: Follow symmetric pitch k2 (0x1D84C..0x1D870)", 0x1D84C, 0x1D870))
        if args.no_bfi:
            verify_regions.append(("Patch 8: 94% high-persistence OLED (0x2F078..0x2F0C8)", 0x2F078, 0x2F0C8))
        if args.shift_mode == "no-px":
            verify_regions.append(("Patch 9: Pure SeeYa shift (0x30182..0x30210)", 0x30182, 0x30210))
        elif args.shift_mode == "x-only":
            verify_regions.append(("Patch 9a: X-only toggle reset (0x2FD32..0x2FD68)", 0x2FD32, 0x2FD68))
            verify_regions.append(("Patch 9b: X-only dirty-checked shift (0x30180..0x30268)", 0x30180, 0x30268))
        elif args.shift_mode == "sync-1px":
            verify_regions.append(("Patch 9a: Sync-1px toggle reset (0x2FD32..0x2FD68)", 0x2FD32, 0x2FD68))
            verify_regions.append(("Patch 9b: Sync-1px CMD 0x0097 (0x1EFD6..0x1EFF4)", 0x1EFD6, 0x1EFF4))
            verify_regions.append(("Patch 9c: Sync-1px mode setter (0x2FE20..0x2FE46)", 0x2FE20, 0x2FE46))
            verify_regions.append(("Patch 9d: Sync-1px shift body (0x30180..0x30268)", 0x30180, 0x30268))

        full_disasm = []
        for title, s_va, e_va in verify_regions:
            out = objdump_range(objdump_cmd, patched_elf, s_va, e_va)
            assert "<unknown>" not in out, f"Invalid instruction detected in {title}!\n{out}"
            for line in out.splitlines():
                if re.match(r"^\s*[0-9a-f]+:", line):
                    full_disasm.append(line)

        joined = "\n".join(full_disasm)
        required_patterns = [
            r"22ed2:.*\bbl\s+0x23042\b",
            r"22e26:.*\bnop\b",
            r"22e7a:.*\bmovw\s+r1,\s+#0xde15\b",
            r"23022:.*\bnop\b",
            r"2303e:.*\bb\.w\s+0x22fd8\b",
            r"23042:.*\bstrb\s+r0,\s+\[r1\]",
            r"23044:.*\bmovs\s+r2,\s+#0x3\b",
            r"23046:.*\bstrb\s+r2,\s+\[r4\]",
            r"23048:.*\bbx\s+lr\b",
            r"2304a:.*\bmovw\s+r1,\s+#0xde0f\b",
            r"2305e:.*\bb\.w\s+0x2354a\b",
            r"23062:.*\bpush\s+\{r3,\s+lr\}",
            r"23064:.*\bbl\s+0x23116\b",
            r"23072:.*\bcbnz\s+r0,\s+0x2309a\b",
            r"23078:.*\bbeq\s+0x2309a\b",
            r"2307c:.*\bcbnz\s+r0,\s+0x2309a\b",
            r"23088:.*\bcmp\.w\s+r0,\s+#0x780\b",
            r"2308c:.*\bbne\s+0x2309a\b",
            r"23090:.*\bcbnz\s+r0,\s+0x2309a\b",
            r"23096:.*\bbl\s+0x234f0\b",
            r"2309a:.*\bpop\s+\{r3,\s+pc\}",
            r"230fa:.*\bnop\b",
            r"28180:.*\bbl\s+0x2304a\b",
            r"2d320:.*\bbl\s+0x23062\b",
        ]
        if follow_cfg is not None:
            clamps = struct.unpack_from("<ffff", patched, va_to_off(0x12870))
            assert clamps == (follow_cfg["max_x"], follow_cfg["max_y"], -follow_cfg["max_y"], -follow_cfg["max_x"])
            if follow_cfg.get("mode") == "deadzone":
                required_patterns.extend([
                    r"1d810:.*\bvmov\.f32\s+s9,\s+#5\.000000e-01\b",
                    r"1d822:.*\bvmov\.f32\s+s8,\s+#2\.500000e\+00\b",
                    r"1d864:.*\bcmp\s+r0,\s+#0x2\b",
                    r"1d868:.*\bvabs\.f32\s+s12,\s+s14\b",
                    r"1d87a:.*\bvfma\.f32\s+s15,\s+s12,\s+s8\b",
                    r"1d888:.*\bvmovgt\.f32\s+s15,\s+s9\b",
                    r"1d894:.*\bb\s+0x1d8ba\b",
                    r"1d8be:.*\bbne\s+0x1d896\b",
                ])
            else:
                required_patterns.append(r"1d854:.*\bb\s+0x1d864\b")
        if args.no_bfi:
            required_patterns.extend([
                r"2f080:.*\bmovs\s+r0,\s+#0x0\b",
                r"2f096:.*\bmovs\s+r0,\s+#0x0\b",
            ])
        if args.shift_mode == "no-px":
            required_patterns.extend([
                r"30186:.*\bb\s+0x30194\b",
                r"301a4:.*\bb\s+0x301b2\b",
                r"301ec:.*\bmovs\s+r0,\s+#0x0\b",
                r"30200:.*\bmovs\s+r0,\s+#0x0\b",
            ])
        elif args.shift_mode == "x-only":
            required_patterns.extend([
                r"2fd52:.*\bstr\s+r1,\s+\[r0,\s+#0x50\]",
                r"2fd58:.*\bbl\s+0x2ad92\b",
                r"2fd60:.*\bbl\s+0x2ad92\b",
                r"30182:.*\bldrb\.w\s+r0,\s+\[sp,\s+#0x92\]",
                r"30192:.*\bmovs\s+r3,\s+#0x0\b",
                r"301ae:.*\bbeq\s+0x30262\b",
                r"301ce:.*\bblx\s+r12\b",
                r"301dc:.*\bblx\s+r12\b",
            ])
        elif args.shift_mode == "sync-1px":
            required_patterns.extend([
                r"2fd58:.*\bbl\s+0x2ad92\b",
                r"1efd8:.*\bcmp\s+r0,\s+#0x6\b",
                r"2fe30:.*\bmoveq\s+r3,\s+#0x7c\b",
                r"3019e:.*\basrs\s+r2,\s+r1,\s+#0x1\b",
                r"301a4:.*\brsbs\s+r3,\s+r3,\s+#0\b",
                r"\bbl\s+0x2ad92\b",
                r"\bbeq\s+0x30262\b",
                r"\bblx\s+r12\b",
            ])

        for pat in required_patterns:
            assert re.search(pat, joined), f"Disassembly verification failed for pattern: {pat}"
        patched_elf.unlink(missing_ok=True)
        print(f"[PASS] All {len(required_patterns)} Thumb-2 disassembly & branch-target assertions PASSED!")

    return 0


if __name__ == "__main__":
    sys.exit(main())
