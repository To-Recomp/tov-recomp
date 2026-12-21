import struct
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import ps3iso  # noqa: E402


def record(name: str, lba: int, size: int, flags: int) -> bytes:
    n = name.encode() + (b"" if flags & ps3iso.FLAG_DIR else b";1")
    r = bytearray(33 + len(n) + (1 - len(n) % 2 if len(n) % 2 == 0 else 0))
    r[0] = len(r)
    r[2:6] = struct.pack("<I", lba)
    r[10:14] = struct.pack("<I", size)
    r[25] = flags
    r[32] = len(n)
    r[33 : 33 + len(n)] = n
    return bytes(r)


def build_iso(path: Path, tree: dict, chunk: int = 4096) -> None:
    """tree: name -> bytes | dict. Files bigger than `chunk` are stored as several extents (multi-extent records)."""
    sectors: dict[int, bytes] = {}
    nxt = 20

    def put(data: bytes) -> int:
        nonlocal nxt
        lba = nxt
        for i in range(0, max(len(data), 1), 2048):
            sectors[nxt] = data[i : i + 2048]
            nxt += 1
        return lba

    def directory(node: dict) -> tuple[int, int]:
        body = b""
        for name, v in node.items():
            if isinstance(v, dict):
                lba, size = directory(v)
                body += record(name, lba, size, ps3iso.FLAG_DIR)
            else:
                parts = [v[i : i + chunk] for i in range(0, len(v), chunk)] or [b""]
                for i, part in enumerate(parts):
                    body += record(name, put(part), len(part), ps3iso.FLAG_MULTI if i + 1 < len(parts) else 0)
        padded = body.ljust((len(body) + 2047) // 2048 * 2048, b"\0")
        return put(padded), len(padded)

    root_lba, root_size = directory(tree)
    img = bytearray(nxt * 2048)
    pvd = bytearray(2048)
    pvd[0], pvd[1:6] = 1, b"CD001"
    pvd[40:48] = b"TESTVOL "
    struct.pack_into("<I", pvd, 158, root_lba)
    struct.pack_into("<I", pvd, 166, root_size)
    img[16 * 2048 : 17 * 2048] = pvd
    for lba, data in sectors.items():
        img[lba * 2048 : lba * 2048 + len(data)] = data
    path.write_bytes(bytes(img))


TREE = {
    "PS3_DISC.SFB": b"s" * 10,
    "PS3_GAME": {"USRDIR": {"BIG.SVO": bytes(range(256)) * 40, "SMALL.DAT": b"abc"}, "PARAM.SFO": b"p" * 5},
}


@pytest.fixture
def image(tmp_path):
    p = tmp_path / "g.iso"
    build_iso(p, TREE)
    return p


def test_multi_extent_file_is_one_entry_and_reads_whole(image):
    iso = ps3iso.Iso9660(image)
    ext, is_dir = iso.find("ps3_game/usrdir/big.svo")
    assert not is_dir and len(ext) == 3 and sum(s for _l, s in ext) == 10240
    assert iso.read_file("PS3_GAME/USRDIR/BIG.SVO") == bytes(range(256)) * 40
    assert iso.read_file("PS3_GAME/USRDIR/BIG.SVO", 5000) == (bytes(range(256)) * 40)[:5000]


def test_walk_lists_each_file_once(image):
    got = {p: (sz, d) for p, _e, sz, d in ps3iso.Iso9660(image).walk()}
    assert got["PS3_GAME/USRDIR/BIG.SVO"] == (10240, False)
    assert got["PS3_GAME/USRDIR"][1] is True and len(got) == 6


def test_read_file_misses(image):
    iso = ps3iso.Iso9660(image)
    assert iso.read_file("PS3_GAME") is None and iso.find("NOPE/X") is None


def test_extract_joins_extents(image, tmp_path):
    iso = ps3iso.Iso9660(image)
    out = tmp_path / "out"
    assert ps3iso.extract(iso, "PS3_GAME/USRDIR", out) == 2
    assert (out / "USRDIR" / "BIG.SVO").read_bytes() == bytes(range(256)) * 40
    with pytest.raises(FileNotFoundError):
        ps3iso.extract(iso, "missing", out)


def test_not_iso9660(tmp_path):
    p = tmp_path / "x.iso"
    p.write_bytes(b"\0" * 0x20000)
    with pytest.raises(ValueError):
        ps3iso.Iso9660(p)


def test_diff_and_ls(image, tmp_path, capsys):
    other = tmp_path / "o.iso"
    build_iso(other, {"PS3_DISC.SFB": b"x", "NEW.BIN": b"1"})
    assert ps3iso.main(["p", "diff", str(image), str(other)]) == 1
    assert "NEW.BIN: - | 1" in capsys.readouterr().out
    assert ps3iso.main(["p", "diff", str(image), str(image)]) == 0
    assert ps3iso.main(["p", "ls", str(image), "PS3_GAME/USRDIR"]) == 0
    assert "PS3_GAME/USRDIR/SMALL.DAT" in capsys.readouterr().out
