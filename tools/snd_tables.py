#!/usr/bin/env python3
"""List the tables of Vesperia's Xbox 360 sound containers: `StrConfig.stp` (SPKD) and `*.se3` (SE3).

    snd_tables.py <StrConfig.stp | file.se3> [...]

Layouts, measured on the Japan disc (docs/data.md):
  SPKD: 0x00 "SPKD", u32 BE 0x0C, 0, u32 BE 0x20 (header size), 0; then 0x20-byte entries up to the first section:
        char name[16], u32 BE count (1 for MUSIC, 4 for the voice streams), three u32 BE section offsets into the file
        (the last entry of a stream may repeat the first when the stream is empty; 0xFFFFFFFF = absent).
  SE3:  0x00 "SE3 ", u32 LE size of the ELBP block, u32 BE 0x10, u32 BE 0x1800 (offset of the data block), 0x10 "ELBP",
        u32 BE entry count, then count x 0x30 bytes: char name[0x20] (`VB01_0101`, ...) and 16 zero bytes.
        The block at 0x1800 starts u32 BE 0x00020100, 0, 0x20, count, then offsets.
The section payloads of SPKD and the data block of SE3 are not decoded.
"""
from __future__ import annotations

import struct
import sys
from pathlib import Path


def parse_spkd(data: bytes) -> list[tuple[str, int, tuple[int, int, int]]]:
    if data[:4] != b"SPKD":
        raise ValueError("not an SPKD file")
    version, zero, hsize, zero2 = struct.unpack_from(">4I", data, 4)
    if (version, zero, hsize, zero2) != (0xC, 0, 0x20, 0):
        raise ValueError("unexpected SPKD header words")
    first = struct.unpack_from(">I", data, hsize + 0x14)[0]
    if first < hsize or first > len(data):
        raise ValueError("first section lies outside the file")
    entries = []
    for off in range(hsize, first, 0x20):
        name = data[off : off + 16].split(b"\0")[0].decode("ascii")
        count, *offs = struct.unpack_from(">4I", data, off + 16)
        entries.append((name, count, tuple(offs[:3])))
    return entries


def parse_se3(data: bytes) -> list[str]:
    if data[:4] != b"SE3 " or data[0x10:0x14] != b"ELBP":
        raise ValueError("not an SE3 file")
    block = struct.unpack_from("<I", data, 4)[0]
    count = struct.unpack_from(">I", data, 0x14)[0]
    if block != 8 + 0x30 * count or 0x18 + 0x30 * count > len(data):
        raise ValueError("ELBP size does not match the entry count")
    return [data[0x18 + i * 0x30 : 0x18 + i * 0x30 + 0x20].split(b"\0")[0].decode("ascii") for i in range(count)]


def main(argv: list[str]) -> int:
    if len(argv) < 2:
        print(__doc__, file=sys.stderr)
        return 2
    rc = 0
    for a in argv[1:]:
        data = Path(a).read_bytes()
        try:
            if data[:4] == b"SPKD":
                print(f"{a}: SPKD")
                for name, count, offs in parse_spkd(data):
                    print(f"  {name:<10} {count} " + " ".join(f"{o:#010x}" for o in offs))
            else:
                names = parse_se3(data)
                print(f"{a}: SE3, {len(names)} entries: {names[0]} .. {names[-1]}")
        except ValueError as e:
            print(f"{a}: {e}", file=sys.stderr)
            rc = 1
    return rc


if __name__ == "__main__":
    sys.exit(main(sys.argv))
