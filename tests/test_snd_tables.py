import struct
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import snd_tables  # noqa: E402


def names_block(magic: bytes, names: list[str]) -> bytes:
    return magic + struct.pack(">I", len(names)) + b"".join(n.encode().ljust(0x30, b"\0") for n in names)


def se3(names: list[str], waves: list[tuple[int, int]], fmt: tuple[int, int] = (32, 0x165)) -> bytes:
    """A bank with one tone per name; `waves` = (size, offset in the body)."""
    count = len(names)
    tone_len = 0xBC + fmt[0]
    first = (0x20 + 4 * count + 15) & ~15
    hsize = (first + count * (tone_len + 4) + 2047) & ~2047
    body = max(o + s for s, o in waves)
    head = bytes((0, 2, 1, 0)) + struct.pack(">7I", 0, 3, count, hsize, body, 0x20, first)  # zero word, bank id 3, ...
    table = b"".join(struct.pack(">I", first + i * (tone_len + 4)) for i in range(count))
    tones = b""
    for i, (size, off) in enumerate(waves):
        tone = b"xma\0" + bytes(16) + struct.pack(">3I", size, off, fmt[0])
        tone = tone.ljust(0xBC, b"\0") + struct.pack(">H", fmt[1]) + bytes(fmt[0] - 2)
        tones += tone.ljust(tone_len + 4, b"\0")
    header = (head + bytes(0x20 - len(head)) + table).ljust(first, b"\0") + tones
    block = names_block(b"ELBP", names)
    start = 0x10 + len(block)
    data_off = (start + 2047) & ~2047
    out = b"SE3 " + struct.pack("<I", len(block)) + struct.pack(">II", 0x10, data_off) + block
    return out.ljust(data_off, b"\0") + header.ljust(hsize, b"\0") + bytes(body)


def test_parse_se3_reads_names_header_and_tones():
    long_name = "S" * 33  # as long as the longest on disc: no terminator inside the first 0x20 bytes
    bank = snd_tables.parse_se3(se3(["VB01_0101", long_name], [(2048, 0), (4096, 2048)]))
    assert bank.names == ["VB01_0101", long_name]
    assert (bank.bank_id, bank.body_size) == (3, 6144)
    assert [(t.wave_size, t.wave_offset, t.fmt_tag) for t in bank.tones] == [(2048, 0, 0x165), (4096, 2048, 0x165)]
    assert snd_tables.parse_se3(se3(["A"], [(2048, 0)], fmt=(44, 0x401))).tones[0].fmt_size == 44


@pytest.mark.parametrize(
    "mutate, message",
    [
        (lambda d: struct.pack_into("<I", d, 4, 99), "does not match"),
        (lambda d: d.__setitem__(slice(0x10, 0x14), b"SLBP"), "expected ELBP"),
        (lambda d: d.__delitem__(slice(-1, None)), "file size"),
    ],
)
def test_parse_se3_rejects_inconsistent_files(mutate, message):
    data = bytearray(se3(["A", "B"], [(2048, 0), (2048, 2048)]))
    mutate(data)
    with pytest.raises(ValueError, match=message):
        snd_tables.parse_se3(bytes(data))


def test_parse_se3_rejects_bad_tones():
    with pytest.raises(ValueError, match="2048-aligned"):
        snd_tables.parse_se3(se3(["A"], [(2000, 0)]))
    with pytest.raises(ValueError, match="tag 0x166"):
        snd_tables.parse_se3(se3(["A"], [(2048, 0)], fmt=(32, 0x166)))


def block(kind: int, payload: bytes, usize: int | None = None) -> bytes:
    return bytes([kind]) + struct.pack("<II", len(payload), len(payload) if usize is None else usize) + payload


def index_section(offsets: list[int], total: int) -> bytes:
    a = struct.pack(">4I", 1, len(offsets), total, 0) + b"".join(struct.pack(">I", o) for o in offsets)
    return a.ljust(2048, b"\0")


def ipck(count: int) -> bytes:
    return b"iPck" + struct.pack(">3I", count, 0x10, 0x10 + 4 * count) + b"".join(struct.pack(">I", 16 * i) for i in range(count)) + bytes(16 * count)


def riff(size: int) -> bytes:
    return b"RIFF" + struct.pack("<I", size - 8) + b"WAVEfmt " + bytes(size - 16)


def make_snd(tmp_path: Path, spb_waves: bool = True) -> Path:
    """A StrConfig.stp with MUSIC (2 waves) and an empty stream, and the matching .spb files."""
    names = names_block(b"SLBP", ["MUS_A", "MUS_B"])
    empty = block(0, ipck(0))
    sections: list[bytes] = []
    entries = []
    base = 0x20 + 0x20 * 2
    cursor = base
    # MUSIC: A is stored, B is LZSS kind 1 made of literals, no C
    a = block(0, index_section([0, 2], 4))
    b = block(1, b"".join(bytes([0xFF]) + names[i : i + 8] for i in range(0, len(names), 8)), len(names))
    music = (cursor, cursor + len(a), 0xFFFFFFFF)
    sections += [a, b]
    cursor += len(a) + len(b)
    entries.append(b"MUSIC".ljust(16, b"\0") + struct.pack(">4I", 1, *music))
    entries.append(b"VOSCE06".ljust(16, b"\0") + struct.pack(">4I", 4, cursor, cursor, cursor))
    sections.append(empty)
    stp = b"SPKD" + struct.pack(">4I", 2, 0, 0x20, 0) + bytes(12) + b"".join(entries) + b"".join(sections)
    (tmp_path / "StrConfig.stp").write_bytes(stp)
    (tmp_path / "VOSCE06.spb").write_bytes(b"")
    (tmp_path / "MUSIC.spb").write_bytes((riff(4096) + riff(4096)) if spb_waves else bytes(8192))
    return tmp_path


def test_check_streams_accepts_a_consistent_set(tmp_path):
    assert snd_tables.check_streams(make_snd(tmp_path)) == []
    streams = snd_tables.parse_spkd((tmp_path / "StrConfig.stp").read_bytes())
    assert [(s.name, s.count) for s in streams] == [("MUSIC", 1), ("VOSCE06", 4)]


def test_check_streams_reports_waves_that_are_not_riff(tmp_path):
    problems = snd_tables.check_streams(make_snd(tmp_path, spb_waves=False))
    assert len(problems) == 1 and "wave 0" in problems[0]


def test_parse_index_and_ipck_reject_inconsistent_sections():
    assert snd_tables.parse_index(index_section([0, 5, 9], 12)) == (12, [0, 5, 9])
    with pytest.raises(ValueError, match="ascending"):
        snd_tables.parse_index(index_section([0, 9, 5], 12))
    assert snd_tables.parse_ipck(ipck(3))[0] == 3
    bad = bytearray(ipck(3))
    struct.pack_into(">I", bad, 12, 0x20)
    with pytest.raises(ValueError, match="offsets"):
        snd_tables.parse_ipck(bytes(bad))
