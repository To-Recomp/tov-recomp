import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import input_check as ic  # noqa: E402


def pe(machine=ic.MACHINE_POWERPCBE, base=ic.X360_BASE) -> bytes:
    h = bytearray(0x200)
    h[0:2] = b"MZ"
    struct.pack_into("<I", h, 0x3C, 0x80)
    h[0x80:0x84] = b"PE\0\0"
    struct.pack_into("<H", h, 0x84, machine)
    struct.pack_into("<I", h, 0x80 + 0x34, base)
    return bytes(h)


def elf(machine=ic.EM_PPC64, cls=2, data=2) -> bytes:
    h = bytearray(64)
    h[0:4] = b"\x7fELF"
    h[4], h[5] = cls, data
    struct.pack_into(">H", h, 18, machine)
    return bytes(h)


def run(tmp_path, content: bytes, name="f.bin"):
    p = tmp_path / name
    p.write_bytes(content)
    return ic.check_file(p)


def test_plain_pe_and_elf_accepted(tmp_path):
    assert run(tmp_path, pe())[0] and run(tmp_path, elf())[0]


def test_pe_wrong_machine_or_base_refused(tmp_path):
    assert "machine" in run(tmp_path, pe(machine=0x14C))[1]
    assert "image base" in run(tmp_path, pe(base=0x400000))[1]


def test_elf_wrong_machine_or_endianness_refused(tmp_path):
    assert "PowerPC64" in run(tmp_path, elf(machine=62))[1]
    assert "big-endian" in run(tmp_path, elf(data=1))[1]


def test_encrypted_containers_refused_with_what_to_supply(tmp_path):
    assert "decrypted, decompressed PE" in run(tmp_path, b"XEX2" + b"\0" * 64)[1]
    assert "decrypted ELF" in run(tmp_path, b"SCE\0" + b"\0" * 64)[1]
    assert "exefs" in run(tmp_path, b"PFS0" + b"\0" * 64)[1]
    assert not run(tmp_path, b"\0" * 64, "x.iso")[0]


def test_switch_folder(tmp_path):
    assert not ic.check_folder(tmp_path)[0]
    (tmp_path / "exefs").mkdir()
    (tmp_path / "exefs" / "main").write_bytes(b"NSO0" + b"\0" * 8)
    assert "romfs" in ic.check_folder(tmp_path)[1]
    (tmp_path / "romfs").mkdir()
    assert ic.check_folder(tmp_path)[0]
    (tmp_path / "exefs" / "main").write_bytes(b"XXXX")
    assert not ic.check_folder(tmp_path)[0]


def test_main_exit_status(tmp_path):
    good = tmp_path / "g.exe"
    good.write_bytes(pe())
    assert ic.main(["x", str(good)]) == 0
    assert ic.main(["x", str(good), str(tmp_path / "missing")]) == 1
