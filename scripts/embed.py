#!/usr/bin/env python3
"""Embed a file as a C byte array: embed.py INPUT OUTPUT.h SYMBOL"""
import sys

data = open(sys.argv[1], "rb").read()
sym = sys.argv[3]
rows = [", ".join(f"0x{b:02x}" for b in data[i:i + 16]) for i in range(0, len(data), 16)]
with open(sys.argv[2], "w") as f:
    f.write(f"/* Generated from {sys.argv[1]} by scripts/embed.py. */\n")
    f.write(f"static const unsigned char {sym}[{len(data)}] = {{\n")
    for r in rows:
        f.write(f"    {r},\n")
    f.write("};\n")
