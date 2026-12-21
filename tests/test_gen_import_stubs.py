import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import gen_import_stubs as g  # noqa: E402

HEADER = """PPC_EXTERN_FUNC(sub_820B0000);
PPC_EXTERN_FUNC(__imp__sub_820B0000);
PPC_EXTERN_FUNC(__imp__XamFoo);
PPC_EXTERN_FUNC(__imp__NtBar);
PPC_EXTERN_FUNC(__imp__XamFoo);
PPC_EXTERN_FUNC(__savegprlr_14);
"""


def test_only_kernel_imports_are_listed_once_in_file_order():
    assert g.import_names(HEADER) == ["XamFoo", "NtBar"]


def test_render_defines_one_weak_function_per_import():
    text = g.render(["XamFoo", "NtBar"])
    assert text.count("PPC_WEAK_FUNC(__imp__") == 2 and 'UnimplementedImport("NtBar", ctx)' in text
