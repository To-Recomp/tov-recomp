#!/usr/bin/env python3
"""Read Vesperia's Xbox 360 sound containers: sound-effect banks (`*.se3`), `StrConfig.stp` (SPKD) and the `*.spb` streams.

    snd_tables.py <file.se3 | StrConfig.stp> [...]     list a bank / the stream table
    snd_tables.py --check <snd directory>              verify every claim below on all files of the directory

Layouts, read from the executable (guest addresses of the functions) and measured on the Japan disc, see docs/data.md.

SE3 (sub_823397A0 opens it, sub_820D9138 reads the name block, sub_823DA9C8 registers the bank):
  0x00 "SE3 ", u32 LE size of the name block, u32 BE name block offset (0x10), u32 BE bank header offset
  name block: "ELBP", u32 BE count, then count x char name[0x30]: NUL-terminated string (up to 33 characters seen), zero padded
  bank header ("nuSound2 bank", getters sub_823DB0D8..sub_823DB258): u8 endian (0 = big), u8 2, u8 1, u8 0, u32 0,
      u32 bank id, u32 tone count (= name count), u32 header size, u32 body size, u32 offset of the tone offset table (0x20),
      u32 offset of the first tone; the file is name block, padding, header (header size bytes), body (body size bytes)
  tone offset table: tone count x u32, tone offsets from the start of the bank header; a tone is
      char type[4] = "xma\\0", ..., u32 wave size (+0x14), u32 wave offset in the body (+0x18), u32 format size (+0x1C),
      0x30..0xBB voice attributes (not decoded), the format chunk (+0xBC): an XMA format (tag 0x0165, 32 bytes, or 0x0401, 44 bytes)
SPKD (`StrConfig.stp`, loaded by sub_82339190, parsed by sub_82339CF8, streams opened by sub_823399B8):
  "SPKD", u32 BE entry count, u32 0, u32 offset of the entry table (0x20), u32 0; entries of 0x20 bytes:
      char name[16], u32 4 (1 for MUSIC), u32 offsets of sections A, B, C (0xFFFFFFFF = none)
  each section is a compressed block of scel.decompress (kind 0, 1 or 3):
    A: stream index (sub_823DEC10 / sub_823DEC50): u32 size of A in 2048-byte units, u32 count, u32 size of the .spb in
       2048-byte units, u32 0, then count x u32 start of each RIFF wave in the .spb, in 2048-byte units; padded to 2048
    B: names: "SLBP", u32 count, count x char name[0x30] like the SE3 name block (sub_820D9138 reads both magics)
    C: "iPck", u32 count, u32 0x10, u32 0x10 + 4 * count, count x u32 (offset into the record area or 0xFFFFFFFF),
       then 16-byte records (sub_820DC9F0); the meaning of the records is not known
  the empty streams VOSCE06..VOSCE09 point all three sections at one stored, empty "iPck" block.
"""
from __future__ import annotations

import mmap
import struct
import sys
from dataclasses import dataclass, field
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import scel  # noqa: E402

NAME_ENTRY = 0x30


def parse_names(block: bytes, magic: bytes) -> list[str]:
    """A name block: `magic`, u32 BE count, count x char name[0x30] (NUL-terminated, zero padded). Raises on any other layout."""
    if block[:4] != magic:
        raise ValueError(f"expected {magic.decode()} block")
    count = struct.unpack_from(">I", block, 4)[0]
    if len(block) < 8 + NAME_ENTRY * count:
        raise ValueError(f"{magic.decode()} block shorter than its {count} entries")
    names = []
    for i in range(count):
        entry = block[8 + NAME_ENTRY * i : 8 + NAME_ENTRY * (i + 1)]
        name, nul, pad = entry.partition(b"\0")
        if not nul or any(pad):
            raise ValueError(f"{magic.decode()} entry {i}: name is not a NUL-terminated string padded with zeros")
        names.append(name.decode("ascii"))
    return names


@dataclass
class Tone:
    wave_size: int
    wave_offset: int
    fmt_size: int
    fmt_tag: int


@dataclass
class Se3:
    names: list[str]
    data_offset: int  # of the bank header, in the file
    bank_id: int
    header_size: int
    body_size: int
    tones: list[Tone] = field(default_factory=list)


