"""Builds tiny XDVDFS images for the tests. Each directory is a chain of nodes linked through the right pointer."""
import struct
from pathlib import Path

import xiso


def build_xiso(path: Path, tree: dict, base: int = 0xFD90000) -> None:
    """tree: name -> bytes (file) or dict (directory). Writes the image at `path`."""
    sectors: dict[int, bytes] = {}
    next_sec = 34

    def table(node: dict):
        nonlocal next_sec
        items = []
        for name, v in node.items():
            if isinstance(v, dict):
                items.append((name, *table(v), 0x10))
            else:
                sec = next_sec
                next_sec += max(1, (len(v) + 2047) // 2048)
                sectors[sec] = v
                items.append((name, sec, len(v), 0))
        raw, offs = bytearray(), []
        for name, *_ in items:
            offs.append(len(raw))
            raw += b"\0" * ((14 + len(name) + 3) // 4 * 4)
        for i, (name, sec, size, attr) in enumerate(items):
            right = offs[i + 1] // 4 if i + 1 < len(items) else 0
            node_b = struct.pack("<HHIIBB", 0, right, sec, size, attr, len(name)) + name.encode()
            raw[offs[i] : offs[i] + len(node_b)] = node_b
        sec = next_sec
        next_sec += max(1, (len(raw) + 2047) // 2048)
        sectors[sec] = bytes(raw)
        return sec, len(raw)

    root_sec, root_size = table(tree)
    img = bytearray(base + next_sec * 2048)
    img[base + 0x10000 : base + 0x10000 + 20] = xiso.XGD_MAGIC
    struct.pack_into("<II", img, base + 0x10000 + 20, root_sec, root_size)
    for sec, data in sectors.items():
        img[base + sec * 2048 : base + sec * 2048 + len(data)] = data
    path.write_bytes(bytes(img))
