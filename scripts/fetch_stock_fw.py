#!/usr/bin/env python3
"""
Download and verify the official stock MCU firmware (19.1.01.125_20260624)
for XREAL xbx a01+ (helen_pro / P1012010, hardwareCode=11) from XREAL's public OTA API.

This repository does NOT redistribute proprietary vendor firmware binaries.
Users fetch their own copy directly from XREAL and patch it locally.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys
import urllib.request
from pathlib import Path

OTA_API_URL = (
    "https://app-api.xreal.com/api/nebula/v1/isc/device/package"
    "?packageName=ai.nreal.web&hardwareCode=11&versionCode=1"
)
EXPECTED_VERSION = "19.1.01.125_20260624"
EXPECTED_SIZE = 190520
EXPECTED_MD5 = "71fae50e9030ff2ac4b9f6191e937951"
EXPECTED_CRC32 = 0x47F864C8


def xreal_crc32(data: bytes) -> int:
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


def main() -> int:
    parser = argparse.ArgumentParser(description="Fetch & verify stock XREAL xbx a01+ MCU firmware.")
    parser.add_argument("--output", "-o", type=Path, default=Path("fw/mcu_stock.bin"),
                        help="Destination path (default: fw/mcu_stock.bin)")
    args = parser.parse_args()

    print(f"[INFO] Querying XREAL OTA metadata API (hardwareCode=11)...")
    with urllib.request.urlopen(OTA_API_URL, timeout=20) as resp:
        meta = json.loads(resp.read().decode("utf-8"))

    if not meta.get("success") or "data" not in meta:
        print(f"[ERROR] Unexpected OTA API response: {meta}", file=sys.stderr)
        return 1

    mcu_entry = None
    for f in meta["data"].get("files", []):
        if f.get("fileType") == "mcu":
            mcu_entry = f
            break

    if not mcu_entry:
        print("[ERROR] No MCU firmware entry found in OTA package.", file=sys.stderr)
        return 1

    version = mcu_entry.get("version", "")
    url = mcu_entry.get("filePath", "")
    api_md5 = mcu_entry.get("checksum", "")
    print(f"[INFO] Found MCU package: version={version}, md5={api_md5}")

    if version != EXPECTED_VERSION or api_md5 != EXPECTED_MD5:
        print(
            f"[ERROR] Upstream OTA package changed! Got version={version} md5={api_md5}, "
            f"but this patch strictly targets {EXPECTED_VERSION} (md5={EXPECTED_MD5}).",
            file=sys.stderr,
        )
        return 1

    print(f"[INFO] Downloading {url}...")
    with urllib.request.urlopen(url, timeout=60) as resp:
        data = resp.read()

    if len(data) != EXPECTED_SIZE:
        print(f"[ERROR] Size mismatch: got {len(data)}, expected {EXPECTED_SIZE}", file=sys.stderr)
        return 1

    md5 = hashlib.md5(data).hexdigest()
    if md5 != EXPECTED_MD5:
        print(f"[ERROR] MD5 mismatch: got {md5}, expected {EXPECTED_MD5}", file=sys.stderr)
        return 1

    hdr_crc, fw_len = struct.unpack("<II", data[:8])
    calc_crc = xreal_crc32(data[8 : 8 + fw_len])
    if hdr_crc != EXPECTED_CRC32 or calc_crc != EXPECTED_CRC32:
        print(f"[ERROR] CRC mismatch: hdr=0x{hdr_crc:08X} calc=0x{calc_crc:08X}", file=sys.stderr)
        return 1

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(data)
    print(f"[OK] Saved verified stock MCU firmware to {args.output} ({len(data)} B, CRC=0x{calc_crc:08X})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
