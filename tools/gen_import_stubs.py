#!/usr/bin/env python3
"""Write weak default definitions for every kernel/XAM import the recompiled code declares.

    gen_import_stubs.py <ppc_recomp_shared.h> <out.cpp>

The recompiler declares each import as `PPC_EXTERN_FUNC(__imp__Name)`. This tool emits a weak function per name that
logs the first call and returns 0, so the runtime links before every import is implemented. A real implementation in
runtime/src overrides the weak one. The output is derived from the recompiler output and is not committed.
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

IMPORT = re.compile(r"PPC_EXTERN_FUNC\(__imp__([A-Za-z_][A-Za-z0-9_]*)\)")


def import_names(header: str) -> list[str]:
    """Names of the imports (everything `__imp__X` except the recompiler's own `__imp__sub_XXXXXXXX`), in file order."""
    names: list[str] = []
    for name in IMPORT.findall(header):
        if not re.fullmatch(r"sub_[0-9A-F]{8}", name) and name not in names:
            names.append(name)
    return names


def render(names: list[str]) -> str:
    out = ['#include "stub_support.h"', ""]
    out += [f'PPC_WEAK_FUNC(__imp__{n}) {{ tov::UnimplementedImport("{n}", ctx); }}' for n in names]
    return "\n".join(out) + "\n"


def main(argv: list[str]) -> int:
    if len(argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    names = import_names(Path(argv[1]).read_text())
    Path(argv[2]).write_text(render(names))
    print(f"{len(names)} import stubs written")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
