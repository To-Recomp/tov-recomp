#!/usr/bin/env python3
"""Read and disassemble the `TSS` scripts inside a Vesperia `scenario.dat` (the decompressed TO8SCEL payloads).

    tss.py --list scenario.dat                  header of every script
    tss.py --dis scenario.dat INDEX [--data]    disassemble entry INDEX (with --data, also dump the data segment strings)
    tss.py --check scenario.dat                 decompress every script, verify the header words and follow the control flow
                                                of all of them from their entry points (fails on any contradiction)

A TSS script is a program for the executable's stack virtual machine. The layout and the instruction set are read from the
recompiled code, see docs/data.md: sub_820D0A40 loads a script (header words), sub_820CF440 fetches and executes
instructions, sub_820CD4A8 is opcode 1's second-level switch, sub_820D09B0 runs every live thread once.

Header, big-endian (what sub_820D0A40 does with each word):
  0x00 "TSS\\0"
  0x04 code offset: VM code base = script + this (always 0x20)
  0x08 entry pc of thread 0, a byte offset from the code base (0xFFFFFFFF when the script has no code)
  0x0C data segment offset: VM data base = script + this (up to the end of the script)
  0x10 start pc of threads the host starts with sub_820D0718 (0xFFFFFFFF = none; an op 0x11 word on all 361 scripts that have one)
  0x14 code size (= data offset - code offset), copied to VM+20
  0x18 data segment size (= script size - data offset), copied to VM+24
  0x1C 0x800 on every script; copied to VM+28, no reader found (a thread's stack pointer starts at the constant 0x800)

Instructions are 32-bit big-endian words `op:8 b1:8 imm16:16` fetched at `pc`; pc counts bytes from the code base and moves
on by 4 per word. Some opcodes read one more word at the pc (`word_count`). Opcode 0 and every opcode above 20 do nothing
(sub_820CF440 sends them to its loop head), so a stray 0xDEADBEAF word inside the code is harmless.
"""
from __future__ import annotations

import struct
import sys
from dataclasses import dataclass
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import scel  # noqa: E402

MAGIC = b"TSS\0"

# mnemonic; the comment gives the handler in sub_820CF440 (guest address) and what it does
OPS = {
    0: "nop",  # the default branch, also opcodes above 20
    1: "alu",  # 0x820D0628: sub_820CD4A8(vm, word), b1 = sub-opcode 0..44; sub-opcode 0 pops one value entry
    2: "push",  # 0x820D0030: push a typed value entry
    3: "ldl",  # 0x820D021C: push a variable entry: address = frame pointer - word, value loaded by sub_820CC618
    4: "ldd",  # 0x820D021C: push a variable entry: address = data segment + word
    5: "call",  # 0x820CF5B0: second word -1 = host function id imm16 with b1 arguments, else script call to that pc
    6: "ret",  # 0x820CFB08: stack pointer = frame pointer, pop frame pointer, pop return pc
    7: "end",  # 0x820D06B0: thread 0: the run returns 1 (finished); other threads: freed
    8: "jmp",  # 0x820CFC24: pc = next word
    9: "jz",  # 0x820CFC64: next word is the target, taken if the last popped entry is 0
    10: "jnz",  # 0x820CFCC8: taken if the last popped entry is not 0
    11: "jmpr",  # 0x820CFD2C: pc += signed imm16 (bytes, from the next instruction); never on the Japan disc
    12: "jzr",  # 0x820CFD54: never on the Japan disc
    13: "jnzr",  # 0x820CFD9C: never on the Japan disc
    14: "arg",  # 0x820CFDE4: push the last popped entry on the data stack; imm16 != 0 converts it first (sub_820CD368)
    15: "popr",  # 0x820CFF48: pop the data stack into the last popped entry; never on the Japan disc
    16: "spadd",  # 0x820CFFA0: stack pointer += next word (drops call arguments)
    17: "spsub",  # 0x820CFFE8: stack pointer -= next word (reserves locals)
    18: "nop",  # 0x820D06A4; never on the Japan disc
    19: "spawn",  # 0x820CF898: start a thread at the next word, b1 arguments from the data stack
    20: "retype",  # 0x820D0638: set the type word of the entry a call just pushed to 0x200 | b1, aux to imm16
}
MAX_OP = 20
OP1_EXTRA_WORD = (42, 43)  # sub-opcodes of opcode 1 that fetch one more word (0x820CF018, 0x820CF24C)
OP2_WORD_KINDS = (1, 6, 7, 8)  # b1 values of opcode 2 that fetch a 32-bit word; b1 & 0x80 also does (data segment offset)
TWO_WORD_OPS = (3, 4, 5, 8, 9, 10, 16, 17, 19)
NATIVE = 0xFFFFFFFF  # opcode 5: second word == -1 is a call into the host, anything else a script address


