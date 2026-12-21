import struct
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import xiso  # noqa: E402
from xiso_image import build_xiso  # noqa: E402

TREE = {
    "default.xex": b"X" * 5000,
    "snd": {"a.spb": b"A" * 3000, "deep": {"b.se3": b"B" * 10}},
    "empty.dat": b"",
}


@pytest.fixture
def image(tmp_path):
    p = tmp_path / "g.iso"
    build_xiso(p, TREE)
    return p


def test_walk_lists_every_file_recursively(image):
    got = {p: (sz, d) for p, _s, sz, d in xiso.Xdvdfs(image).walk()}
    assert got["snd/deep/b.se3"] == (10, False)
    assert got["snd/"[:-1]][1] is True and got["default.xex"] == (5000, False)
    assert len(got) == 6


@pytest.mark.parametrize("base", xiso.XGD_BASES)
def test_partition_found_at_every_known_offset(tmp_path, base):
    p = tmp_path / "g.iso"
    build_xiso(p, TREE, base)
    assert xiso.Xdvdfs(p).read_file("default.xex") == b"X" * 5000


def test_find_is_case_insensitive_and_read_file_rejects_dirs(image):
    iso = xiso.Xdvdfs(image)
    assert iso.read_file("SND/A.SPB") == b"A" * 3000
    assert iso.read_file("snd") is None and iso.find("nope") is None


def test_extract_file_and_tree(image, tmp_path):
    iso = xiso.Xdvdfs(image)
    out = tmp_path / "out"
    assert xiso.extract(iso, "snd/a.spb", out) == 1
    assert (out / "a.spb").read_bytes() == b"A" * 3000
    assert xiso.extract(iso, "snd", out) == 2
    assert (out / "snd" / "deep" / "b.se3").read_bytes() == b"B" * 10
    with pytest.raises(FileNotFoundError):
        xiso.extract(iso, "missing", out)


def test_file_running_past_the_image_end_raises(image, tmp_path):
    data = bytearray(image.read_bytes())
    at = data.index(struct.pack("<II", 34, 5000))  # default.xex entry: sector, size
    struct.pack_into("<I", data, at + 4, 50_000_000)
    bad = tmp_path / "bad.iso"
    bad.write_bytes(bytes(data))
    with pytest.raises(ValueError):
        xiso.extract(xiso.Xdvdfs(bad), "default.xex", tmp_path / "o")


def test_diff_reports_size_and_missing(image, tmp_path, capsys):
    other = tmp_path / "o.iso"
    build_xiso(other, {"default.xex": b"X" * 4, "new.bin": b"1"})
    assert xiso.main(["xiso", "diff", str(image), str(other)]) == 1
    out = capsys.readouterr().out
    assert "default.xex: 5000 | 4" in out and "new.bin: - | 1" in out
    assert xiso.main(["xiso", "diff", str(image), str(image)]) == 0
