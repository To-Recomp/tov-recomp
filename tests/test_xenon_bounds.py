import struct
import sys
import tomllib
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import xenon_bounds as xb  # noqa: E402
import xenon_prepare as xp  # noqa: E402

BASE = 0x82000000


def pe_with_blr_at(offset: int, size: int = 0x100) -> bytes:
    data = bytearray(size)
    struct.pack_into(">I", data, offset, xb.BLR)
    return bytes(data)


def test_function_is_extended_to_the_blr_after_its_farthest_label():
    log = (
        f"ERROR: Switch case at 82000010 is trying to jump outside function: {BASE + 0x40:X} (function {BASE:X} size 20)\n"
        f"ERROR: Switch case at 82000010 is trying to jump outside function: {BASE + 0x60:X} (function {BASE:X} size 20)\n"
    )
    assert xb.new_bounds(log, pe_with_blr_at(0x70), BASE) == {BASE: 0x74}


def test_labels_before_the_function_are_not_touched():
    log = f"ERROR: Switch case at 82000110 is trying to jump outside function: {BASE:X} (function {BASE + 0x100:X} size 20)\n"
    assert xb.new_bounds(log, pe_with_blr_at(0x70), BASE) == {}


def test_missing_blr_is_reported():
    log = f"ERROR: Switch case at 82000010 is trying to jump outside function: {BASE + 0x40:X} (function {BASE:X} size 20)\n"
    with pytest.raises(ValueError, match="no blr"):
        xb.new_bounds(log, bytes(0x80), BASE)


def test_merge_adds_and_grows_entries_without_duplicates():
    text = '[main]\npe_path = "a.pe"\n\nfunctions = [\n    { address = 0x1000, size = 0x10 },\n]\n'
    out = xb.merge(text, {0x1000: 0x40, 0x2000: 0x8})
    funcs = tomllib.loads(out)["main"]["functions"]
    assert {f["address"]: f["size"] for f in funcs} == {0x1000: 0x40, 0x2000: 0x8}
    again = xb.merge(out, {0x1000: 0x20})
    assert {f["address"]: f["size"] for f in tomllib.loads(again)["main"]["functions"]}[0x1000] == 0x40


def test_summarise_counts_unrecognised_instructions():
    log = "Unrecognized instruction at 82000000: vfoo\nUnrecognized instruction at 82000004: vfoo\nUnrecognized instruction at 82000008: bar\nother\n"
    assert xp.summarise(log) == {"vfoo": 2, "bar": 1}
