import struct
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import xenon_helpers  # noqa: E402


def image(skip: set[str] = frozenset(), dup: str | None = None) -> tuple[bytes, dict[str, int]]:
    out = bytearray(0x400)
    places = {}
    for n, (name, sig) in enumerate(xenon_helpers.SIGNATURES.items()):
        if name in skip:
            continue
        at = 0x20 + n * 0x30
        out[at : at + 24] = struct.pack(">6I", *sig)
        places[name] = 0x82000000 + at
    if dup:
        out[0x3C0:0x3D8] = struct.pack(">6I", *xenon_helpers.SIGNATURES[dup])
    return bytes(out), places


def test_every_helper_is_found_at_its_address():
    data, places = image()
    assert xenon_helpers.find_helpers(data, 0x82000000) == places


def test_missing_and_ambiguous_helpers_are_refused():
    data, _ = image(skip={"savefpr_14"})
    with pytest.raises(ValueError, match="savefpr_14: 0 matches"):
        xenon_helpers.find_helpers(data, 0x82000000)
    data, _ = image(dup="restvmx_64")
    with pytest.raises(ValueError, match="restvmx_64: 2 matches"):
        xenon_helpers.find_helpers(data, 0x82000000)
