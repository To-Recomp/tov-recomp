#!/usr/bin/env python3
"""Build the game on the player's machine from their own disc image and plain executable (the launcher's `prepare`).

    prepare.py <disc.iso> <default.pe> --data DIR [--toolkit DIR] [--zig PATH] [--jobs N]

    disc.iso     the player's Xbox 360 disc image (x360-jp): the game files and `default.xex` are copied from it
    default.pe   the decrypted basefile of that `default.xex`, made by the player (docs/input.md)
    --data DIR   receives disc/ (game files), game/default.pe, bin/tov and, while building, build/
    --toolkit    the output of tools/build_toolkit.sh (default: <this repository or archive>/toolkit)
    --zig        the zig executable (default: <root>/zig/zig)

Prints the launcher's lines: `progress <0..1> <text>`, `result failed <code> <text>`. A run that was interrupted continues
where it stopped: the files already copied and the objects already compiled are kept. Nothing is downloaded.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import gen_import_stubs  # noqa: E402
import input_check  # noqa: E402
import xenon_prepare  # noqa: E402
import xiso  # noqa: E402

RELEASE = "x360-jp"
NEEDED_BYTES = 9 * 1024**3  # 5.7 GB of game files, about 2 GB of build
CXXFLAGS = ["-std=c++20", "-O1", "-DNDEBUG", "-mcpu=x86_64_v3", "-fno-strict-aliasing", "-w"]


class Failed(Exception):
    def __init__(self, code: str, text: str):
        super().__init__(text)
        self.code = code


def progress(done: float, text: str) -> None:
    print(f"progress {done:.3f} {text}", flush=True)


def known_xex_sha1() -> str:
    dumps = tomllib.loads((ROOT / "dumps.toml").read_text(encoding="utf-8"))
    release = next(r for r in dumps["release"] if r["id"] == RELEASE)
    return release["dump"][0]["default_xex_sha1"]


def check_inputs(iso_path: Path, pe: Path) -> "xiso.Xdvdfs":
    if not iso_path.is_file():
        raise Failed("no-disc", f"no disc image at {iso_path}")
    try:
        iso = xiso.Xdvdfs(iso_path)
    except (ValueError, OSError) as e:
        raise Failed("bad-disc", f"{iso_path.name} is not an Xbox 360 disc image ({e})") from e
    xex = iso.read_file("default.xex")
    if xex is None or hashlib.sha1(xex).hexdigest() != known_xex_sha1():
        raise Failed("unsupported-disc", "this disc is not Tales of Vesperia, Xbox 360, Japan/Korea: the only release that runs")
    ok, msg = input_check.check_file(pe) if pe.is_file() else (False, f"no file at {pe}")
    if not ok:
        raise Failed("bad-executable", f"default.pe: {msg}")
    return iso


def copy_disc(iso: "xiso.Xdvdfs", dest: Path) -> None:
    """Every file of the game partition except the system update; a file already there with the right size is kept."""
    files = [(p, s, n) for p, s, n, is_dir in iso.walk() if not is_dir and not p.lower().startswith("$systemupdate/")]
    total, done = sum(n for _, _, n in files), 0
    for path, sector, size in files:
        target = dest / path
        if not (target.is_file() and target.stat().st_size == size):
            progress(0.02 + 0.23 * done / total, f"Copying the game files: {path}")
            iso.copy_file(sector, size, target.with_name(target.name + ".part"))
            os.replace(target.with_name(target.name + ".part"), target)
        done += size


def jobs_for_this_machine() -> int:
    cpus = os.cpu_count() or 2
    try:
        ram = os.sysconf("SC_PAGE_SIZE") * os.sysconf("SC_PHYS_PAGES")
    except (AttributeError, ValueError, OSError):  # Windows
        import ctypes

        class Status(ctypes.Structure):
            _fields_ = [("length", ctypes.c_ulong), ("load", ctypes.c_ulong), *((n, ctypes.c_ulonglong) for n in "abcdefg")]

        status = Status(length=ctypes.sizeof(Status))
        ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(status))
        ram = status.a  # total physical memory
    return max(1, min(cpus - 1, ram // (2 * 1024**3)))  # about 2 GB a compiler, one processor left to the machine


class Compiler:
    def __init__(self, zig: Path, toolkit: Path, work: Path):
        self.zig, self.toolkit, self.work = zig, toolkit, work
        self.link = json.loads((toolkit / "link.json").read_text())
        self.env = dict(os.environ, ZIG_GLOBAL_CACHE_DIR=str(work / "zig-cache"), ZIG_LOCAL_CACHE_DIR=str(work / "zig-cache"))
        self.log = work / "compile.log"

    def run(self, args: list, rsp_name: str) -> None:
        # A response file: a Windows command line is limited to 32 767 characters.
        rsp = self.work / rsp_name
        rsp.write_text("\n".join('"' + str(a).replace("\\", "\\\\").replace('"', '\\"') + '"' for a in args), encoding="utf-8")
        low = {"creationflags": subprocess.BELOW_NORMAL_PRIORITY_CLASS} if os.name == "nt" else {"preexec_fn": lambda: os.nice(10)}
        done = subprocess.run([str(self.zig), "c++", "-target", self.link["target"], f"@{rsp}"], env=self.env, capture_output=True, text=True,
                              errors="replace", **low)
        if done.returncode != 0:
            with self.log.open("a", encoding="utf-8") as log:
                log.write(done.stdout + done.stderr)
            raise Failed("compile", f"the compiler failed, see {self.log}: {done.stderr.strip()[:300]}")

    def compile(self, source: Path, ppc: Path) -> Path:
        obj = self.work / "obj" / (source.stem + ".o")
        stamp = obj.with_suffix(".sha1")
        key = hashlib.sha1(source.read_bytes() + json.dumps(self.link, sort_keys=True).encode()).hexdigest()
        if obj.is_file() and stamp.is_file() and stamp.read_text() == key:
            return obj
        inc = self.toolkit / "include"
        flags = CXXFLAGS + ["-DPPC_CALL_INDIRECT_FUNC(x)=tov::CallIndirect(ctx,base,x)", "-D_FILE_OFFSET_BITS=64", f"-I{ppc}", f"-I{inc}",
                            f"-I{inc / 'simde'}", "-include", inc / "indirect.h"]
        self.run(flags + ["-c", source, "-o", obj], obj.stem + ".rsp")
        stamp.write_text(key)
        return obj

    def link_game(self, objects: list[Path], out: Path) -> None:
        lib = self.toolkit / "lib"
        out.parent.mkdir(parents=True, exist_ok=True)
        args = ["-mcpu=x86_64_v3", "-s", *objects, "-Wl,--whole-archive", lib / self.link["host"], "-Wl,--no-whole-archive",
                *(lib / n for n in self.link["libs"]), *self.link["system"], "-o", out]
        self.run(args, "link.rsp")


def build(data: Path, pe: Path, xex: bytes, toolkit: Path, zig: Path, jobs: int) -> Path:
    work = data / "build"
    (work / "obj").mkdir(parents=True, exist_ok=True)
    (work / "default.xex.in").write_bytes(xex)
    inp = work / "input"
    inp.mkdir(exist_ok=True)
    (work / "default.xex.in").replace(inp / "default.xex")
    shutil.copyfile(pe, inp / "default.pe")
    exe = ".exe" if os.name == "nt" else ""
    progress(0.27, "Translating the game's code")
    ppc = work / "xenon" / "ppc"
    if xenon_prepare.generate(ROOT / "config" / f"{RELEASE}.toml", inp / "default.pe", inp / "default.xex", work / "xenon",
                              toolkit / "bin" / f"XenonAnalyse{exe}", toolkit / "bin" / f"XenonRecomp{exe}", toolkit / "include" / "ppc_context.h") != 0:
        raise Failed("translate", f"the code could not be translated, see {work / 'xenon' / 'recompiler.log'}: is default.pe the one of this disc?")
    wanted = (ROOT / "runtime" / "ppc_config" / RELEASE / "ppc_config.h").read_text().split("#pragma once")[1].split()
    if (ppc / "ppc_config.h").read_text().split("#pragma once")[1].split() != wanted:
        raise Failed("translate", "default.pe does not have the layout of the supported release")
    stubs = work / "xenon" / "kernel_stubs.cpp"
    stubs.write_text(gen_import_stubs.render(gen_import_stubs.import_names((ppc / "ppc_recomp_shared.h").read_text())))
    sources = [*sorted(ppc.glob("ppc_recomp.*.cpp")), ppc / "ppc_func_mapping.cpp", stubs]
    compiler = Compiler(zig, toolkit, work)
    objects: list[Path] = []
    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        tasks = [pool.submit(compiler.compile, s, ppc) for s in sources]
        try:
            for n, task in enumerate(concurrent.futures.as_completed(tasks), 1):
                objects.append(task.result())
                progress(0.35 + 0.6 * n / len(sources), f"Compiling the game: {n}/{len(sources)}")
        except BaseException:
            pool.shutdown(cancel_futures=True)
            raise
    progress(0.96, "Linking")
    out = data / "bin" / f"tov{exe}"
    compiler.link_game(sorted(objects), out)
    for f in (toolkit / "runtime").iterdir():
        shutil.copy2(f, out.parent / f.name)
    return out


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("disc", type=Path)
    ap.add_argument("pe", type=Path)
    ap.add_argument("--data", type=Path, required=True)
    ap.add_argument("--toolkit", type=Path, default=ROOT / "toolkit")
    ap.add_argument("--zig", type=Path, default=ROOT / "zig" / ("zig.exe" if os.name == "nt" else "zig"))
    ap.add_argument("--jobs", type=int, default=0)
    args = ap.parse_args(argv[1:])
    data = args.data.resolve()
    try:
        progress(0.0, "Checking the disc image and the executable")
        iso = check_inputs(args.disc, args.pe)
        data.mkdir(parents=True, exist_ok=True)
        (data / "prepared.json").unlink(missing_ok=True)
        have = sum(f.stat().st_size for f in data.rglob("*") if f.is_file())
        if shutil.disk_usage(data).free + have < NEEDED_BYTES:
            raise Failed("disk-space", f"{NEEDED_BYTES // 1024**3} GB of free space are needed in {data}")
        copy_disc(iso, data / "disc")
        (data / "game").mkdir(exist_ok=True)
        shutil.copyfile(args.pe, data / "game" / "default.pe")
        build(data, data / "game" / "default.pe", iso.read_file("default.xex"), args.toolkit.resolve(), args.zig.resolve(), args.jobs or jobs_for_this_machine())
        shutil.rmtree(data / "build")
        (data / "prepared.json").write_text(json.dumps({"release": RELEASE}) + "\n")
    except Failed as e:
        print(f"result failed {e.code} {e}", flush=True)
        return 1
    except OSError as e:
        print(f"result failed io {e}", flush=True)
        return 1
    progress(1.0, "Ready")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
