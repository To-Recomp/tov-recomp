#!/usr/bin/env python3
"""Inspect the guest memory of a running `tov` process (Linux, needs ptrace rights on the pid: same user).

  guest_mem.py snap PID FILE [--range 0x10000000-0x70000000]   save the non-zero 4 KiB pages of a guest range
  guest_mem.py floats A B [--min 0.05 --max 50]                list big-endian float32 words that changed between two snapshots
  guest_mem.py track SNAP... --min --max                       words whose float value moves the same way across 3+ snapshots
  guest_mem.py read PID ADDR [COUNT] [--f32|--u32]             print guest words live
  guest_mem.py find PID TEXT [--range LO-HI] [--context N]    search live guest memory for TEXT as ASCII/Shift-JIS bytes and
                                                              UTF-16 big-endian, print each hit with N bytes of context
  guest_mem.py find PID --word 0x0D02203C [--range LO-HI]     search for a 32-bit big-endian word (a pointer, say), 4-byte aligned

The guest space is a 4 GiB anonymous mapping `tov` makes at start-up (its first 0xA0000000 bytes show as one mapping in
/proc/PID/maps); guest address X lives at base + X, big-endian.
"""
import argparse
import re
import struct
import sys

import numpy as np

PAGE = 4096


def guest_base(pid):
    with open(f"/proc/{pid}/maps") as maps:
        for line in maps:
            m = re.match(r"([0-9a-f]+)-([0-9a-f]+) rw", line)
            if m and int(m.group(2), 16) - int(m.group(1), 16) == 0xA0000000:  # guest 0..0xA0000000; the physical views follow
                return int(m.group(1), 16)
    sys.exit("no guest mapping found: is that a tov process?")


def parse_range(text):
    lo, hi = (int(x, 0) for x in text.split("-"))
    return lo, hi


