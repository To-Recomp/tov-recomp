#!/usr/bin/env python3
"""Identify a game dump from the player's library and match it against dumps.toml.

Game-agnostic: reads facts from the file itself and from the `dumps.toml` given on the command line.
Read-only, never decrypts. Understands:

  Xbox 360 disc image (.iso, XGD1/2/3 XDVDFS)  volume, `default.xex` header (title id, media id, version, entry, encryption)
  Xbox 360 `default.xex`                       the same header
  PS3 disc image (.iso, ISO 9660)              PARAM.SFO (title id, versions), whether the image regions are decrypted (EBOOT.BIN SELF header readable)
  PS3 package (.pkg)                           content id, package type
  Switch NSP (PFS0)                            entry list (names and sizes)

    dump_identify.py dumps.toml <file-or-folder> [...]

Exit status is 1 when a dump is not listed in `dumps.toml`.
"""
from __future__ import annotations

import hashlib
import struct
import sys
import tomllib
from pathlib import Path

DISC_EXT, NSP_EXT, PKG_EXT, XEX_EXT = {".iso"}, {".nsp"}, {".pkg"}, {".xex"}
SECTOR = 2048
XGD_BASES = (0, 0x2080000, 0xFD90000, 0x1FB20000, 0x4100000)  # XGD1, XGD2 (older/newer), XGD3 partition starts
XGD_MAGIC = b"MICROSOFT*XBOX*MEDIA"


def sha1_of(path: Path) -> str:
    h = hashlib.sha1()
    with path.open("rb") as f:
        while chunk := f.read(1 << 20):
            h.update(chunk)
    return h.hexdigest()


# ---------------------------------------------------------------------------------------------- Switch


def pfs0_header(path: Path) -> dict:
    """List the entries of an NSP (a PFS0 container). Plain file names and sizes only; nothing inside is opened."""
    with path.open("rb") as f:
        head = f.read(16)
        if head[:4] != b"PFS0":
            return {"platform": "switch", "error": "not a PFS0 container"}
        count, strtab = struct.unpack_from("<II", head, 4)
        table = f.read(24 * count)
        names = f.read(strtab)
    entries = []
    for i in range(count):
        _off, size, noff, _ = struct.unpack_from("<QQII", table, 24 * i)
        entries.append(f"{names[noff : names.index(b'\0', noff)].decode('utf-8', 'replace')} ({size} B)")
    return {"platform": "switch", "container": "NSP (PFS0)", "entries": "; ".join(entries)}


# ---------------------------------------------------------------------------------------------- Xbox 360


class Xdvdfs:
    """Read-only XDVDFS (Xbox 360 game partition). Finds the partition among the known XGD offsets."""

    def __init__(self, path: Path):
        self.f = path.open("rb")
        for base in XGD_BASES:
            self.f.seek(base + 0x10000)
            vd = self.f.read(SECTOR)
            if vd[:20] == XGD_MAGIC:
                self.base = base
                self.root_sector, self.root_size = struct.unpack_from("<II", vd, 20)
                return
        raise ValueError("no XDVDFS volume")

    def read_at(self, sector: int, size: int) -> bytes:
        self.f.seek(self.base + sector * SECTOR)
        return self.f.read(size)

    def entries(self, sector: int, size: int):
        """Walk a directory's binary tree; yields (name, sector, size, is_dir)."""
        data = self.read_at(sector, size)
        todo, seen = [0], set()
        while todo:
            off = todo.pop()
            if off in seen or off * 4 + 14 > len(data):
                continue
            seen.add(off)
            left, right, sec, sz, attr, nlen = struct.unpack_from("<HHIIBB", data, off * 4)
            if sec == 0xFFFFFFFF:
                continue
            yield data[off * 4 + 14 : off * 4 + 14 + nlen].decode("latin1"), sec, sz, bool(attr & 0x10)
            todo += [x for x in (left, right) if x not in (0, 0xFFFF)]

    def find(self, path: str):
        sector, size = self.root_sector, self.root_size
        for part in (p for p in path.split("/") if p):
            for name, sec, sz, _ in self.entries(sector, size):
                if name.lower() == part.lower():
                    sector, size = sec, sz
                    break
            else:
                return None
        return sector, size

    def read_file(self, path: str, limit: int | None = None) -> bytes | None:
        loc = self.find(path)
        if loc is None:
            return None
        sector, size = loc
        return self.read_at(sector, min(size, limit) if limit else size)


