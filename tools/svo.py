#!/usr/bin/env python3
"""List the entries of a Vesperia `.svo` container (FPS4 archive). Reads the header only; never decrypts or extracts.

    svo.py <file.svo> [...]

Layout (measured on the Xbox 360 and PS3 dumps, big-endian; a little-endian header is detected too), see docs/svo.md:
    0x00 "FPS4"   0x04 entry count   0x08 header size   0x0C data alignment   0x10 u16 entry size, u16 field mask
    0x14 unknown  0x18 end of the entry table
    entry, fields in mask-bit order: 0x1 u32 offset, 0x2 u32 padded size, 0x4 u32 size, 0x8 char name[32],
    every other set bit one unknown u32 (kept in `Entry.extra`); the sum must equal the entry size (0x2C in all samples)
The last entry has no name: its offset is the end of the archive. Mask 0x0F is the `.svo` layout, 0x8D `LIB_DATA/SYSPACK.DAT`.
"""
from __future__ import annotations

import struct
import sys
from dataclasses import dataclass
from pathlib import Path

MASK_KNOWN = 0x0F  # offset, padded size, size, name: the layout of `.svo`
ENTRY_SIZE = 0x2C
HEADER_SIZE = 0x1C
FIELD_SIZE = {0x1: 4, 0x2: 4, 0x4: 4, 0x8: 32}  # any other bit: 4 bytes, content unknown


@dataclass
class Entry:
    name: str
    offset: int
    padded_size: int
    size: int
    extra: tuple[int, ...] = ()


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
    bits = [1 << i for i in range(16) if mask & (1 << i)]
    if not mask & 0x1 or not mask & 0x8 or sum(FIELD_SIZE.get(b, 4) for b in bits) != esize:
        raise ValueError(f"unsupported entry layout (size {esize:#x}, mask {mask:#x})")
    if len(head) < HEADER_SIZE + count * esize:
        raise ValueError("header shorter than the entry table")
    entries = []
    for i in range(count):
        pos, fields, extra = HEADER_SIZE + i * esize, {}, []
        for b in bits:
            if b == 0x8:
                fields[b] = head[pos : pos + 32].split(b"\0")[0].decode("latin1")
                pos += 32
            else:
                v = struct.unpack_from(f"{endian}I", head, pos)[0]
                fields[b] = v
                pos += 4
                if b not in (0x1, 0x2, 0x4):
                    extra.append(v)
        size = fields.get(0x4, fields.get(0x2, 0))
        entries.append(Entry(fields[0x8], fields[0x1], fields.get(0x2, size), size, tuple(extra)))
    last = entries.pop()
    if last.name or last.size:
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
        esize = struct.unpack_from(">H" if count < 0x10000 and head[4] == 0 else "<H", head, 0x10)[0]
        f.seek(0)
        svo = parse(f.read(HEADER_SIZE + count * esize))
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
