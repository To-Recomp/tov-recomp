#!/usr/bin/env python3
"""Append the jump tables XenonAnalyse missed to its switch_tables.toml.

XenonAnalyse recognises a jump table only in some code shapes; the others reach XenonRecomp as `bctr` and become an
indirect call to a label that has no function (the game then stops with "indirect call to ... has no recompiled
function"). This tool finds every

    lis r12,hi | addi r12,r12,lo | rlwinm r0,rX,2,0,29 | lwzx r0,r12,r0 | mtctr r0 | bctr

whose index register was bounded by an earlier `cmplwi crN,rX,N`, reads the N+1 labels from the plain PE and appends a
[[switch]] block (base = address of the `lis`, which starts the sequence; r = index register) for each table that is not in the file yet.

    xenon_switches.py <plain.pe> <switch_tables.toml> [image base, default 0x82000000]

Prints the number of tables added and the number of `bctr` it could not bound.
"""
from __future__ import annotations

import re
import struct
import sys
from pathlib import Path

MTCTR_R0 = 0x7C0903A6
BCTR = 0x4E800420
LWZX_R0_R12_R0 = 0x7C0C002E
RLWINM_R0_2_0_29 = 0x5400103A  # rlwinm r0,rS,2,0,29 with rS cleared
LOOKBACK = 48  # instructions searched backwards for the bound
MAX_LABELS = 256
NEAR = 0x4000  # labels of a table are within this distance of it


def find_tables(pe: bytes, base: int) -> tuple[list[tuple[int, int, list[int]]], int]:
    words = struct.unpack_from(f">{len(pe) // 4}I", pe, 0)
    tables, unbounded = [], 0
    for i in range(4, len(words)):
        if words[i] != BCTR or words[i - 1] != MTCTR_R0 or words[i - 2] != LWZX_R0_R12_R0:
            continue
        shifted = words[i - 3]
        if shifted & ~(0x1F << 21) != RLWINM_R0_2_0_29:
            continue
        reg = (shifted >> 21) & 0x1F
        # XenonRecomp keys a table by the address of its first instruction: `lis r12,hi` + `addi r12,r12,lo` right before
        # the rlwinm. Anything else is left to be reported.
        lis, addi = words[i - 5], words[i - 4]
        hi, lo = (lis & 0xFFFF, addi & 0xFFFF) if lis >> 16 == 0x3D80 and addi >> 16 == 0x398C else (None, None)
        count = None
        for j in range(i - 6, max(i - 6 - LOOKBACK, 0), -1):
            w = words[j]
            if w >> 26 == 10 and (w >> 16) & 0x1F == reg and not (w >> 21) & 1:  # cmplwi crN,rX,N
                count = (w & 0xFFFF) + 1
                break
        if hi is None or lo is None:
            unbounded += 1
            continue
        table = (((hi << 16) + (lo - 0x10000 if lo & 0x8000 else lo)) - (0x100000000 if hi & 0x8000 else 0)) & 0xFFFFFFFF
        if count is None:  # bound checked far away (shared with an earlier table): read labels while they stay near the table
            count = 0
            while count < MAX_LABELS and table - base + 4 * count < len(pe) - 4:
                label = struct.unpack_from(">I", pe, table - base + 4 * count)[0]
                if label & 3 or abs(label - table) > NEAR:
                    break
                count += 1
        if not count or not base <= table < base + len(pe) - 4 * count:
            unbounded += 1
            continue
        labels = list(struct.unpack_from(f">{count}I", pe, table - base))
        if any(not base <= x < base + len(pe) or x & 3 for x in labels):
            unbounded += 1
            continue
        tables.append((base + 4 * (i - 5), reg, labels))
    return tables, unbounded


def main(argv: list[str]) -> int:
    if len(argv) not in (3, 4):
        print(__doc__, file=sys.stderr)
        return 2
    pe, toml = Path(argv[1]).read_bytes(), Path(argv[2])
    base = int(argv[3], 0) if len(argv) == 4 else 0x82000000
    text = toml.read_text()
    known = {int(m, 16) for m in re.findall(r"^base = 0x([0-9A-Fa-f]+)", text, re.M)}
    tables, unbounded = find_tables(pe, base)
    added = 0
    out = []
    for address, reg, labels in tables:
        if address in known:
            continue
        added += 1
        out.append(f"\n[[switch]]\nbase = 0x{address:08X}\nr = {reg}\ndefault = 0x{address + 4:08X}\nlabels = [\n")
        out.extend(f"    0x{label:08X},\n" for label in labels)
        out.append("]\n")
    if out:
        toml.write_text(text + "# ---- added by xenon_switches.py ----" + "".join(out))
    print(f"added {added} jump table(s); {unbounded} bctr without a bounded table")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
