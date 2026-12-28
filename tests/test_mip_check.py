import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import mip_check  # noqa: E402


def write_chain(folder: Path, level1: np.ndarray) -> dict[int, Path]:
    base = np.add.outer(np.arange(8) * 20, np.arange(8) * 8).astype(np.uint8)
    paths = {}
    for level, img in enumerate((base, level1)):
        paths[level] = folder / f"0000000{level}.dec"
        paths[level].write_bytes(img.tobytes())
    return paths


def test_shrunk_level_scores_near_zero_and_a_wrong_one_does_not(tmp_path):
    base = np.add.outer(np.arange(8) * 20, np.arange(8) * 8)
    good = base.reshape(4, 2, 4, 2).mean(axis=(1, 3)).astype(np.uint8)
    [(_, diff, control)] = mip_check.chain(write_chain(tmp_path, good), mip_check.R8, 8, 8)
    assert diff == 0 and control > 30
    [(_, diff, _)] = mip_check.chain(write_chain(tmp_path, good[::-1, ::-1]), mip_check.R8, 8, 8)
    assert diff > 30


def test_bc1_block_decodes_both_palette_modes():
    # c0 = white > c1 = black: index 2 is two thirds white; c0 = black <= c1 = white: index 2 is the middle grey
    four = np.array([[0xFF, 0xFF, 0x00, 0x00, 0xAA, 0xAA, 0xAA, 0xAA]], np.uint8)
    three = np.array([[0x00, 0x00, 0xFF, 0xFF, 0xAA, 0xAA, 0xAA, 0xAA]], np.uint8)
    assert mip_check.bc_colour(four)[0, 0].tolist() == [170, 170, 170]
    assert mip_check.bc_colour(three)[0, 0].tolist() == [127, 127, 127]
