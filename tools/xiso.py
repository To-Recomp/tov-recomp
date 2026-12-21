#!/usr/bin/env python3
"""Read-only XDVDFS (Xbox 360 game partition) lister and extractor. Never decrypts anything.

    xiso.py ls <image.iso> [dir]                 recursive listing: size and path
    xiso.py extract <image.iso> <path> <dest>    copy one file or one directory tree out of the image
    xiso.py diff <a.iso> <b.iso>                 compare two images by path and size

The image is only read. Extracted files are the player's own data; never commit them.
"""
from __future__ import annotations

import struct
import sys
from pathlib import Path

SECTOR = 2048
XGD_BASES = (0, 0x2080000, 0xFD90000, 0x1FB20000, 0x4100000)  # XGD1, XGD2 (older/newer), XGD3 partition starts
XGD_MAGIC = b"MICROSOFT*XBOX*MEDIA"


class Xdvdfs:
    """Finds the game partition among the known XGD offsets, then walks the directory trees."""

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
        """Walk one directory's binary tree; yields (name, sector, size, is_dir)."""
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

    def walk(self, sector: int | None = None, size: int | None = None, prefix: str = ""):
        """Recursive listing; yields (path, sector, size, is_dir), directories before their content, sorted by name."""
        sector = self.root_sector if sector is None else sector
        size = self.root_size if size is None else size
        for name, sec, sz, is_dir in sorted(self.entries(sector, size), key=lambda e: e[0].lower()):
            yield prefix + name, sec, sz, is_dir
            if is_dir:
                yield from self.walk(sec, sz, prefix + name + "/")

    def find(self, path: str):
        """(sector, size, is_dir) of a path, or None. The root is (root_sector, root_size, True)."""
        sector, size, is_dir = self.root_sector, self.root_size, True
        for part in (p for p in path.split("/") if p):
            for name, sec, sz, d in self.entries(sector, size):
                if name.lower() == part.lower():
                    sector, size, is_dir = sec, sz, d
                    break
            else:
                return None
        return sector, size, is_dir

    def read_file(self, path: str, limit: int | None = None) -> bytes | None:
        loc = self.find(path)
        if loc is None or loc[2]:
            return None
        sector, size, _ = loc
        return self.read_at(sector, min(size, limit) if limit else size)

    def copy_file(self, sector: int, size: int, dest: Path) -> None:
        dest.parent.mkdir(parents=True, exist_ok=True)
        self.f.seek(self.base + sector * SECTOR)
        with dest.open("wb") as out:
            left = size
            while left:
                chunk = self.f.read(min(left, 1 << 20))
                if not chunk:
                    raise ValueError(f"image truncated while reading {dest.name}")
                out.write(chunk)
                left -= len(chunk)


def extract(iso: Xdvdfs, path: str, dest: Path) -> int:
    """Copy a file or a directory tree below `dest`; returns the number of files written."""
    loc = iso.find(path)
    if loc is None:
        raise FileNotFoundError(path)
    sector, size, is_dir = loc
    if not is_dir:
        iso.copy_file(sector, size, dest / Path(path).name)
        return 1
    root = path.strip("/")
    count = 0
    for name, sec, sz, d in iso.walk(sector, size, ""):
        if not d:
            iso.copy_file(sec, sz, dest / (Path(root).name if root else "") / name)
            count += 1
    return count


def listing(iso: Xdvdfs) -> dict[str, int]:
    return {p.lower(): sz for p, _s, sz, d in iso.walk() if not d}


def main(argv: list[str]) -> int:
    if len(argv) < 3 or argv[1] not in ("ls", "extract", "diff"):
        print(__doc__, file=sys.stderr)
        return 2
    cmd, iso = argv[1], Xdvdfs(Path(argv[2]))
    if cmd == "ls":
        loc = iso.find(argv[3]) if len(argv) > 3 else (iso.root_sector, iso.root_size, True)
        if loc is None or not loc[2]:
            print("not a directory", file=sys.stderr)
            return 1
        for p, _s, sz, d in iso.walk(loc[0], loc[1], argv[3].strip("/") + "/" if len(argv) > 3 else ""):
            print(f"{'<dir>' if d else sz:>12}  {p}")
    elif cmd == "extract":
        if len(argv) != 5:
            print(__doc__, file=sys.stderr)
            return 2
        print(f"{extract(iso, argv[3], Path(argv[4]))} file(s) written")
    else:
        a, b = listing(iso), listing(Xdvdfs(Path(argv[3])))
        for p in sorted(a.keys() | b.keys()):
            if a.get(p) != b.get(p):
                print(f"{p}: {a.get(p, '-')} | {b.get(p, '-')}")
        return 1 if a != b else 0
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