def snap(args):
    base = guest_base(args.pid)
    lo, hi = parse_range(args.range)
    pages = {}
    step = 1 << 20
    with open(f"/proc/{args.pid}/mem", "rb", buffering=0) as mem:
        for off in range(lo, hi, step):
            mem.seek(base + off)
            try:
                chunk = mem.read(min(step, hi - off))
            except OSError:
                continue
            arr = np.frombuffer(chunk, dtype=np.uint8)
            if not arr.any():
                continue
            for p in range(0, len(arr) - PAGE + 1, PAGE):
                if arr[p:p + PAGE].any():
                    pages[(off + p) // PAGE] = arr[p:p + PAGE].copy()
    idx = np.array(sorted(pages), dtype=np.uint32)
    data = np.stack([pages[i] for i in idx]) if len(idx) else np.zeros((0, PAGE), np.uint8)
    np.savez(args.file, idx=idx, data=data)
    print(f"{len(idx)} non-zero pages ({len(idx) * PAGE >> 20} MiB) -> {args.file}")


def load(path):
    z = np.load(path if path.endswith(".npz") else path + ".npz")
    return dict(zip(z["idx"].tolist(), z["data"]))


def as_f32(page):
    return page.view(">f4")


def floats(args):
    a, b = load(args.a), load(args.b)
    out = []
    for i in sorted(a.keys() & b.keys()):
        fa, fb = as_f32(a[i]).astype(np.float64), as_f32(b[i]).astype(np.float64)
        d = np.abs(fb - fa)
        ok = np.isfinite(fa) & np.isfinite(fb) & (d >= args.min) & (d <= args.max) & (np.abs(fa) < 1e6) & (np.abs(fb) < 1e6)
        for w in np.nonzero(ok)[0]:
            out.append((i * PAGE + int(w) * 4, fa[w], fb[w]))
    for addr, x, y in out[:args.limit]:
        print(f"{addr:08x}  {x:12.4f} -> {y:12.4f}")
    print(f"{len(out)} words changed", file=sys.stderr)


def track(args):
    snaps = [load(p) for p in args.snaps]
    common = set(snaps[0])
    for s in snaps[1:]:
        common &= s.keys()
    n = 0
    for i in sorted(common):
        v = np.stack([as_f32(s[i]).astype(np.float64) for s in snaps])
        d = np.diff(v, axis=0)
        mono = np.all(np.isfinite(v), axis=0) & np.all(np.abs(d) >= args.min, axis=0) & np.all(np.abs(d) <= args.max, axis=0)
        mono &= np.all(np.sign(d) == np.sign(d[0]), axis=0) & (np.abs(v).max(axis=0) < 1e6)
        if args.linear:  # constant speed: every step within the tolerance of the first one
            mono &= np.all(np.abs(d - d[0]) <= args.linear * np.abs(d[0]), axis=0)
        for w in np.nonzero(mono)[0]:
            n += 1
            if n <= args.limit:
                print(f"{i * PAGE + int(w) * 4:08x}  " + "  ".join(f"{x:12.4f}" for x in v[:, w]))
    print(f"{n} words move consistently", file=sys.stderr)


def read(args):
    base = guest_base(args.pid)
    addr = int(args.addr, 0)
    with open(f"/proc/{args.pid}/mem", "rb", buffering=0) as mem:
        mem.seek(base + addr)
        raw = mem.read(args.count * 4)
    for k in range(args.count):
        w = raw[k * 4:k * 4 + 4]
        print(f"{addr + 4 * k:08x}  {struct.unpack('>I', w)[0]:08x}  {struct.unpack('>f', w)[0]:14.5f}")


def find(args):
    base = guest_base(args.pid)
    lo, hi = parse_range(args.range)
    if args.word is not None:
        forms = {"word": struct.pack(">I", int(args.word, 0))}
    elif args.text is not None:
        forms = {"bytes": args.text.encode("utf-8"), "utf16be": args.text.encode("utf-16-be")}
    else:
        sys.exit("find: give TEXT or --word")
    step = 1 << 22
    hits = 0
    with open(f"/proc/{args.pid}/mem", "rb", buffering=0) as mem:
        for off in range(lo, hi, step):
            mem.seek(base + off)
            try:
                chunk = mem.read(min(step + 64, hi - off))
            except OSError:
                continue
            for name, needle in forms.items():
                at = chunk.find(needle)
                while at >= 0 and at < step:
                    if name == "word" and (off + at) % 4:
                        at = chunk.find(needle, at + 1)
                        continue
                    a, b = max(0, at - args.context), at + len(needle) + args.context
                    print(f"{off + at:08x} {name}: {chunk[a:b]!r}")
                    hits += 1
                    at = chunk.find(needle, at + 1)
    print(f"{hits} hits", file=sys.stderr)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("snap"); p.add_argument("pid", type=int); p.add_argument("file")
    p.add_argument("--range", default="0x10000000-0x70000000"); p.set_defaults(fn=snap)
    p = sub.add_parser("floats"); p.add_argument("a"); p.add_argument("b")
    p.add_argument("--min", type=float, default=0.05); p.add_argument("--max", type=float, default=50.0)
    p.add_argument("--limit", type=int, default=200); p.set_defaults(fn=floats)
    p = sub.add_parser("track"); p.add_argument("snaps", nargs="+")
    p.add_argument("--min", type=float, default=0.05); p.add_argument("--max", type=float, default=50.0)
    p.add_argument("--linear", type=float, default=0.0, help="keep only constant-speed words (relative tolerance)")
    p.add_argument("--limit", type=int, default=200); p.set_defaults(fn=track)
    p = sub.add_parser("read"); p.add_argument("pid", type=int); p.add_argument("addr")
    p.add_argument("count", type=int, nargs="?", default=1); p.set_defaults(fn=read)
    p = sub.add_parser("find"); p.add_argument("pid", type=int); p.add_argument("text", nargs="?"); p.add_argument("--word")
    p.add_argument("--range", default="0x10000000-0x70000000"); p.add_argument("--context", type=int, default=32)
    p.set_defaults(fn=find)
    args = ap.parse_args()
    args.fn(args)


if __name__ == "__main__":
    main()
