#!/usr/bin/env python3
"""List the entry table of a Vesperia `SCENARIO.DAT` / `scenario_*.dat` (TO8SCEL container).

    scel.py <file.dat> [...]            table only
    scel.py --check <file.dat> [...]    also decompress every payload and verify its sizes and the `TSS` magic

Layout (big-endian), measured on the Xbox 360 Japan/Europe and PS3 files, see docs/data.md:
    0x00 "TO8SCEL\\0"   0x08 file size   0x0C header size (0x20)   0x10 entry count   0x14 offset of the first payload
    0x18 file size, little-endian (copy)
    table at 0x20, 0x20 bytes per entry: u32 offset (from the first payload), u32 size, u32 size2, five zero words
`size2` is the decompressed size. A non-empty payload is a compressed block, read by the executable's generic block routine
(sub_820D5528 size, sub_820D5570 decompress): `u8 kind`, `u32 LE compressed size`, `u32 LE decompressed size`, data.
kind 0 = stored, 1 = LZSS (sub_820D51C0), 3 = LZSS with run-length escape (sub_820D5348); the scenario payloads are all kind 1.
Details of the two LZSS variants are on `decompress`. Decompressed, a payload is a `TSS` script (docs/data.md, tools/tss.py).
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


def _window() -> bytearray:
    """Initial 4096-byte ring buffer, as filled by sub_820D51C0 / sub_820D5348: bytes 0..2047 are (i, 0) x 4 for i = 0..255,
    bytes 2048..3839 are (i, 255, i, 255, i, 255, i) for i = 0..255, the rest is zero (the code leaves 4078/4079..4095
    unset, they are always written before being read)."""
    w = bytearray(4096)
    for i in range(256):
        w[8 * i : 8 * i + 8] = bytes((i, 0, i, 0, i, 0, i, 0))
        w[2048 + 7 * i : 2048 + 7 * i + 7] = bytes((i, 255, i, 255, i, 255, i))
    return w


def _lzss(src: memoryview, kind: int) -> bytearray:
    """kind 1: write position starts at 4078; kind 3: 4079 and a run-length escape for matches whose length nibble is 0xF.
    Flag byte read LSB first, 1 = literal byte, 0 = two bytes b0 b1: v = b0 | (b1 & 0xF0) << 4, n = (b1 & 0xF) + 2.
    n < 17 (always for kind 1): copy n + 1 bytes from ring position v. kind 3, n == 17: run of one byte, v < 256: the byte
    is the next input byte and the run is v + 19 long; v >= 256: the byte is b0 and the run is (v >> 8) + 3 long. Every
    output byte goes into the ring as it is produced, so a match may read bytes its own copy has just written. The loop
    ends when the input is used up."""
    w = _window()
    pos = 4078 if kind == 1 else 4079
    out = bytearray()
    i = 0
    flags = 0
    while i < len(src):
        flags >>= 1
        if not flags & 0x100:
            flags = src[i] | 0xFF00
            i += 1
            if i >= len(src):
                break
        if flags & 1:
            out.append(src[i])
            w[pos] = src[i]
            pos = (pos + 1) & 0xFFF
            i += 1
            continue
        if i + 2 > len(src):
            raise ValueError("stream ends inside a reference")
        b0, b1 = src[i], src[i + 1]
        i += 2
        v = b0 | (b1 & 0xF0) << 4
        n = (b1 & 0xF) + 2
        if kind == 3 and n >= 17:
            if v < 256:
                if i >= len(src):
                    raise ValueError("stream ends inside a run")
                fill, count = src[i], v + 19
                i += 1
            else:
                fill, count = v & 0xFF, (v >> 8) + 3
            for _ in range(count):
                out.append(fill)
                w[pos] = fill
                pos = (pos + 1) & 0xFFF
        else:
            for k in range(n + 1):  # byte by byte: the source range may overlap what this very copy writes
                c = w[(v + k) & 0xFFF]
                out.append(c)
                w[pos] = c
                pos = (pos + 1) & 0xFFF
    return out


def decompress(blob: bytes) -> bytes:
    """Decompress one block (`u8 kind`, `u32 LE` compressed size, `u32 LE` decompressed size, data), the layout read by
    sub_820D5528 (size) and sub_820D5570 (decompress). Only the first `9 + compressed size` bytes of `blob` are used."""
    if len(blob) < 9:
        raise ValueError("block shorter than its 9-byte header")
    kind = blob[0]
    if struct.unpack_from(">I", blob, 0)[0] == 0x0FF512EE:
        raise ValueError("XMemCompress container (magic 0x0FF512EE) is not supported")
    csize, usize = struct.unpack_from("<II", blob, 1)
    if kind not in (0, 1, 3):
        raise ValueError(f"unsupported compression kind {kind}")
    if 9 + csize > len(blob):
        raise ValueError("compressed size runs past the block")
    src = memoryview(blob)[9 : 9 + csize]
    out = bytes(src) if kind == 0 else bytes(_lzss(src, kind))
    if len(out) != usize:
        raise ValueError(f"decompressed {len(out)} bytes, header says {usize}")
    return out


def unpack(payload: bytes) -> bytes:
    """Decompress one non-empty scenario payload: a block whose compressed size is exactly `len(payload) - 9`."""
    if len(payload) >= 9 and struct.unpack_from("<I", payload, 1)[0] != len(payload) - 9:
        raise ValueError("compressed size does not match the entry size")
    return decompress(payload)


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
            raw = f.read(e.size)
            if raw[:1] != b"\x01":
                problems.append(f"entry {i}: compression kind {raw[0] if raw else None}, expected 1")
                continue
            try:
                data = unpack(raw)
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
