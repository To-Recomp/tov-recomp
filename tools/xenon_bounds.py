#!/usr/bin/env python3
"""Extend function bounds in a XenonRecomp config until no switch case jumps outside its function.

XenonRecomp (the fork in xenon/) logs, for every jump-table label outside the function that contains the table:

    ERROR: Switch case at <A> is trying to jump outside function: <L> (function <F> size <S>)

This tool reads that log, takes for each function the largest label, extends the function to cover it plus the
code up to and including the next `blr`, and appends the result to the `functions = [...]` array of the config.
Run it again after each recompilation until the log has no such lines. Reads the plain PE for the `blr` search; writes only the config.

    xenon_bounds.py <config.toml> <recompiler.log> <plain.pe>

Exit status 0 when at least one function was extended, 1 when there was nothing to do.
"""
from __future__ import annotations

import re
import struct
import sys
import tomllib
from pathlib import Path

BLR = 0x4E800020
LINE = re.compile(r"jump outside function: ([0-9A-F]+) \(function ([0-9A-F]+) size ([0-9A-F]+)\)")


def code_end(pe: bytes, base: int, label: int) -> int:
    """Address just after the first `blr` at or after `label` (PE bytes are indexed by RVA, loaded at `base`)."""
    pos = label - base
    while pos + 4 <= len(pe):
        if struct.unpack_from(">I", pe, pos)[0] == BLR:
            return base + pos + 4
        pos += 4
    raise ValueError(f"no blr after {label:#x}")


def new_bounds(log: str, pe: bytes, base: int) -> dict[int, int]:
    farthest: dict[int, int] = {}
    for label, fn, _size in LINE.findall(log):
        fn, label = int(fn, 16), int(label, 16)
        if label >= fn:  # labels before the function start need a different fix
            farthest[fn] = max(farthest.get(fn, 0), label)
    return {fn: code_end(pe, base, lab) - fn for fn, lab in farthest.items()}


def merge(config_text: str, bounds: dict[int, int]) -> str:
    """Add or grow `{ address, size }` entries of the `functions` array in the [main] table."""
    existing = {f["address"]: f["size"] for f in tomllib.loads(config_text).get("main", {}).get("functions", [])}
    for addr, size in bounds.items():
        existing[addr] = max(size, existing.get(addr, 0))
    body = "functions = [\n" + "".join(f"    {{ address = 0x{a:X}, size = 0x{s:X} }},\n" for a, s in sorted(existing.items())) + "]\n"
    stripped = re.sub(r"\nfunctions = \[.*?\n\]\n", "\n", config_text, flags=re.S)
    return stripped.rstrip("\n") + "\n\n" + body


def main(argv: list[str]) -> int:
    if len(argv) != 4:
        print(__doc__, file=sys.stderr)
        return 2
    config, log, pe_path = Path(argv[1]), Path(argv[2]).read_text(errors="replace"), Path(argv[3]).read_bytes()
    bounds = new_bounds(log, pe_path, 0x82000000)
    if not bounds:
        print("nothing to extend")
        return 1
    config.write_text(merge(config.read_text(), bounds))
    print(f"{len(bounds)} function(s) extended")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
