import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import dump_identify as di  # noqa: E402

LIBRARY = Path("/mnt/library/games/Tales of/Vesperia")
CONFIG = tomllib.loads((ROOT / "config" / "releases.toml").read_text())["release"]
DUMPS = {r["id"]: r for r in tomllib.loads((ROOT / "dumps.toml").read_text())["release"]}


def test_every_config_release_is_a_known_dump_release_with_the_same_title_id():
    for rel in CONFIG:
        assert rel["id"] in DUMPS, rel["id"]
        assert DUMPS[rel["id"]]["title_id"].upper() == rel["title_id"].upper()


def test_xbox360_media_ids_match_the_dump_entries():
    for rel in (r for r in CONFIG if "media_id" in r):
        media = {d["media_id"] for d in DUMPS[rel["id"]]["dump"]}
        assert media == {rel["media_id"]}


def test_xex_facts_agree_with_the_owner_images_when_present():
    import pytest

    images = {
        "x360-jp": LIBRARY / "Xbox 360/JPN/Tales of Vesperia (Japan, Korea).iso",
        "x360-eu": LIBRARY / "Xbox 360/EUR/Tales of Vesperia (Europe) (En,Fr,De)/Tales of Vesperia (Europe) (En,Fr,De).iso",
    }
    found = [(r, images[r["id"]]) for r in CONFIG if r["id"] in images and images[r["id"]].exists()]
    if not found:
        pytest.skip("owner library not available")
    for rel, path in found:
        info = di.xbox360_header(path)
        assert info["title_id"] == rel["title_id"].lower()
        assert info["media_id"] == rel["media_id"].lower()
        assert info["xex_version"] == rel["xex_version"]
        assert int(info["entry_point"], 16) == rel["entry_point"]
        assert int(info["load_address"], 16) == rel["load_address"]
        assert info["default.xex size"] == rel["default_xex_size"]
