#!/usr/bin/env python3
"""Check that a file or folder is the plain input `prepare` accepts, or say what to supply instead. Read-only, never decrypts.

    input_check.py <file-or-folder> [...]

Accepted:  Xbox 360 PE (MZ, PowerPC big-endian, loaded at 0x82000000), PS3 PPU ELF (ELF64 big-endian, PowerPC64),
           Switch folder holding `exefs/main` (NSO0) and `romfs/`.
Refused with a reason: XEX2 (encrypted/compressed), SELF, PKG, NSP/NCA, disc images.
Exit status 1 when any input is refused.
"""
from __future__ import annotations

import struct
import sys
from pathlib import Path

X360_BASE = 0x82000000
MACHINE_POWERPCBE = 0x1F2  # IMAGE_FILE_MACHINE_POWERPCBE
EM_PPC64 = 21


def check_file(path: Path) -> tuple[bool, str]:
    head = path.open("rb").read(0x1000)
    magic = head[:4]
    if magic == b"XEX2":
        return False, "XEX2 as found on the disc: encrypted/compressed. Supply the decrypted, decompressed PE (docs/input.md)"
    if magic == b"SCE\0":
        return False, "SELF: the payload is encrypted. Supply the decrypted ELF (docs/input.md)"
    if magic == b"\x7fPKG":
        return False, "PKG package: encrypted. Install it with a third-party tool and supply the decrypted ELF/content"
    if magic == b"PFS0" or path.suffix.lower() in (".nsp", ".xci", ".nca"):
        return False, "NSP/XCI/NCA: encrypted. Supply the extracted `exefs` and `romfs` folders"
    if path.suffix.lower() == ".iso":
        return False, "disc image: not a plain executable. Supply the decrypted executable (docs/input.md)"
    if head[:2] == b"MZ":
        pe = struct.unpack_from("<I", head, 0x3C)[0]
        if pe + 0x58 > len(head) or head[pe : pe + 4] != b"PE\0\0":
            return False, "MZ header without a PE signature"
        machine = struct.unpack_from("<H", head, pe + 4)[0]
        if machine != MACHINE_POWERPCBE:
            return False, f"PE machine {machine:#x}, expected PowerPC big-endian ({MACHINE_POWERPCBE:#x})"
        image_base = struct.unpack_from("<I", head, pe + 0x34)[0]
        if image_base != X360_BASE:
            return False, f"PE image base {image_base:#x}, expected {X360_BASE:#x}"
        return True, f"Xbox 360 PE, PowerPC, image base {image_base:#x}"
    if magic == b"\x7fELF":
        if head[4] != 2 or head[5] != 2:
            return False, "ELF is not 64-bit big-endian"
        machine = struct.unpack_from(">H", head, 18)[0]
        if machine != EM_PPC64:
            return False, f"ELF machine {machine}, expected PowerPC64 ({EM_PPC64})"
        return True, "PS3 PPU ELF (ELF64, big-endian, PowerPC64)"
    return False, f"unrecognised input ({magic.hex()})"


def check_folder(path: Path) -> tuple[bool, str]:
    main = path / "exefs" / "main"
    if not main.is_file():
        return False, "no `exefs/main` (NSO): supply the extracted exefs and romfs folders"
    if main.open("rb").read(4) != b"NSO0":
        return False, "`exefs/main` is not an NSO0 executable"
    if not (path / "romfs").is_dir():
        return False, "no `romfs/` folder next to `exefs/`"
    return True, "Switch exefs/romfs (NSO0 main)"


def main(argv: list[str]) -> int:
    if len(argv) < 2:
        print(__doc__, file=sys.stderr)
        return 2
    rc = 0
    for a in argv[1:]:
        p = Path(a)
        ok, msg = (check_folder(p) if p.is_dir() else check_file(p)) if p.exists() else (False, "does not exist")
        print(f"{'OK     ' if ok else 'REFUSED'} {a}: {msg}")
        rc |= not ok
    return rc


if __name__ == "__main__":
    sys.exit(main(sys.argv))
