#!/usr/bin/env python3
"""Generate the H12D0 factory loader's slot A activation header.

Write the raw application at 0x08006000 and verify it before writing this
header at 0x08005000. See docs/install.md for the installation sequence.
"""
import argparse
from pathlib import Path
import struct
import zlib


SLOT_BASE = 0x08006000
SLOT_SIZE = 0xCF000
MAGIC = 0x51525251


def slot_header(payload, sequence=2):
    if not 8 <= len(payload) <= SLOT_SIZE:
        raise ValueError("application doesn't fit slot A")
    sp, reset = struct.unpack_from("<II", payload)
    if not (0x20000000 < sp <= 0x20080000 and sp % 8 == 0):
        raise ValueError("invalid initial stack pointer")
    if not (reset & 1 and SLOT_BASE <= reset - 1 < SLOT_BASE + len(payload)):
        raise ValueError("invalid slot A reset vector")
    header = struct.pack(
        "<11I32s", 0x4C, sequence, 0xD0000, len(payload), 0x5000,
        0x4000, 0x20, zlib.crc32(payload), MAGIC, 0, 0xD02E83, b"H12D0",
    )
    return (header + struct.pack("<II", zlib.crc32(header), MAGIC)).ljust(4096, b"\xff")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--sequence", type=int, default=2)
    args = parser.parse_args()
    payload = args.binary.read_bytes()
    args.output.write_bytes(slot_header(payload, args.sequence))
    print(f"{args.output}: sequence {args.sequence}, {len(payload)} bytes, CRC32 {zlib.crc32(payload):08x}")


if __name__ == "__main__":
    main()
