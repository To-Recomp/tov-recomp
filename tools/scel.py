#!/usr/bin/env python3
"""List the entry table of a Vesperia `SCENARIO.DAT` / `scenario_*.dat` (TO8SCEL container). Header and table only; payloads are not read.

    scel.py <file.dat> [...]

Layout (big-endian), measured on the Xbox 360 Japan/Europe and PS3 files, see docs/data.md:
    0x00 "TO8SCEL\\0"   0x08 file size   0x0C header size (0x20)   0x10 entry count   0x14 offset of the first payload
    0x18 file size, little-endian (copy)
    table at 0x20, 0x20 bytes per entry: u32 offset (from the first payload), u32 size, u32 size2, five zero words
The meaning of `size2` and the payload format are not established (`size2` is larger than `size` in the samples).
"""
from __future__ import annotations

import struct
import sys
from dataclasses import dataclass
from pathlib import Path

MAGIC = b"TO8SCEL\0"
ENTRY = 0x20


@dataclass
class Entry:
    offset: int  # from `Scel.base`
    size: int
    size2: int


@dataclass
class Scel:
    file_size: int
    base: int
    entries: list[Entry]


def parse(head: bytes) -> Scel:
    """`head` must cover the header and the whole table (`base` bytes)."""
    if head[:8] != MAGIC:
        raise ValueError("not a TO8SCEL container")
    file_size, hsize, count, base = struct.unpack_from(">IIII", head, 8)
    if hsize != 0x20 or hsize + count * ENTRY != base:
        raise ValueError("entry table does not end at the first payload")
    if len(head) < base:
        raise ValueError("header shorter than the entry table")
    entries = []
    for i in range(count):
        off, size, size2, *rest = struct.unpack_from(">8I", head, hsize + i * ENTRY)
        if any(rest[:5]):
            raise ValueError(f"entry {i}: non-zero reserved words")
        entries.append(Entry(off, size, size2))
    return Scel(file_size, base, entries)


def read_scel(path: Path) -> Scel:
    with path.open("rb") as f:
        head = f.read(0x18)
        if head[:8] != MAGIC:
            raise ValueError("not a TO8SCEL container")
        base = struct.unpack_from(">I", head, 0x14)[0]
        f.seek(0)
        scel = parse(f.read(base))
    total = path.stat().st_size
    if scel.file_size != total:
        raise ValueError(f"header says {scel.file_size} bytes, file has {total}")
    for i, e in enumerate(scel.entries):
        if scel.base + e.offset + e.size > total:
            raise ValueError(f"entry {i}: runs past the end of the file")
    return scel


def main(argv: list[str]) -> int:
    if len(argv) < 2:
        print(__doc__, file=sys.stderr)
        return 2
    rc = 0
    for a in argv[1:]:
        try:
            scel = read_scel(Path(a))
        except ValueError as e:
            print(f"{a}: {e}", file=sys.stderr)
            rc = 1
            continue
        print(f"{a}: {len(scel.entries)} entries, first payload at {scel.base:#x}")
        for i, e in enumerate(scel.entries):
            print(f"  {i:5} {scel.base + e.offset:#012x} {e.size:>10} {e.size2:>10}")
    return rc


if __name__ == "__main__":
    sys.exit(main(sys.argv))
