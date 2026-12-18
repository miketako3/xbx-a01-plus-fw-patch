#!/usr/bin/env python3
"""
Deterministic offline MCU firmware patcher & verifier for XREAL xbx a01+ (helen_pro / P1012010).

Target stock MCU image ONLY:
  - Version : 19.1.01.125_20260624
  - Size    : 190,520 bytes
  - MD5     : 71fae50e9030ff2ac4b9f6191e937951
  - CRC-32  : 0x47F864C8 (poly=0xF4ACFB13, init=0, non-reflected, xorout=0)

Produces two verified images in --out-dir (default: ./build):
  1. mcu_stage0_noop.bin
     Zero executable code changes. Only alters the READ-MCU (0x0026) ASCII version
     suffix ("20260624" -> "20260625") and updates the container CRC-32.
     Recommended as a low-risk first-flash probe to verify bootloader acceptance
     and flashing/restore workflow on your unit.

  2. mcu_patched.bin
     Full minimal patch (v2, Mac + iPhone Pro compatible):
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
       - Updates READ-MCU (0x0026) suffix to "19.1.01.125_20260630" for identification.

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
    """Thumb 16-bit B<cond> (T1): cond 0=EQ, 1=NE."""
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
    """Locate an LLVM objdump binary capable of Thumbv7E-M disassembly."""
    for candidate in ("/usr/bin/objdump", "llvm-objdump", "objdump"):
        path = shutil.which(candidate) if not candidate.startswith("/") else (candidate if Path(candidate).exists() else None)
        if not path:
            continue
        try:
            res = subprocess.run([path, "--version"], capture_output=True, text=True, check=False)
            if "LLVM" in res.stdout or "Apple" in res.stdout:
                return [path, "-d", "--triple=thumbv7em-none-eabi"]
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
    parser.add_argument("--no-objdump", action="store_true",
                        help="Skip LLVM objdump disassembly verification")
    args = parser.parse_args()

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
    patched_bin = args.out_dir / "mcu_patched.bin"
    patched_elf = args.out_dir / "mcu_patched.elf"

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
    # Stage 1 (v2): Full custom MCU patch (Mac + iPhone Pro)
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

    # Apply all surgical patches with strict original-byte verification
    apply_patch(patched, 0x2303E, orig_clone.hex(), enc_b_w(0x2303E, 0x22FD8) + cave_blob, "dedup 0x2303E + 98B code cave", p_ranges)
    apply_patch(patched, 0x22ED2, "20700870", enc_bl(0x22ED2, VA_CAVE_INIT_DE0F), "boot default AI-HDR hook", p_ranges)
    apply_patch(patched, 0x28180, "fbf7e3f9", enc_bl(0x28180, VA_CAVE_FIX_HDR_STAB), "OSD stab HDR preserve hook", p_ranges)
    apply_patch(patched, 0x22E26, "0170", h16(0xBF00), "stab ON: keep RAM DE0F", p_ranges)
    apply_patch(patched, 0x22E7A, "4df60f61", enc_movw(1, 0xDE15), "stab OFF: target DE15 not DE0F", p_ranges)
    apply_patch(patched, 0x23022, "0670", h16(0xBF00), "fallback 22fd8: keep RAM DE0F", p_ranges)
    apply_patch(patched, 0x230FA, "0470", h16(0xBF00), "fallback 230a4: keep RAM DE0F", p_ranges)
    apply_patch(patched, 0x2D320, "f5f7f9fe", enc_bl(0x2D320, VA_CAVE_ON_ACTIVE), "State 3 auto-stab hook", p_ranges)
    apply_patch(patched, 0x1A87A, "3234", b"30", "patched v2 version suffix 24->30", p_ranges)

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

    print(f"[OK] Built Stage 1 patched: {patched_bin} (CRC=0x{p_crc:08X}, MD5={hashlib.md5(patched).hexdigest()})")
    print(f"[OK] Diff audit: {len(actual_diffs)} total bytes modified across {len(p_ranges)} patches + 4B CRC (0 unexpected bytes)")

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
        for pat in required_patterns:
            assert re.search(pat, joined), f"Disassembly verification failed for pattern: {pat}"
        patched_elf.unlink(missing_ok=True)
        print(f"[PASS] All {len(required_patterns)} Thumb-2 disassembly & branch-target assertions PASSED!")

    return 0


if __name__ == "__main__":
    sys.exit(main())
