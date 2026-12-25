import struct
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import snd_tables  # noqa: E402


def spkd(entries):
    first = 0x20 + 0x20 * len(entries)
    out = b"SPKD" + struct.pack(">4I", 0xC, 0, 0x20, 0) + b"\0" * 12
    for name, count, offs in entries:
        out += name.encode().ljust(16, b"\0") + struct.pack(">4I", count, *offs)
    return out.ljust(first + 16, b"\0")


def test_spkd_entries():
    first = 0x20 + 0x40
    data = spkd([("MUSIC", 1, (first, first + 8, 0xFFFFFFFF)), ("VOBTL", 4, (first + 8, first + 12, first + 16))])
    assert snd_tables.parse_spkd(data) == [("MUSIC", 1, (first, first + 8, 0xFFFFFFFF)), ("VOBTL", 4, (first + 8, first + 12, first + 16))]


def se3(names):
    block = 8 + 0x30 * len(names)
    out = b"SE3 " + struct.pack("<I", block) + struct.pack(">II", 0x10, 0x1800) + b"ELBP" + struct.pack(">I", len(names))
    for n in names:
        out += n.encode().ljust(0x30, b"\0")
    return out.ljust(0x1800, b"\0")


def test_se3_names_and_size_check():
    assert snd_tables.parse_se3(se3(["VB01_0101", "VB01_0102"])) == ["VB01_0101", "VB01_0102"]
    bad = bytearray(se3(["A"]))
    struct.pack_into("<I", bad, 4, 99)
    with pytest.raises(ValueError, match="does not match"):
        snd_tables.parse_se3(bytes(bad))
