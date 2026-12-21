#!/usr/bin/env python3
"""List the entries of a Vesperia `.svo` container (FPS4 archive). Reads the header only; never decrypts or extracts.

    svo.py <file.svo> [...]

Layout (measured on the Xbox 360 and PS3 dumps, big-endian; a little-endian header is detected too), see docs/svo.md:
    0x00 "FPS4"   0x04 entry count   0x08 header size   0x0C data alignment   0x10 u16 entry size, u16 field mask
    0x14 unknown  0x18 end of the entry table
    entry (mask 0xF, 0x2C bytes): u32 offset, u32 padded size, u32 size, char name[32]
The last entry has no name: its offset is the end of the archive.
"""
from __future__ import annotations

import struct
import sys
from dataclasses import dataclass
from pathlib import Path

MASK_KNOWN = 0x0F  # offset, padded size, size, name
ENTRY_SIZE = 0x2C
HEADER_SIZE = 0x1C


@dataclass
class Entry:
    name: str
    offset: int
    padded_size: int
    size: int


@dataclass
class Svo:
    big_endian: bool
    alignment: int
    entries: list[Entry]  # real files, in table order
    end: int  # offset of the terminating entry


def parse(head: bytes) -> Svo:
    """Parse the entry table from the first bytes of the file (`head` must cover the whole table)."""
    if head[:4] != b"FPS4":
        raise ValueError("not an FPS4 container")
    for endian in (">", "<"):
        count, hsize, align = struct.unpack_from(f"{endian}III", head, 4)
        esize, mask = struct.unpack_from(f"{endian}HH", head, 0x10)
        if hsize == HEADER_SIZE and 0 < count < 0x100000:
            break
    else:
        raise ValueError("unrecognised FPS4 header")
    if esize != ENTRY_SIZE or mask != MASK_KNOWN:
        raise ValueError(f"unsupported entry layout (size {esize:#x}, mask {mask:#x})")
    if len(head) < HEADER_SIZE + count * esize:
        raise ValueError("header shorter than the entry table")
    entries = []
    for i in range(count):
        off, padded, size = struct.unpack_from(f"{endian}III", head, HEADER_SIZE + i * esize)
        raw = head[HEADER_SIZE + i * esize + 12 : HEADER_SIZE + (i + 1) * esize]
        entries.append(Entry(raw.split(b"\0")[0].decode("latin1"), off, padded, size))
    last = entries.pop()
    if last.name or last.padded_size or last.size:
        raise ValueError("the last entry is not a terminator")
    return Svo(endian == ">", align, entries, last.offset)


def read_svo(path: Path) -> Svo:
    with path.open("rb") as f:
        head = f.read(HEADER_SIZE)
        if head[:4] != b"FPS4":
            raise ValueError("not an FPS4 container")
        count = struct.unpack_from(">I", head, 4)[0]
        if count >= 0x10000:
            count = struct.unpack_from("<I", head, 4)[0]
        f.seek(0)
        svo = parse(f.read(HEADER_SIZE + count * ENTRY_SIZE))
    total = path.stat().st_size
    for e in svo.entries:
        if e.offset + e.size > total:
            raise ValueError(f"{e.name}: runs past the end of the file")
    if svo.end != total and svo.end > total:
        raise ValueError("terminator past the end of the file")
    return svo


def main(argv: list[str]) -> int:
    if len(argv) < 2:
        print(__doc__, file=sys.stderr)
        return 2
    rc = 0
    for a in argv[1:]:
        try:
            svo = read_svo(Path(a))
        except ValueError as e:
            print(f"{a}: {e}", file=sys.stderr)
            rc = 1
            continue
        print(f"{a}: {len(svo.entries)} entries, {'big' if svo.big_endian else 'little'}-endian, end {svo.end:#x}")
        for e in svo.entries:
            print(f"  {e.offset:#012x} {e.size:>12} {e.name}")
    return rc


if __name__ == "__main__":
    sys.exit(main(sys.argv))