@dataclass
class Header:
    code_off: int
    entry: int
    data_off: int
    w10: int
    w14: int
    w18: int
    w1c: int


def parse_header(data: bytes) -> Header:
    if data[:4] != MAGIC or len(data) < 0x20:
        raise ValueError("not a TSS script")
    code_off, entry, data_off, w10, w14, w18, w1c = struct.unpack_from(">7I", data, 4)
    return Header(code_off, entry, data_off, w10, w14, w18, w1c)


def word_count(w: int) -> int:
    """Words taken by the instruction starting with word `w` (what sub_820CF440 and sub_820CD4A8 fetch)."""
    op, b1 = w >> 24, w >> 16 & 0xFF
    if op == 1:
        return 2 if b1 in OP1_EXTRA_WORD else 1
    if op == 2:
        return 2 if b1 & 0x80 or b1 in OP2_WORD_KINDS else 1
    return 2 if op in TWO_WORD_OPS else 1


def instructions(code: bytes):
    """Linear sweep: yield (pc, words). Raises ValueError if the last instruction runs past the end of `code`."""
    pc = 0
    while pc < len(code):
        w = struct.unpack_from(">I", code, pc)[0]
        n = word_count(w)
        if pc + 4 * n > len(code):
            raise ValueError(f"instruction at {pc:#x} runs past the end of the code")
        yield pc, struct.unpack_from(f">{n}I", code, pc)
        pc += 4 * n


def _s16(x: int) -> int:
    return (x & 0xFFFF) - 0x10000 if x & 0x8000 else x & 0xFFFF


def render(pc: int, words: tuple[int, ...]) -> str:
    w = words[0]
    op, b1, imm = w >> 24, w >> 16 & 0xFF, w & 0xFFFF
    name = OPS.get(op, f"op{op:#x}" if op > MAX_OP else "nop")
    ext = words[1] if len(words) > 1 else None
    if op == 5:
        what = "native" if ext == NATIVE else f"{ext:#x}"
        return f"call {what} id={imm:#x} argc={b1}"
    if op in (8, 9, 10):
        return f"{name} {ext:#x}"
    if op in (11, 12, 13):
        return f"{name} {pc + 4 + _s16(imm):#x}"
    if op == 1:
        return f"alu sub={b1}" + (f" arg={ext:#x}" if ext is not None else "")
    if op == 2:
        return f"push kind={b1:#x} imm={imm:#x}" + (f" word={ext:#x}" if ext is not None else "")
    if op in (3, 4):
        return f"{name} b1={b1:#x} imm={imm:#x} off={ext:#x}"
    if op in (16, 17):
        return f"{name} {ext:#x}"
    if op == 19:
        return f"spawn {ext:#x}"
    if op in (6, 20):
        return f"{name} b1={b1:#x} imm={imm:#x}"
    return f"{name} b1={b1:#x} imm={imm:#x}" if (w & 0xFFFFFF) else name


def header_problems(data: bytes) -> list[str]:
    """Header facts that hold for every script on the Japan disc (1 339 scripts)."""
    try:
        h = parse_header(data)
    except ValueError as e:
        return [str(e)]
    problems = []
    code_size = h.data_off - h.code_off
    if h.code_off != 0x20:
        problems.append(f"code offset {h.code_off:#x}, expected 0x20")
    if h.data_off < h.code_off or h.data_off > len(data) or code_size % 4:
        problems.append("data offset is not a word-aligned position inside the script")
        return problems
    if h.w14 != code_size:
        problems.append(f"+0x14 is {h.w14:#x}, code size is {code_size:#x}")
    if h.data_off + h.w18 != len(data):
        problems.append(f"+0x18 is {h.w18:#x}, data segment size is {len(data) - h.data_off:#x}")
    if h.w1c != 0x800:
        problems.append(f"+0x1C is {h.w1c:#x}, expected 0x800")
    for name, pc in (("entry", h.entry), ("+0x10", h.w10)):
        if pc != 0xFFFFFFFF and (pc % 4 or pc >= code_size):
            problems.append(f"{name} {pc:#x} is not a word-aligned pc inside the code")
    if h.entry == 0xFFFFFFFF and code_size:
        problems.append("script has code but no entry")
    return problems


DEAD = 0xDEADBEAF  # the return pc spawn (opcode 19) pushes under a new thread (sub_820CF898); 6 scripts jump to it


