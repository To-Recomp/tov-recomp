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
    with pytest.raises(ValueError, match="header says 8"):
        scel.unpack(payload(bytes([0xFF]) + b"ab", 8))
    with pytest.raises(ValueError, match="inside a reference"):
        scel.unpack(payload(bytes([0x00, 0x11]), 3))
    with pytest.raises(ValueError, match="does not match"):
        scel.unpack(b"\x01" + struct.pack("<II", 5, 1) + b"\xff\x41")
    with pytest.raises(ValueError, match="kind 2"):
        scel.unpack(b"\x02" + b"\0" * 8)


def block(kind: int, stream: bytes, usize: int) -> bytes:
    return bytes([kind]) + struct.pack("<II", len(stream), usize) + stream


def test_decompress_stored_block_and_xmem_container():
    assert scel.decompress(block(0, b"abc", 3)) == b"abc"
    with pytest.raises(ValueError, match="header says"):
        scel.decompress(block(0, b"abc", 4))
    with pytest.raises(ValueError, match="XMemCompress"):
        scel.decompress(bytes.fromhex("0ff512ee") + b"\0" * 8)


def test_window_is_prefilled_like_the_executable():
    # a reference into the prefilled ring: offset 8 is the (1, 0, 1, 0, ...) group, length 4
    assert scel.decompress(block(1, bytes([0x00, 0x08, 0x01]), 4)) == bytes([1, 0, 1, 0])
    # offset 0x800 + 7 * 3 + 1: second byte of the third (i, 255, ...) group = 255
    start = 0x800 + 7 * 3 + 1
    ref = bytes([start & 0xFF, ((start >> 4) & 0xF0) | 0x00])
    assert scel.decompress(block(1, bytes([0x00]) + ref, 3)) == bytes([255, 3, 255])


def test_kind_3_run_length_escape():
    # kind 3: a reference whose length nibble is 0xF is a run. v = 4 (< 256): fill byte is the next input byte, run = v + 19
    assert scel.decompress(block(3, bytes([0x00, 0x04, 0x0F, 0x7A]), 23)) == b"z" * 23
    # v = 0x305 (>= 256): fill byte is b0 = 0x05, run = 3 + 3 = 6
    assert scel.decompress(block(3, bytes([0x00, 0x05, 0x3F]), 6)) == b"\x05" * 6
    # the same bytes are an ordinary 17-byte match in kind 1 (ring offset 0x004 + 17 + ...): not a run
    assert len(scel.decompress(block(1, bytes([0x00, 0x04, 0x0F]), 18))) == 18


def test_match_may_overlap_its_own_output():
    # literal "A" (written at ring position 0xFEE), then a 5-byte match from 0xFEE: every copied byte is read after it was written
    assert scel.decompress(block(1, bytes([0x01, 0x41, 0xEE, 0xF2]), 6)) == b"A" * 6
