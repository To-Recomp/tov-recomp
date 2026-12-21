import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import dump_identify as di  # noqa: E402


def make_xex(enc=1, comp=1) -> bytes:
    """XEX2 header with the three optional headers the tool reads; fields are big-endian."""
    h = bytearray(0x200)
    h[0:4] = b"XEX2"
    struct.pack_into(">IIIII", h, 4, 1, 0x3000, 0, 0x90, 4)
    struct.pack_into(">II", h, 0x18, 0x40006, 0x100)  # execution info
    struct.pack_into(">II", h, 0x20, 0x3FF, 0x120)  # basefile format
    struct.pack_into(">II", h, 0x28, 0x10100, 0x8237F018)  # entry point (value stored inline)
    struct.pack_into(">II", h, 0x30, 0x10201, 0x82000000)  # load address (inline)
    struct.pack_into(">IIII", h, 0x100, 0x45A9E23A, 1, 1, 0x4E4D07E9)
    struct.pack_into(">IHH", h, 0x120, 24, enc, comp)
    return bytes(h)


def build_xiso(path: Path, files: dict[str, bytes], base: int):
    """One-directory XDVDFS: volume descriptor at base+0x10000, root table, then file data."""
    entries, sector, blobs = [], 34, {}
    for name, data in files.items():
        entries.append((name, sector, len(data)))
        blobs[sector] = data
        sector += (len(data) + 2047) // 2048
    # chain the entries as a degenerate tree: each node's right child is the next one
    table = bytearray()
    for i, (name, sec, size) in enumerate(entries):
        nlen = len(name)
        node = struct.pack("<HHIIBB", 0, (len(table) + (14 + nlen + 3) // 4 * 4) // 4 if i + 1 < len(entries) else 0, sec, size, 0, nlen) + name.encode()
        table += node.ljust((14 + nlen + 3) // 4 * 4, b"\xff")
    img = bytearray(base + sector * 2048 + 2048)
    img[base + 0x10000 : base + 0x10000 + 20] = di.XGD_MAGIC
    struct.pack_into("<II", img, base + 0x10000 + 20, 33, len(table))
    img[base + 33 * 2048 : base + 33 * 2048 + len(table)] = table
    for sec, data in blobs.items():
        img[base + sec * 2048 : base + sec * 2048 + len(data)] = data
    path.write_bytes(bytes(img))


def test_xex_header_reports_title_and_encryption():
    info = di.xex_header(make_xex())
    assert info["title_id"] == "4e4d07e9" and info["media_id"] == "45a9e23a"
    assert info["encryption"] == "encrypted" and info["compression"] == "basic"
    assert di.xex_note(info)


def test_plain_xex_has_no_note():
    assert di.xex_note(di.xex_header(make_xex(enc=0, comp=0))) is None


def test_xex_wrong_magic():
    assert "not XEX2" in di.xex_header(b"MZ\0\0")["xex"]


def test_xbox360_iso_reads_default_xex_at_xgd2_offset(tmp_path):
    iso = tmp_path / "g.iso"
    build_xiso(iso, {"readme.txt": b"x" * 10, "default.xex": make_xex()}, 0xFD90000)
    info = di.identify(iso)
    assert info["platform"] == "xbox360" and info["xgd_partition"] == "0xfd90000"
    assert info["title_id"] == "4e4d07e9" and "note" in info
    assert info["sha1"] == di.sha1_of(iso)


def test_unknown_iso_is_reported(tmp_path):
    p = tmp_path / "x.iso"
    p.write_bytes(b"\0" * 0x20000)
    assert "neither" in di.identify(p)["error"]


def test_pkg_header(tmp_path):
    p = tmp_path / "a.pkg"
    head = bytearray(0x80)
    head[0:4] = b"\x7fPKG"
    struct.pack_into(">H", head, 6, 1)
    head[0x30:0x30 + 14] = b"JP0700-ABC_00-"
    p.write_bytes(bytes(head))
    info = di.identify(p)
    assert info["content_id"].startswith("JP0700") and info["pkg_type"] == 1


def test_sfo_fields_and_self_kind():
    keys = b"TITLE_ID\0VERSION\0"
    data = b"BLJS10053\0\0\0\0\0\0\0" + b"01.01\0\0\0"
    head = struct.pack("<4sIIII", b"\0PSF", 0x101, 20 + 32, 20 + 32 + len(keys), 2)
    idx = struct.pack("<HHIII", 0, 0x204, 10, 16, 0) + struct.pack("<HHIII", 9, 0x204, 6, 8, 16)
    sfo = head + idx + keys + data
    assert di.sfo_fields(sfo, {"TITLE_ID", "VERSION"}) == {"title_id": "BLJS10053", "version": "01.01"}
    assert "still encrypted" in di.self_kind(b"SCE\0")
    assert "encrypted" in di.self_kind(b"\0\0\0\0")


def test_match_by_sha1():
    rels = [{"id": "r", "dump": [{"name": "d", "kind": "retail", "sha1": "ab"}]}]
    assert di.match({"sha1": "ab"}, rels) == {"release": "r", "dump": "d", "kind": "retail"}
    assert di.match({"sha1": "cd"}, rels) is None