def parse_se3(data: bytes) -> Se3:
    if data[:4] != b"SE3 " or len(data) < 0x10:
        raise ValueError("not an SE3 file")
    block_size = struct.unpack_from("<I", data, 4)[0]
    names_off, hdr = struct.unpack_from(">II", data, 8)
    if names_off != 0x10:
        raise ValueError("name block not at 0x10")
    names = parse_names(data[names_off:], b"ELBP")
    if block_size != 8 + NAME_ENTRY * len(names):
        raise ValueError("ELBP size does not match the entry count")
    if hdr < names_off + block_size or hdr + 0x20 > len(data):
        raise ValueError("bank header outside the file")
    if tuple(data[hdr : hdr + 4]) != (0, 2, 1, 0) or any(data[hdr + 4 : hdr + 8]):
        raise ValueError("bank header version is not 0.2.1 big-endian")
    bank_id, count, hsize, bsize, toff, first = struct.unpack_from(">6I", data, hdr + 8)
    if count != len(names):
        raise ValueError("tone count differs from the name count")
    if len(data) != hdr + hsize + bsize:
        raise ValueError("file size is not name block + header + body")
    offsets = struct.unpack_from(f">{count}I", data, hdr + toff)
    if first != (toff + 4 * count + 15) & ~15 or (count and first != offsets[0]):
        raise ValueError("first tone offset is not the end of the offset table")
    if list(offsets) != sorted(offsets):
        raise ValueError("tone offsets not ascending")
    tones = []
    for i, o in enumerate(offsets):
        t = hdr + o
        if data[t : t + 4] != b"xma\0":
            raise ValueError(f"tone {i}: type is not xma")
        size, woff, fsz = struct.unpack_from(">3I", data, t + 0x14)
        if o + 0xBC + fsz > hsize:
            raise ValueError(f"tone {i}: runs past the header")
        if woff % 2048 or size % 2048 or woff + size > bsize:
            raise ValueError(f"tone {i}: wave is not 2048-aligned or leaves the body")
        tag = struct.unpack_from(">H", data, t + 0xBC)[0]
        if (fsz, tag) not in ((32, 0x165), (44, 0x401)):
            raise ValueError(f"tone {i}: format chunk of {fsz} bytes with tag {tag:#x}")
        tones.append(Tone(size, woff, fsz, tag))
    return Se3(names, hdr, bank_id, hsize, bsize, tones)


@dataclass
class Stream:
    name: str
    count: int  # the u32 after the name: 4, or 1 for MUSIC
    sections: tuple[int, int, int]  # A, B, C offsets in the file, 0xFFFFFFFF = none


def parse_spkd(data: bytes) -> list[Stream]:
    if data[:4] != b"SPKD":
        raise ValueError("not an SPKD file")
    count, zero, eoff, zero2 = struct.unpack_from(">4I", data, 4)
    if (zero, eoff, zero2) != (0, 0x20, 0) or eoff + 0x20 * count > len(data):
        raise ValueError("unexpected SPKD header words")
    out = []
    for i in range(count):
        o = eoff + 0x20 * i
        name = data[o : o + 16].split(b"\0")[0].decode("ascii")
        n, a, b, c = struct.unpack_from(">4I", data, o + 16)
        out.append(Stream(name, n, (a, b, c)))
    return out


def read_section(data: bytes, off: int) -> bytes:
    """Decompress the section block at `off` (kind 0, 1 or 3, see scel.decompress)."""
    if off + 9 > len(data):
        raise ValueError("section outside the file")
    csize = struct.unpack_from("<I", data, off + 1)[0]
    return scel.decompress(data[off : off + 9 + csize])


def parse_index(a: bytes) -> tuple[int, list[int]]:
    """Section A: returns (size of the .spb in 2048-byte units, start of each wave in 2048-byte units)."""
    blocks, count, total, zero = struct.unpack_from(">4I", a, 0)
    if zero or len(a) != blocks * 2048 or len(a) < 16 + 4 * count:
        raise ValueError("section A header does not match its size")
    offs = list(struct.unpack_from(f">{count}I", a, 16))
    if any(a[16 + 4 * count :]):
        raise ValueError("section A has data after the table")
    if offs != sorted(set(offs)) or (offs and offs[-1] >= total):
        raise ValueError("section A offsets are not ascending inside the file")
    return total, offs


