"""Collection rule: no decryption code and no keys in a To-Recomp repository. Guards the xenon/ fork of XenonRecomp."""
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FORBIDDEN = re.compile(r"AES_|aes\.h|tiny-AES|Xex2RetailKey|AESBlankIV|lzxd|libmspack|XexPatcher|xex_patcher|TinySHA1", re.I)


def test_xenon_tree_has_no_decryption_or_decompression_code():
    hits = []
    for path in (ROOT / "xenon").rglob("*"):
        if path.is_file() and path.suffix in {".c", ".cpp", ".h", ".hpp", ".inc", ".txt", ".cmake"}:
            for n, line in enumerate(path.read_text(errors="replace").splitlines(), 1):
                if FORBIDDEN.search(line):
                    hits.append(f"{path.relative_to(ROOT)}:{n}: {line.strip()[:80]}")
    assert not hits, "\n".join(hits)