def walk(code: bytes, roots: list[int]) -> tuple[list[str], dict[str, int]]:
    """Follow the control flow of `code` from `roots` the way sub_820CF440 would (both sides of a conditional, jump targets,
    script call targets and their return points, spawn targets) and report what contradicts the decoding rules: an
    instruction that runs past the code, a jump or call target outside the code or not word-aligned, two instructions that
    overlap. Returns (problems, counts)."""
    n = len(code) // 4
    state = bytearray(n)  # 0 unseen, 1 first word of an instruction, 2 operand word
    problems: list[str] = []
    counts = {"instructions": 0, "native calls": 0, "script calls": 0, "jumps to the thread-exit sentinel": 0}
    work = [r for r in roots if r != 0xFFFFFFFF]

    def target(src: int, t: int) -> None:
        if t == DEAD:
            counts["jumps to the thread-exit sentinel"] += 1
        elif t % 4 or t >= len(code):
            problems.append(f"{src:#x}: target {t:#x} outside the code")
        else:
            work.append(t)

    while work:
        pc = work.pop()
        while True:
            if pc % 4 or pc // 4 >= n:
                problems.append(f"flow reaches {pc:#x}, outside the code")
                break
            if state[pc // 4]:
                if state[pc // 4] == 2:
                    problems.append(f"{pc:#x}: instruction starts inside another instruction")
                break
            w = struct.unpack_from(">I", code, pc)[0]
            k = word_count(w)
            if pc // 4 + k > n:
                problems.append(f"{pc:#x}: instruction runs past the end of the code")
                break
            if k == 2 and state[pc // 4 + 1] == 1:
                problems.append(f"{pc:#x}: operand word is the start of another instruction")
                break
            state[pc // 4] = 1
            if k == 2:
                state[pc // 4 + 1] = 2
            counts["instructions"] += 1
            op = w >> 24
            ext = struct.unpack_from(">I", code, pc + 4)[0] if k == 2 else 0
            nxt = pc + 4 * k
            if op == 8:
                target(pc, ext)
                break
            if op in (9, 10, 19):
                target(pc, ext)
            elif op == 5:
                if ext == NATIVE:
                    counts["native calls"] += 1
                else:
                    counts["script calls"] += 1
                    target(pc, ext)
            elif op == 11:
                target(pc, nxt + _s16(w))
                break
            elif op in (12, 13):
                target(pc, nxt + _s16(w))
            elif op in (6, 7):
                break
            pc = nxt
    return problems, counts


def code_problems(data: bytes) -> tuple[list[str], dict[str, int]]:
    h = parse_header(data)
    return walk(data[h.code_off : h.data_off], [h.entry, h.w10])


def load(path: Path, index: int) -> bytes:
    s = scel.read_scel(path)
    e = s.entries[index]
    if e.size == 0:
        raise ValueError(f"entry {index} is empty")
    with path.open("rb") as f:
        f.seek(s.base + e.offset)
        return scel.unpack(f.read(e.size))


def main(argv: list[str]) -> int:
    args = argv[1:]
    if len(args) < 2 or args[0] not in ("--list", "--dis", "--check"):
        print(__doc__, file=sys.stderr)
        return 2
    mode, path = args[0], Path(args[1])
    if mode == "--dis":
        data = load(path, int(args[2]))
        h = parse_header(data)
        code = data[h.code_off : h.data_off]
        for pc, words in instructions(code):
            print(f"{pc:06x}  {' '.join(f'{x:08x}' for x in words):<18} {render(pc, words)}" + ("   <- entry" if pc == h.entry else ""))
        if "--data" in args:
            seg = data[h.data_off :]
            print(f"-- data segment {len(seg)} bytes; strings:")
            off = 0
            for chunk in seg.split(b"\0"):
                if len(chunk) >= 3 and all(32 <= c < 127 for c in chunk):
                    print(f"{off:06x}  {chunk.decode()}")
                off += len(chunk) + 1
        return 0
    s = scel.read_scel(path)
    totals: dict[str, int] = {}
    problems: list[str] = []
    total = 0
    with path.open("rb") as f:
        for i, e in enumerate(s.entries):
            if e.size == 0:
                continue
            f.seek(s.base + e.offset)
            try:
                data = scel.unpack(f.read(e.size))
            except ValueError as err:
                problems.append(f"entry {i}: {err}")
                continue
            if mode == "--list":
                h = parse_header(data)
                print(f"{i:5} size {len(data):8} entry {h.entry:#8x} data {h.data_off:#8x} +10 {h.w10:#x} +14 {h.w14:#x} +18 {h.w18:#x} +1c {h.w1c:#x}")
                continue
            total += 1
            bad = header_problems(data)
            problems += [f"entry {i}: {p}" for p in bad]
            if bad:
                continue
            walk_problems, counts = code_problems(data)
            problems += [f"entry {i}: {p}" for p in walk_problems]
            for name, v in counts.items():
                totals[name] = totals.get(name, 0) + v
    if mode == "--check":
        print(f"{path}: {total} scripts")
        print("  " + ", ".join(f"{v} {k}" for k, v in totals.items()))
        for p in problems:
            print(f"  {p}")
        return int(bool(problems))
    return int(bool(problems))


if __name__ == "__main__":
    sys.exit(main(sys.argv))
