#!/usr/bin/env python3
"""List the entry table of a Vesperia `SCENARIO.DAT` / `scenario_*.dat` (TO8SCEL container).

    scel.py <file.dat> [...]            table only
    scel.py --check <file.dat> [...]    also decompress every payload and verify its sizes and the `TSS` magic

Layout (big-endian), measured on the Xbox 360 Japan/Europe and PS3 files, see docs/data.md:
    0x00 "TO8SCEL\\0"   0x08 file size   0x0C header size (0x20)   0x10 entry count   0x14 offset of the first payload
    0x18 file size, little-endian (copy)
    table at 0x20, 0x20 bytes per entry: u32 offset (from the first payload), u32 size, u32 size2, five zero words
`size2` is the decompressed size. A non-empty payload is `u8 1`, `u32 LE compressed size`, `u32 LE decompressed size`,
then an LZSS stream (4096-byte window, write position starting at 0xFEE, zero-filled; flag byte read LSB first, 1 = literal,
0 = two bytes b0 b1: offset = b0 | (b1 & 0xF0) << 4, length = (b1 & 0xF) + 3). Decompressed, it is a `TSS` script (docs/data.md).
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


def unpack(payload: bytes) -> bytes:
    """Decompress one non-empty payload (`u8 version 1`, `u32 LE` compressed size, `u32 LE` decompressed size, LZSS stream)."""
    if len(payload) < 9 or payload[0] != 1:
        raise ValueError("not a version 1 payload")
    csize, usize = struct.unpack_from("<II", payload, 1)
    if csize != len(payload) - 9:
        raise ValueError("compressed size does not match the entry size")
    src = memoryview(payload)[9:]
    window = bytearray(4096)
    pos = 0xFEE
    out = bytearray()
    i = 0
    while len(out) < usize:
        if i >= len(src):
            raise ValueError("stream ends before the decompressed size")
        flags = src[i]
        i += 1
        for bit in range(8):
            if len(out) >= usize:
                break
            if i >= len(src):
                raise ValueError("stream ends before the decompressed size")
            if flags >> bit & 1:
                chunk = (src[i],)
                i += 1
            else:
                b0, b1 = src[i], src[i + 1]
                i += 2
                start = b0 | (b1 & 0xF0) << 4
                chunk = tuple(window[(start + k) & 0xFFF] for k in range((b1 & 0xF) + 3))
            for c in chunk:
                out.append(c)
                window[pos] = c
                pos = (pos + 1) & 0xFFF
    return bytes(out[:usize])


def check(path: Path, scel: Scel) -> list[str]:
    """Decompress every payload; return one message per entry that does not match its table row."""
    problems = []
    with path.open("rb") as f:
        for i, e in enumerate(scel.entries):
            if e.size == 0:
                if e.size2:
                    problems.append(f"entry {i}: empty payload with size2 {e.size2}")
                continue
            f.seek(scel.base + e.offset)
            try:
                data = unpack(f.read(e.size))
            except ValueError as err:
                problems.append(f"entry {i}: {err}")
                continue
            if len(data) != e.size2:
                problems.append(f"entry {i}: decompressed {len(data)} bytes, table says {e.size2}")
            elif data[:4] != b"TSS\0":
                problems.append(f"entry {i}: decompressed data does not start with TSS")
    return problems


def main(argv: list[str]) -> int:
    args = argv[1:]
    verify = bool(args) and args[0] == "--check"
    if verify:
        args = args[1:]
    if not args:
        print(__doc__, file=sys.stderr)
        return 2
    rc = 0
    for a in args:
        try:
            scel = read_scel(Path(a))
        except ValueError as e:
            print(f"{a}: {e}", file=sys.stderr)
            rc = 1
            continue
        print(f"{a}: {len(scel.entries)} entries, first payload at {scel.base:#x}")
        if verify:
            problems = check(Path(a), scel)
            empty = sum(1 for e in scel.entries if e.size == 0)
            print(f"  {len(scel.entries) - empty - len(problems)} payloads decompressed, {empty} empty, {len(problems)} problems")
            for p in problems:
                print(f"  {p}")
            rc |= bool(problems)
            continue
        for i, e in enumerate(scel.entries):
            print(f"  {i:5} {scel.base + e.offset:#012x} {e.size:>10} {e.size2:>10}")
    return rc


if __name__ == "__main__":
    sys.exit(main(sys.argv))
