import struct
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import scel  # noqa: E402


def build(entries: list[tuple[int, int, int]], payload: int = 64) -> bytes:
    base = 0x20 + len(entries) * scel.ENTRY
    total = base + payload
    out = bytearray(scel.MAGIC + struct.pack(">IIII", total, 0x20, len(entries), base) + struct.pack("<I", total) + b"\0" * 4)
    for off, size, size2 in entries:
        out += struct.pack(">8I", off, size, size2, 0, 0, 0, 0, 0)
    return bytes(out).ljust(total, b"\0")


def test_parse_reads_table():
    s = scel.parse(build([(0x10, 8, 100), (0x20, 4, 9)]))
    assert s.base == 0x60 and [(e.offset, e.size, e.size2) for e in s.entries] == [(0x10, 8, 100), (0x20, 4, 9)]


def test_parse_rejects_bad_magic_table_and_reserved_words():
    with pytest.raises(ValueError, match="not a TO8SCEL"):
        scel.parse(b"XXXXXXXX" + b"\0" * 40)
    data = bytearray(build([(0, 1, 1)]))
    struct.pack_into(">I", data, 0x14, 0x80)  # base no longer table end
    with pytest.raises(ValueError, match="does not end"):
        scel.parse(bytes(data))
    data = bytearray(build([(0, 1, 1)]))
    data[0x20 + 12 + 3] = 1
    with pytest.raises(ValueError, match="reserved"):
        scel.parse(bytes(data))


def test_read_checks_size_and_bounds(tmp_path, capsys):
    ok = tmp_path / "ok.dat"
    ok.write_bytes(build([(0x10, 8, 100)]))
    assert scel.main(["s", str(ok)]) == 0 and "1 entries" in capsys.readouterr().out
    bad = tmp_path / "bad.dat"
    bad.write_bytes(build([(0x1000, 8, 100)]))
    assert scel.main(["s", str(bad)]) == 1 and "runs past" in capsys.readouterr().err
    short = tmp_path / "short.dat"
    short.write_bytes(build([(0, 1, 1)])[:-4])
    assert scel.main(["s", str(short)]) == 1 and "header says" in capsys.readouterr().err


def payload(stream: bytes, usize: int) -> bytes:
    return b"\x01" + struct.pack("<II", len(stream), usize) + stream


def test_unpack_literals_and_window_references():
    # flags 0b00010111: literals T S S, a reference to the zero-filled window (0xFEA, length 4), then literal 0x20,
    # then a reference back to the "TSS" just written (offset 0xFEE, length 3)
    stream = bytes([0x17]) + b"TSS" + bytes([0xEA, 0xF1]) + b"\x20" + bytes([0xEE, 0xF0])
    assert scel.unpack(payload(stream, 11)) == b"TSS\0\0\0\0\x20TSS"


def test_unpack_rejects_truncated_and_mismatched_payloads():
    with pytest.raises(ValueError, match="ends before"):
        scel.unpack(payload(bytes([0xFF]) + b"ab", 8))
    with pytest.raises(ValueError, match="does not match"):
        scel.unpack(b"\x01" + struct.pack("<II", 5, 1) + b"\xff\x41")
    with pytest.raises(ValueError, match="version 1"):
        scel.unpack(b"\x02" + b"\0" * 8)