def xex_header(d: bytes) -> dict:
    """Summarise a XEX2 header. Nothing is decrypted: the basefile format flags tell whether the player must supply a plain PE."""
    if d[:4] != b"XEX2":
        return {"xex": f"not XEX2 ({d[:4].hex()})"}
    flags, _pe, _res, _sec, count = struct.unpack_from(">IIIII", d, 4)
    opt = {}
    for i in range(count):
        key, val = struct.unpack_from(">II", d, 0x18 + 8 * i)
        opt[key] = val
    info = {"xex_flags": hex(flags)}
    if 0x40006 in opt:
        media, ver, base_ver, title = struct.unpack_from(">IIII", d, opt[0x40006])
        info |= {"media_id": f"{media:08x}", "xex_version": ver, "title_id": f"{title:08x}"}
    if 0x3FF in opt:
        enc, comp = struct.unpack_from(">HH", d, opt[0x3FF] + 4)
        info["encryption"] = {0: "none", 1: "encrypted"}.get(enc, str(enc))
        info["compression"] = {0: "none", 1: "basic", 2: "normal (LZX)", 3: "delta"}.get(comp, str(comp))
    if 0x10100 in opt:
        info["entry_point"] = hex(opt[0x10100])
    if 0x10201 in opt:
        info["load_address"] = hex(opt[0x10201])
    return info


def xex_note(info: dict) -> str | None:
    if info.get("encryption") == "encrypted" or info.get("compression", "none") != "none":
        return "XEX is encrypted/compressed: the player must supply the decrypted, decompressed PE (`prepare` refuses this file)"
    return None


def xbox360_header(path: Path) -> dict:
    iso = Xdvdfs(path)
    info = {"platform": "xbox360", "xgd_partition": hex(iso.base)}
    xex = iso.read_file("default.xex")
    if xex is None:
        info["error"] = "no default.xex at the root"
    else:
        info["default.xex sha1"] = hashlib.sha1(xex).hexdigest()
        info |= xex_header(xex)
        info["default.xex size"] = len(xex)
    return info


# ---------------------------------------------------------------------------------------------- PS3


