#!/usr/bin/env python3
"""Locate the compiler's register save/restore helpers in a plain Xbox 360 PE and print them as XenonRecomp config lines.

    xenon_helpers.py <default.pe> [--base 0x82000000]

The helpers are emitted by the Xbox 360 compiler at the same shape in every title: `__savegprlr_14` stores r14..r31 and the
link register below r1, `__savefpr_14` stores f14..f31, `__savevmx_14` / `__savevmx_64` store vr14.. / vr64.. through r11; each
has a `rest` twin. A helper is found by the first six instruction words of its entry point (taken from the Japan build,
where the addresses were checked by hand), searched on 4-byte boundaries; it must occur exactly once.
The PE file is read as the memory image (file offset = address - base), which is what the player's plain input is.
"""
from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

SIGNATURES = {
    "savegprlr_14": (0xF9C1FF68, 0xF9E1FF70, 0xFA01FF78, 0xFA21FF80, 0xFA41FF88, 0xFA61FF90),
    "restgprlr_14": (0xE9C1FF68, 0xE9E1FF70, 0xEA01FF78, 0xEA21FF80, 0xEA41FF88, 0xEA61FF90),
    "savefpr_14": (0xD9CCFF70, 0xD9ECFF78, 0xDA0CFF80, 0xDA2CFF88, 0xDA4CFF90, 0xDA6CFF98),
    "restfpr_14": (0xC9CCFF70, 0xC9ECFF78, 0xCA0CFF80, 0xCA2CFF88, 0xCA4CFF90, 0xCA6CFF98),
    "savevmx_14": (0x3960FEE0, 0x7DCB61CE, 0x3960FEF0, 0x7DEB61CE, 0x3960FF00, 0x7E0B61CE),
    "restvmx_14": (0x3960FEE0, 0x7DCB60CE, 0x3960FEF0, 0x7DEB60CE, 0x3960FF00, 0x7E0B60CE),
    "savevmx_64": (0x3960FC00, 0x100B61CB, 0x3960FC10, 0x102B61CB, 0x3960FC20, 0x104B61CB),
    "restvmx_64": (0x3960FC00, 0x100B60CB, 0x3960FC10, 0x102B60CB, 0x3960FC20, 0x104B60CB),
}


def find_helpers(image: bytes, base: int) -> dict[str, int]:
    """Address of every helper; ValueError when one is missing or ambiguous."""
    words = struct.unpack(f">{len(image) // 4}I", image[: len(image) // 4 * 4])
    found: dict[str, list[int]] = {k: [] for k in SIGNATURES}
    first = {sig[0]: [] for sig in SIGNATURES.values()}
    for i, w in enumerate(words):
        if w in first:
            first[w].append(i)
    for name, sig in SIGNATURES.items():
        for i in first[sig[0]]:
            if words[i : i + len(sig)] == sig:
                found[name].append(base + i * 4)
    out = {}
    for name, hits in found.items():
        if len(hits) != 1:
            raise ValueError(f"{name}: {len(hits)} matches (expected exactly one)")
        out[name] = hits[0]
    return out


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("pe", type=Path)
    ap.add_argument("--base", type=lambda s: int(s, 0), default=0x82000000)
    args = ap.parse_args(argv[1:])
    try:
        helpers = find_helpers(args.pe.read_bytes(), args.base)
    except ValueError as e:
        print(f"{args.pe}: {e}", file=sys.stderr)
        return 1
    for name in ("restgprlr_14", "savegprlr_14", "restfpr_14", "savefpr_14", "restvmx_14", "savevmx_14", "restvmx_64", "savevmx_64"):
        print(f"{name}_address = 0x{helpers[name]:08X}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
