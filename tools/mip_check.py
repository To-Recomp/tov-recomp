#!/usr/bin/env python3
"""Check the decoded mip chains of a `TOV_GPU_DUMP_TEX` directory: each level must look like the level above, shrunk.

    mip_check.py <dumpdir> [--limit 20]

Reads `<addr>_vk<VkFormat>_<w>x<h>_mip<L>.dec` (R8, RGBA8, BC1, BC2, BC3). For every level it prints the mean absolute
difference (0..255) between the level and the 2x2 box average of the previous one. A level read from the wrong place (bad
mip offset or tiling) is noise or another picture and stands far above the rest; textures with sharp detail score higher
than smooth ones, so compare with `control`, the difference against the same level mirrored.
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

import numpy as np

NAME = re.compile(r"([0-9a-f]{8})_vk(\d+)_(\d+)x(\d+)_mip(\d+)\.dec$")
R8, RGBA8, BC1, BC2, BC3 = 9, 37, 133, 135, 137
BLOCK_BYTES = {BC1: 8, BC2: 16, BC3: 16}


def bc_colour(blocks: np.ndarray) -> np.ndarray:
    """(n, 8) colour blocks -> (n, 16, 3); the three-colour mode of BC1 is applied when c0 <= c1."""
    c = blocks[:, 0:4].copy().view("<u2").astype(np.int32)  # (n, 2)
    rgb = np.stack([(c >> 11) * 255 // 31, (c >> 5 & 63) * 255 // 63, (c & 31) * 255 // 31], axis=-1)  # (n, 2, 3)
    a, b = rgb[:, 0], rgb[:, 1]
    four = (c[:, 0] > c[:, 1])[:, None]
    pal = np.stack([a, b, np.where(four, (2 * a + b) // 3, (a + b) // 2), np.where(four, (a + 2 * b) // 3, 0)], axis=1)
    bits = blocks[:, 4:8].copy().view("<u4")[:, 0]
    idx = (bits[:, None] >> (2 * np.arange(16, dtype=np.uint32))) & 3
    return pal[np.arange(len(blocks))[:, None], idx]


def decode(data: bytes, fmt: int, w: int, h: int) -> np.ndarray:
    """One level (first slice) as an (h, w, channels) array."""
    raw = np.frombuffer(data, np.uint8)
    if fmt == R8:
        return raw[: w * h].reshape(h, w, 1).astype(np.int32)
    if fmt == RGBA8:
        return raw[: w * h * 4].reshape(h, w, 4).astype(np.int32)
    size = BLOCK_BYTES[fmt]
    wb, hb = (w + 3) // 4, (h + 3) // 4
    blocks = raw[: wb * hb * size].reshape(-1, size)
    texels = bc_colour(blocks[:, size - 8 :])  # BC2/BC3: the colour half follows the alpha half
    return texels.reshape(hb, wb, 4, 4, 3).swapaxes(1, 2).reshape(hb * 4, wb * 4, 3)[:h, :w]


def shrink(img: np.ndarray, w: int, h: int) -> np.ndarray:
    fy, fx = img.shape[0] // h, img.shape[1] // w
    return img[: h * fy, : w * fx].reshape(h, fy, w, fx, -1).mean(axis=(1, 3))


def chain(files: dict[int, Path], fmt: int, width: int, height: int) -> list[tuple[int, float, float]]:
    """(level, difference, control) for every level after the base."""
    out = []
    prev = decode(files[0].read_bytes(), fmt, width, height)
    for level in range(1, len(files)):
        w, h = max(width >> level, 1), max(height >> level, 1)
        cur = decode(files[level].read_bytes(), fmt, w, h)
        ref = shrink(prev, w, h)
        out.append((level, float(np.abs(cur - ref).mean()), float(np.abs(cur[::-1, ::-1] - ref).mean())))
        prev = cur
    return out


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("dumpdir", type=Path)
    ap.add_argument("--limit", type=int, default=20, help="worst textures to list")
    args = ap.parse_args(argv[1:])
    textures: dict[tuple[str, int, int, int], dict[int, Path]] = {}
    for p in args.dumpdir.glob("*.dec"):
        if m := NAME.match(p.name):
            textures.setdefault((m[1], int(m[2]), int(m[3]), int(m[4])), {})[int(m[5])] = p
    rows = []
    for (addr, fmt, w, h), files in textures.items():
        if len(files) < 2 or fmt not in (R8, RGBA8, *BLOCK_BYTES):
            continue
        levels = chain(files, fmt, w, h)
        big = [x for x in levels if min(w >> x[0], h >> x[0]) >= 4] or levels
        rows.append((max(x[1] for x in big), addr, fmt, w, h, levels))
    rows.sort(reverse=True)
    if not rows:
        print("no mip chains found")
        return 1
    all_d = [x[1] for r in rows for x in r[5]]
    all_c = [x[2] for r in rows for x in r[5]]
    print(f"{len(rows)} mip chains, {len(all_d)} levels: median difference {np.median(all_d):.1f}, median control {np.median(all_c):.1f}")
    for worst, addr, fmt, w, h, levels in rows[: args.limit]:
        print(f"  {addr} vk{fmt} {w}x{h}: " + " ".join(f"{level}:{d:.0f}/{c:.0f}" for level, d, c in levels))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
