#!/usr/bin/env python3
"""Generate the recompiled C++ of one release into a work directory outside the repository.

    xenon_prepare.py <release> <input-dir> <work-dir> <xenon-build-dir>

    release          id with a config/<release>.toml (for example x360-jp)
    input-dir        holds the player's plain `default.pe` and the unmodified `default.xex` (see docs/input.md)
    work-dir         receives the config copy, the jump tables, the recompiler log and `ppc/` (generated, never committed)
    xenon-build-dir  cmake build directory of xenon/ (XenonAnalyse and XenonRecomp executables)

Steps: check the input with input_check.py, run XenonAnalyse for the jump tables, run XenonRecomp, extend function bounds
with xenon_bounds.py and rerun until no switch case leaves its function (at most MAX_PASSES). The extended bounds stay in
the work-dir config; copy them back to config/<release>.toml to keep them.
"""
from __future__ import annotations

import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import input_check  # noqa: E402
import xenon_bounds  # noqa: E402
import xenon_switches  # noqa: E402

MAX_PASSES = 8


def run(cmd: list, log: Path | None = None) -> int:
    nice = ["nice", "-n", "19"] if shutil.which("nice") else []  # no nice on Windows
    out = log.open("w") if log else None
    try:
        return subprocess.run(nice + [str(c) for c in cmd], stdout=out, stderr=subprocess.STDOUT if out else None).returncode
    finally:
        if out:
            out.close()


DIVISION = re.compile(r"(ctx\.r\d+\.([su](?:32|64))) = (ctx\.r\d+\.\2) / (ctx\.r\d+\.\2);")


TIMEBASE = re.compile(r"__rdtsc\(\)")
# A jump table indexes with the low 32 bits of the register (cmplwi, rlwinm); the upper half can hold the carry of an addi.
SWITCH = re.compile(r"switch \((ctx\.r\d+)\.u64\) \{")


def guard_divisions(ppc: Path) -> int:
    """Route every generated integer division through tov::Div (PowerPC never traps on x/0) and mftb through tov::TimeBase (50 MHz); both in runtime/src/indirect.h."""
    total = 0
    for src in ppc.glob("ppc_recomp.*.cpp"):
        text = src.read_text()
        text, n = DIVISION.subn(r"\1 = tov::Div(\3, \4);", text)
        text, m = TIMEBASE.subn("tov::TimeBase()", text)
        n += m
        text, m = SWITCH.subn(r"switch (\1.u32) {", text)
        n += m
        if n:
            src.write_text(text)
            total += n
    return total


def summarise(log: str) -> dict[str, int]:
    unrec: dict[str, int] = {}
    for line in log.splitlines():
        if line.startswith("Unrecognized instruction"):
            name = line.rsplit(" ", 1)[-1]
            unrec[name] = unrec.get(name, 0) + 1
    return unrec


def main(argv: list[str]) -> int:
    if len(argv) != 5:
        print(__doc__, file=sys.stderr)
        return 2
    release, inp, work, build = argv[1], Path(argv[2]), Path(argv[3]), Path(argv[4])
    build = Path(build)
    pe, xex = inp / "default.pe", inp / "default.xex"
    ok, msg = input_check.check_file(pe) if pe.is_file() else (False, "default.pe missing")
    if not ok or not xex.is_file():
        print(f"input refused: {msg if not ok else 'default.xex missing'}", file=sys.stderr)
        return 1
    return generate(ROOT / "config" / f"{release}.toml", pe, xex, work, build / "XenonAnalyse" / "XenonAnalyse",
                    build / "XenonRecomp" / "XenonRecomp", ROOT / "xenon" / "XenonUtils" / "ppc_context.h")


def generate(config: Path, pe: Path, xex: Path, work: Path, analyse: Path, recomp: Path, context: Path) -> int:
    """XenonAnalyse, XenonRecomp until no switch case leaves its function, then the source fixes. Writes <work>/ppc/."""
    work.mkdir(parents=True, exist_ok=True)
    shutil.copy(config, work / config.name)
    for src in (pe, xex):
        shutil.copyfile(src, work / src.name)  # not a link: Windows needs a privilege for one
    if run([analyse, work / "default.pe", work / "default.xex", work / "switch_tables.toml"]) != 0:
        print("XenonAnalyse failed", file=sys.stderr)
        return 1
    xenon_switches.main(["xenon_switches", str(work / "default.pe"), str(work / "switch_tables.toml")])
    log = work / "recompiler.log"
    for n in range(1, MAX_PASSES + 1):
        shutil.rmtree(work / "ppc", ignore_errors=True)
        (work / "ppc").mkdir()
        if run([recomp, work / config.name, context], log) != 0:
            print("XenonRecomp failed, see", log, file=sys.stderr)
            return 1
        text = log.read_text(errors="replace")
        bad = text.count("trying to jump outside function")
        print(f"pass {n}: {bad} switch case(s) outside their function")
        if not bad:
            break
        bounds = xenon_bounds.new_bounds(text, (work / "default.pe").read_bytes(), 0x82000000)
        if not bounds:
            print("remaining errors cannot be fixed by extending a function", file=sys.stderr)
            return 1
        (work / config.name).write_text(xenon_bounds.merge((work / config.name).read_text(), bounds))
    else:
        return 1
    print(f"guarded {guard_divisions(work / 'ppc')} integer division(s)")
    unrec = summarise(text)
    print(f"generated {len(list((work / 'ppc').glob('ppc_recomp.*.cpp')))} source files in {work / 'ppc'}")
    print("unrecognised instructions:", unrec or "none")
    return 0


