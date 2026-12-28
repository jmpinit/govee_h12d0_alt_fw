#!/usr/bin/env python3
"""Prepare the FR3091E-C SDK configuration without modifying the SDK checkout."""

import argparse
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sdk", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()

    device = args.sdk / "components/drivers/device/fr30xx"
    header = (device / "fr30xx.h").read_text()
    old = "#define CHIP_SEL_FR3068EC_V1"
    new = "//#define CHIP_SEL_FR3091EC"
    if header.count(old) != 1 or header.count(new) != 1:
        raise ValueError("unexpected SDK chip-selection header")
    header = header.replace(old, "//" + old).replace(new, new[2:])

    args.output.mkdir(parents=True, exist_ok=True)
    (args.output / "fr30xx.h").write_text(header)


if __name__ == "__main__":
    main()
