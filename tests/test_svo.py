import struct
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import svo  # noqa: E402


def build(files: dict[str, int], endian=">", align=0x800) -> bytes:
    """FPS4 archive: header, one entry per file, a nameless terminator; file bytes are zeros."""
    n = len(files) + 1
    table_end = svo.HEADER_SIZE + n * svo.ENTRY_SIZE
    out = bytearray(b"FPS4" + struct.pack(f"{endian}III", n, svo.HEADER_SIZE, align))
    out += struct.pack(f"{endian}HHII", svo.ENTRY_SIZE, svo.MASK_KNOWN, 0x10000, table_end)
    off = (table_end + align - 1) // align * align
    for name, size in files.items():
        padded = (size + align - 1) // align * align
        out += struct.pack(f"{endian}III", off, padded, size) + name.encode().ljust(32, b"\0")
        off += padded
    out += struct.pack(f"{endian}III", off, 0, 0) + b"\0" * 32
    return bytes(out).ljust(off, b"\0")


@pytest.mark.parametrize("endian", [">", "<"])
def test_parse_lists_files_and_end(endian):
    data = build({"A.DAT": 10, "B.BIN": 3000}, endian)
    s = svo.parse(data)
    assert s.big_endian == (endian == ">")
    assert [(e.name, e.size, e.offset) for e in s.entries] == [("A.DAT", 10, 0x800), ("B.BIN", 3000, 0x1000)]
    assert s.end == len(data) == 0x1800 + 0x800


def test_parse_rejects_foreign_data_and_odd_layouts():
    with pytest.raises(ValueError, match="not an FPS4"):
        svo.parse(b"NOPE" + b"\0" * 40)
    data = bytearray(build({"A": 1}))
    struct.pack_into(">H", data, 0x10, 0x30)  # other entry size
    with pytest.raises(ValueError, match="unsupported entry layout"):
        svo.parse(bytes(data))


def test_parse_rejects_missing_terminator_and_short_header():
    data = bytearray(build({"A.DAT": 1}))
    data[svo.HEADER_SIZE + svo.ENTRY_SIZE + 12] = ord("X")  # name on the last entry
    with pytest.raises(ValueError, match="terminator"):
        svo.parse(bytes(data))
    with pytest.raises(ValueError, match="shorter"):
        svo.parse(build({"A.DAT": 1})[: svo.HEADER_SIZE + 10])


def test_read_svo_checks_entries_fit_the_file(tmp_path, capsys):
    ok = tmp_path / "ok.svo"
    ok.write_bytes(build({"A.DAT": 10}))
    assert svo.main(["svo", str(ok)]) == 0
    assert "A.DAT" in capsys.readouterr().out
    cut = tmp_path / "cut.svo"
    cut.write_bytes(build({"A.DAT": 5000})[:0x1000])
    assert svo.main(["svo", str(cut)]) == 1
    assert "runs past the end" in capsys.readouterr().err


def build_mask8d(files: dict[str, int]) -> bytes:
    """FPS4 with the SYSPACK layout: offset, size, name, one unknown u32 (mask 0x8D, entry 0x2C)."""
    n = len(files) + 1
    out = bytearray(b"FPS4" + struct.pack(">III", n, svo.HEADER_SIZE, 0x10))
    out += struct.pack(">HHII", 0x2C, 0x8D, 0, svo.HEADER_SIZE + n * 0x2C)
    off = svo.HEADER_SIZE + n * 0x2C
    for i, (name, size) in enumerate(files.items()):
        out += struct.pack(">II", off, size) + name.encode().ljust(32, b"\0") + struct.pack(">I", 100 + i)
        off += size
    out += struct.pack(">II", off, 0) + b"\0" * 32 + struct.pack(">I", 0)
    return bytes(out).ljust(off, b"\0")


def test_mask_8d_layout_keeps_unknown_field():
    s = svo.parse(build_mask8d({"A.TXM": 16, "B.TXV": 32}))
    assert [(e.name, e.size, e.extra) for e in s.entries] == [("A.TXM", 16, (100,)), ("B.TXV", 32, (101,))]
    assert s.entries[1].offset == s.entries[0].offset + 16
