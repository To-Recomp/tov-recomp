import struct
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import scel  # noqa: E402
import tss  # noqa: E402

NAT = 0xFFFFFFFF


def w(op: int, b1: int = 0, imm: int = 0, *ext: int) -> bytes:
    return struct.pack(">I", op << 24 | b1 << 16 | imm) + b"".join(struct.pack(">I", x) for x in ext)


def script(code: bytes, entry: int = 0, data: bytes = b"title\0", w10: int = NAT) -> bytes:
    off = 0x20 + len(code)
    head = tss.MAGIC + struct.pack(">7I", 0x20, entry, off, w10, len(code), len(data), 0x800)
    return head + code + data


# main: spsub 0; push 5 (kind 7: a word follows); call native id 0x30 with 1 argument; retype; spadd 4; pop; end
MAIN = w(17, 0, 0, 0) + w(2, 7, 0, 5) + w(5, 1, 0x30, NAT) + w(20, 7, 4) + w(16, 0, 0, 4) + w(1, 0) + w(7)


def test_word_count_follows_the_executables_fetches():
    assert [tss.word_count(int.from_bytes(w(op), "big")) for op in (0, 6, 7, 11, 14, 18, 20)] == [1] * 7
    assert [tss.word_count(int.from_bytes(w(op), "big")) for op in (3, 4, 5, 8, 9, 10, 16, 17, 19)] == [2] * 9
    # opcode 2: a word follows for kinds 1, 6, 7, 8 and when bit 0x80 (data segment offset) is set, not for the immediates
    assert [tss.word_count(int.from_bytes(w(2, k), "big")) for k in (2, 3, 4, 5, 7, 0x82, 6)] == [1, 1, 1, 1, 2, 2, 2]
    # opcode 1: only sub-opcodes 42 and 43 take a word
    assert [tss.word_count(int.from_bytes(w(1, k), "big")) for k in (0, 41, 42, 43, 44)] == [1, 1, 2, 2, 1]
    assert tss.word_count(0xDEADBEAF) == 1  # opcode 0xDE does nothing


def test_instructions_and_render():
    listing = [tss.render(pc, words) for pc, words in tss.instructions(MAIN)]
    assert listing == [
        "spsub 0x0",
        "push kind=0x7 imm=0x0 word=0x5",
        "call native id=0x30 argc=1",
        "retype b1=0x7 imm=0x4",
        "spadd 0x4",
        "alu sub=0",
        "end",
    ]
    with pytest.raises(ValueError, match="runs past"):
        list(tss.instructions(w(8)))  # jmp without its target word


def test_header_problems():
    good = script(MAIN)
    assert tss.header_problems(good) == []
    assert tss.header_problems(script(b"", entry=NAT)) == []  # no code, no entry
    bad = bytearray(good)
    struct.pack_into(">I", bad, 0x14, 0x7C)
    assert "+0x14" in tss.header_problems(bytes(bad))[0]
    bad = bytearray(good)
    struct.pack_into(">I", bad, 0x1C, 0x400)
    assert "0x800" in tss.header_problems(bytes(bad))[0]
    assert "no entry" in tss.header_problems(script(MAIN, entry=NAT))[0]
    assert "not a word-aligned pc" in tss.header_problems(script(MAIN, entry=2))[0]
    assert tss.header_problems(good + b"x")[0].startswith("+0x18")


def test_walk_follows_jumps_calls_and_conditionals_and_counts():
    code = (
        w(9, 0, 0, 0x20)  # 0x00 jz 0x20: both the target and the next instruction are executed
        + w(5, 0, 0xFFFF, 0x28)  # 0x08 call the script function at 0x28
        + w(8, 0, 0, 0x30)  # 0x10 jmp 0x30
        + w(0) * 2  # 0x18 never reached
        + w(7)  # 0x20 end
        + w(0)
        + w(6, 1)  # 0x28 ret
        + w(0)
        + w(7)  # 0x30 end
    )
    problems, counts = tss.walk(code, [0])
    assert problems == []
    assert counts["instructions"] == 6 and counts["script calls"] == 1 and counts["native calls"] == 0


def test_walk_reports_bad_flow():
    assert "outside the code" in tss.walk(w(8, 0, 0, 0x40), [0])[0][0]
    assert "outside the code" in tss.walk(w(8, 0, 0, 2), [0])[0][0]  # unaligned target
    # a jump into the operand word of the push at 0x08
    code = w(9, 0, 0, 0x0C) + w(2, 7, 0, 0x07000000) + w(7)
    assert "inside another instruction" in tss.walk(code, [0])[0][0]
    # execution falls off the end of the code
    assert "outside the code" in tss.walk(w(0), [0])[0][0]
    # the thread-exit sentinel is counted, not reported
    problems, counts = tss.walk(w(8, 0, 0, 0xDEADBEAF), [0])
    assert problems == [] and counts["jumps to the thread-exit sentinel"] == 1


def test_cli_check_and_disassembly(tmp_path, capsys):
    payload = script(MAIN)
    packed = b"\x00" + struct.pack("<II", len(payload), len(payload)) + payload
    base = 0x20 + 0x20
    total = base + len(packed)
    dat = bytearray(scel.MAGIC + struct.pack(">IIII", total, 0x20, 1, base) + struct.pack("<I", total) + b"\0" * 4)
    dat += struct.pack(">8I", 0, len(packed), len(payload), 0, 0, 0, 0, 0) + packed
    path = tmp_path / "scenario.dat"
    path.write_bytes(bytes(dat))
    assert tss.main(["tss", "--check", str(path)]) == 0
    out = capsys.readouterr().out
    assert "1 scripts" in out and "7 instructions" in out and "1 native calls" in out
    assert tss.main(["tss", "--dis", str(path), "0", "--data"]) == 0
    out = capsys.readouterr().out
    assert "call native id=0x30 argc=1" in out and "<- entry" in out and "title" in out
    # break the header: the check fails
    dat[0x40 + 0x1C] = 0
    path.write_bytes(bytes(dat))
    assert tss.main(["tss", "--check", str(path)]) == 1