def parse_ipck(c: bytes) -> tuple[int, list[int], int]:
    """Section C: returns (count, per-entry offsets into the record area or 0xFFFFFFFF, record area offset)."""
    if c[:4] != b"iPck":
        raise ValueError("not an iPck block")
    count, off1, off2 = struct.unpack_from(">3I", c, 4)
    if off1 != 0x10 or off2 != 0x10 + 4 * count or off2 > len(c):
        raise ValueError("iPck table offsets do not match the count")
    table = list(struct.unpack_from(f">{count}I", c, off1))
    area = len(c) - off2
    if any(t != 0xFFFFFFFF and (t % 16 or t >= area) for t in table):
        raise ValueError("iPck entry points outside its record area")
    return count, table, off2


def check_se3_dir(snd: Path) -> list[str]:
    problems = []
    files = sorted(snd.glob("*.se3"))
    if not files:
        problems.append(f"{snd}: no .se3 files")
    for p in files:
        try:
            parse_se3(p.read_bytes())
        except ValueError as e:
            problems.append(f"{p.name}: {e}")
    return problems


def check_streams(snd: Path) -> list[str]:
    problems = []
    stp = snd / "StrConfig.stp"
    data = stp.read_bytes()
    try:
        streams = parse_spkd(data)
    except ValueError as e:
        return [f"{stp.name}: {e}"]
    for s in streams:
        try:
            if s.count != (1 if s.name == "MUSIC" else 4):
                raise ValueError(f"count {s.count}")
            spb = snd / f"{s.name}.spb"
            size = spb.stat().st_size
            blob = [read_section(data, o) if o != 0xFFFFFFFF else None for o in s.sections]
            a, b, c = blob
            if size == 0:
                if not (s.sections[0] == s.sections[1] == s.sections[2] and a == b == c and a[:4] == b"iPck" and parse_ipck(a)[0] == 0):
                    raise ValueError("empty .spb without the shared empty iPck block")
                continue
            assert a is not None and b is not None
            names = parse_names(b, b"SLBP")
            total, offs = parse_index(a)
            if len(offs) != len(names) or offs[0] != 0 or total * 2048 != size:
                raise ValueError("section A does not match the names or the .spb size")
            if c is not None and parse_ipck(c)[0] != len(names):
                raise ValueError("iPck count differs from the name count")
            with spb.open("rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m:
                for i, o in enumerate(offs):
                    start = o * 2048
                    end = (offs[i + 1] if i + 1 < len(offs) else total) * 2048
                    if m[start : start + 4] != b"RIFF" or start + 8 + struct.unpack_from("<I", m, start + 4)[0] > end:
                        raise ValueError(f"wave {i} at {start:#x} is not a RIFF that fits before the next one")
        except (ValueError, OSError) as e:
            problems.append(f"{s.name}: {e}")
    return problems


def main(argv: list[str]) -> int:
    args = argv[1:]
    if len(args) == 2 and args[0] == "--check":
        snd = Path(args[1])
        problems = check_se3_dir(snd) + check_streams(snd)
        banks = len(list(snd.glob("*.se3")))
        print(f"{snd}: {banks} SE3 banks, {len(parse_spkd((snd / 'StrConfig.stp').read_bytes()))} streams, {len(problems)} problems")
        for p in problems:
            print(f"  {p}")
        return int(bool(problems))
    if not args or args[0] == "--check":
        print(__doc__, file=sys.stderr)
        return 2
    rc = 0
    for a in args:
        data = Path(a).read_bytes()
        try:
            if data[:4] == b"SPKD":
                print(f"{a}: SPKD")
                for s in parse_spkd(data):
                    print(f"  {s.name:<10} {s.count} " + " ".join(f"{o:#010x}" for o in s.sections))
            else:
                bank = parse_se3(data)
                print(f"{a}: SE3 bank {bank.bank_id}, {len(bank.names)} tones: {bank.names[0]} .. {bank.names[-1]}, body {bank.body_size} bytes")
        except ValueError as e:
            print(f"{a}: {e}", file=sys.stderr)
            rc = 1
    return rc


if __name__ == "__main__":
    sys.exit(main(sys.argv))