class Iso9660:
    """Read-only ISO 9660 over a 2048-byte-sector image."""

    def __init__(self, path: Path):
        self.f = path.open("rb")
        pvd = self.read_sector(16)
        if pvd[1:6] != b"CD001":
            raise ValueError("no ISO 9660 volume")
        self.volume = pvd[40:72].decode("ascii", "replace").strip()
        self.root = struct.unpack_from("<I", pvd, 156 + 2)[0], struct.unpack_from("<I", pvd, 156 + 10)[0]

    def read_sector(self, n: int) -> bytes:
        self.f.seek(n * SECTOR)
        return self.f.read(SECTOR)

    def _entries(self, lba: int, size: int):
        data = b"".join(self.read_sector(lba + i) for i in range((size + SECTOR - 1) // SECTOR))[:size]
        pos = 0
        while pos < len(data):
            n = data[pos]
            if n == 0:
                pos = (pos // SECTOR + 1) * SECTOR
                continue
            rec = data[pos : pos + n]
            name = rec[33 : 33 + rec[32]].decode("ascii", "replace").split(";")[0]
            yield name, struct.unpack_from("<I", rec, 2)[0], struct.unpack_from("<I", rec, 10)[0]
            pos += n

    def find(self, path: str):
        lba, size = self.root
        for part in (p for p in path.upper().replace("\\", "/").split("/") if p):
            for name, elba, esize in self._entries(lba, size):
                if name.upper() == part:
                    lba, size = elba, esize
                    break
            else:
                return None
        return lba, size

    def read_file(self, path: str, limit: int | None = None) -> bytes | None:
        loc = self.find(path)
        if loc is None:
            return None
        lba, size = loc
        size = min(size, limit) if limit else size
        return b"".join(self.read_sector(lba + i) for i in range((size + SECTOR - 1) // SECTOR))[:size]


def sfo_fields(sfo: bytes, wanted: set[str]) -> dict:
    out = {}
    if sfo[:4] != b"\0PSF":
        return out
    keys_off, data_off, n = struct.unpack_from("<III", sfo, 8)
    for i in range(n):
        koff, _fmt, ln, _mx, doff = struct.unpack_from("<HHIII", sfo, 20 + 16 * i)
        key = sfo[keys_off + koff : sfo.index(b"\0", keys_off + koff)].decode()
        if key in wanted:
            out[key.lower()] = sfo[data_off + doff : data_off + doff + ln].rstrip(b"\0").decode("utf-8", "replace")
    return out


def self_kind(head: bytes | None) -> str:
    if head is None:
        return "missing"
    if head[:4] == b"SCE\0":
        return "SELF header readable (image decrypted); the executable inside is still encrypted: the player must supply the decrypted ELF"
    return "not a SELF: image regions are encrypted, the player must supply a decrypted ISO or PS3_GAME folder"


def ps3_header(path: Path) -> dict:
    iso = Iso9660(path)
    info = {"platform": "ps3", "volume": iso.volume}
    sfo = iso.read_file("PS3_GAME/PARAM.SFO", 4096)
    if sfo:
        info |= sfo_fields(sfo, {"TITLE_ID", "TITLE", "VERSION", "APP_VER", "PS3_SYSTEM_VER", "CATEGORY"})
    info["EBOOT.BIN"] = self_kind(iso.read_file("PS3_GAME/USRDIR/EBOOT.BIN", 4))
    return info


def pkg_header(path: Path) -> dict:
    with path.open("rb") as f:
        head = f.read(0x80)
    if head[:4] != b"\x7fPKG":
        return {"platform": "ps3", "error": "not a PS3 package"}
    return {
        "platform": "ps3",
        "container": "PKG",
        "pkg_type": struct.unpack_from(">H", head, 6)[0],
        "content_id": head[0x30:0x54].rstrip(b"\0").decode("ascii", "replace"),
        "note": "package contents are encrypted: not inspected; install with the console or a third-party tool",
    }


# ---------------------------------------------------------------------------------------------- driver


def identify(path: Path) -> dict:
    ext = path.suffix.lower()
    info: dict = {"file": str(path), "size": path.stat().st_size}
    if ext in NSP_EXT:
        info.update(pfs0_header(path))
    elif ext in PKG_EXT:
        info.update(pkg_header(path))
    elif ext in XEX_EXT:
        info.update({"platform": "xbox360"} | xex_header(path.read_bytes()))
    elif ext in DISC_EXT:
        try:
            info.update(xbox360_header(path))
        except ValueError:
            try:
                info.update(ps3_header(path))
            except ValueError:
                info["error"] = "neither an Xbox 360 nor a PS3 disc image"
    else:
        info["error"] = f"unsupported extension {ext or '(none)'}"
        return info
    note = xex_note(info) if info.get("platform") == "xbox360" else None
    if note:
        info["note"] = note
    info["sha1"] = sha1_of(path)
    return info


def match(info: dict, releases: list[dict]) -> dict | None:
    for rel in releases:
        for dump in rel.get("dump", []):
            if dump.get("sha1") == info.get("sha1"):
                return {"release": rel["id"], "dump": dump["name"], "kind": dump["kind"]}
    return None


def walk(args: list[str]):
    for a in args:
        p = Path(a)
        if p.is_dir():
            for q in sorted(p.rglob("*")):
                if q.is_file() and q.suffix.lower() in DISC_EXT | NSP_EXT | PKG_EXT | XEX_EXT:
                    yield q
        else:
            yield p


def main(argv: list[str]) -> int:
    if len(argv) < 3:
        print(__doc__, file=sys.stderr)
        return 2
    with open(argv[1], "rb") as f:
        releases = tomllib.load(f).get("release", [])
    unknown = 0
    for path in walk(argv[2:]):
        info = identify(path)
        m = match(info, releases)
        unknown += m is None
        print(f"{path}")
        for k, v in info.items():
            if k != "file":
                print(f"  {k}: {v}")
        print(f"  match: {m if m else 'NOT LISTED in dumps.toml'}")
    return 1 if unknown else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
