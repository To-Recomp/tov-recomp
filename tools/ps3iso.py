#!/usr/bin/env python3
"""Read-only ISO 9660 lister and extractor for decrypted PS3 disc images. Files stored as several extents are joined.

    ps3iso.py ls <image.iso> [dir]                 recursive listing: size and path
    ps3iso.py extract <image.iso> <path> <dest>    copy one file or one directory tree out of the image
    ps3iso.py diff <a.iso> <b.iso>                 compare two images by path and size

Never decrypts anything: sectors of an encrypted image read as noise. The image is only read.
"""
from __future__ import annotations

import struct
import sys
from pathlib import Path

SECTOR = 2048
FLAG_DIR, FLAG_MULTI = 0x02, 0x80


class Iso9660:
    """Read-only ISO 9660 over a 2048-byte-sector image. A file is a list of (lba, size) extents."""

    def __init__(self, path: Path):
        self.f = path.open("rb")
        pvd = self.read_sector(16)
        if pvd[1:6] != b"CD001":
            raise ValueError("no ISO 9660 volume")
        self.volume = pvd[40:72].decode("ascii", "replace").strip()
        self.root = ([(struct.unpack_from("<I", pvd, 158)[0], struct.unpack_from("<I", pvd, 166)[0])], True)

    def read_sector(self, n: int) -> bytes:
        self.f.seek(n * SECTOR)
        return self.f.read(SECTOR)

    def read_extent(self, lba: int, size: int) -> bytes:
        self.f.seek(lba * SECTOR)
        return self.f.read(size)

    def entries(self, lba: int, size: int):
        """Directory records merged by name: yields (name, extents, is_dir). Multi-extent files become one entry."""
        data = self.read_extent(lba, size)
        pos, pending = 0, None
        while pos < len(data):
            n = data[pos]
            if n == 0:
                pos = (pos // SECTOR + 1) * SECTOR
                continue
            rec = data[pos : pos + n]
            pos += n
            name = rec[33 : 33 + rec[32]].decode("ascii", "replace").split(";")[0]
            if name in ("\x00", "\x01"):
                continue
            extent = (struct.unpack_from("<I", rec, 2)[0], struct.unpack_from("<I", rec, 10)[0])
            flags = rec[25]
            if pending and pending[0] == name:
                pending[1].append(extent)
            else:
                pending = [name, [extent], bool(flags & FLAG_DIR)]
            if not flags & FLAG_MULTI:
                yield tuple(pending)
                pending = None
        if pending:
            yield tuple(pending)

    def walk(self, extents=None, prefix: str = ""):
        """Recursive listing: yields (path, extents, size, is_dir), sorted by name within each directory."""
        extents = extents or self.root[0]
        lba, size = extents[0]
        for name, ext, is_dir in sorted(self.entries(lba, size), key=lambda e: e[0].upper()):
            yield prefix + name, ext, sum(s for _l, s in ext), is_dir
            if is_dir:
                yield from self.walk(ext, prefix + name + "/")

    def find(self, path: str):
        """(extents, is_dir) of a path, or None."""
        extents, is_dir = self.root
        for part in (p for p in path.upper().replace("\\", "/").split("/") if p):
            lba, size = extents[0]
            for name, ext, d in self.entries(lba, size):
                if name.upper() == part:
                    extents, is_dir = ext, d
                    break
            else:
                return None
        return extents, is_dir

    def read_file(self, path: str, limit: int | None = None) -> bytes | None:
        loc = self.find(path)
        if loc is None or loc[1]:
            return None
        out, left = bytearray(), limit
        for lba, size in loc[0]:
            take = size if left is None else min(size, left)
            out += self.read_extent(lba, take)
            if left is not None:
                left -= take
                if not left:
                    break
        return bytes(out)

    def copy_file(self, extents, dest: Path) -> None:
        dest.parent.mkdir(parents=True, exist_ok=True)
        with dest.open("wb") as out:
            for lba, size in extents:
                self.f.seek(lba * SECTOR)
                left = size
                while left:
                    chunk = self.f.read(min(left, 1 << 20))
                    if not chunk:
                        raise ValueError(f"image truncated while reading {dest.name}")
                    out.write(chunk)
                    left -= len(chunk)


def extract(iso: Iso9660, path: str, dest: Path) -> int:
    """Copy a file or a directory tree below `dest`; returns the number of files written."""
    loc = iso.find(path)
    if loc is None:
        raise FileNotFoundError(path)
    extents, is_dir = loc
    if not is_dir:
        iso.copy_file(extents, dest / Path(path).name)
        return 1
    root = Path(path.strip("/")).name
    count = 0
    for name, ext, _sz, d in iso.walk(extents):
        if not d:
            iso.copy_file(ext, dest / root / name)
            count += 1
    return count


def listing(iso: Iso9660) -> dict[str, int]:
    return {p.upper(): sz for p, _e, sz, d in iso.walk() if not d}


def main(argv: list[str]) -> int:
    if len(argv) < 3 or argv[1] not in ("ls", "extract", "diff"):
        print(__doc__, file=sys.stderr)
        return 2
    cmd, iso = argv[1], Iso9660(Path(argv[2]))
    if cmd == "ls":
        start, prefix = iso.root[0], ""
        if len(argv) > 3:
            loc = iso.find(argv[3])
            if loc is None or not loc[1]:
                print("not a directory", file=sys.stderr)
                return 1
            start, prefix = loc[0], argv[3].strip("/") + "/"
        for p, _e, sz, d in iso.walk(start, prefix):
            print(f"{'<dir>' if d else sz:>12}  {p}")
    elif cmd == "extract":
        if len(argv) != 5:
            print(__doc__, file=sys.stderr)
            return 2
        print(f"{extract(iso, argv[3], Path(argv[4]))} file(s) written")
    else:
        a, b = listing(iso), listing(Iso9660(Path(argv[3])))
        for p in sorted(a.keys() | b.keys()):
            if a.get(p) != b.get(p):
                print(f"{p}: {a.get(p, '-')} | {b.get(p, '-')}")
        return 1 if a != b else 0
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
