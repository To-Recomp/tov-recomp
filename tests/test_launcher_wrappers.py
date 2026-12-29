"""The launcher's entry points, run with the variables a launcher AppImage leaks."""
import os
import subprocess
from pathlib import Path

import pytest

PACKAGING = Path(__file__).resolve().parents[1] / "packaging"
FAKE = '#!/bin/sh\necho "home=${PYTHONHOME-unset} path=${PYTHONPATH-unset} ld=${LD_LIBRARY_PATH-unset} preload=${LD_PRELOAD-unset}"\n'
LEAKED = {"PYTHONHOME": "/tmp/leak/usr/", "PYTHONPATH": "/tmp/leak/usr/share/pyshared/:", "LD_LIBRARY_PATH": "/tmp/leak/usr/lib"}


@pytest.mark.skipif(os.name == "nt", reason="POSIX shell")
@pytest.mark.parametrize("wrapper, program", [("tov-prepare", "install dir/python/bin/python3"), ("tov-start", "data dir/bin/tov")])
def test_leaked_appimage_variables_do_not_reach_the_program(tmp_path, wrapper, program):
    install = tmp_path / "install dir"
    install.mkdir()
    script = install / wrapper
    script.write_bytes((PACKAGING / wrapper).read_bytes())
    script.chmod(0o755)
    fake = tmp_path / program
    fake.parent.mkdir(parents=True)
    fake.write_text(FAKE)
    fake.chmod(0o755)
    done = subprocess.run([str(script), "--data", str(tmp_path / "data dir")], env={"PATH": os.environ["PATH"], **LEAKED},
                          capture_output=True, text=True, check=True)
    assert done.stdout.strip() == "home=unset path=unset ld=unset preload=unset"
