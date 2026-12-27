import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import audio_check  # noqa: E402

GAP = audio_check.GAP


def stereo(*runs):
    """runs: (value, frames) of identical left and right samples."""
    return [v for value, n in runs for _ in range(n) for v in (value, value)]


def test_gap_inside_sound_is_a_dropout():
    m = audio_check.measure(stereo((0.5, GAP), (0.0, GAP), (0.5, GAP)))
    assert m["dropouts"] == [GAP]


def test_leading_trailing_and_short_silences_are_not_dropouts():
    m = audio_check.measure(stereo((0.0, 4 * GAP), (0.5, GAP), (0.0, GAP - 1), (0.5, GAP), (0.0, 4 * GAP)))
    assert m["dropouts"] == []


def test_full_scale_samples_count_as_clipped():
    m = audio_check.measure(stereo((1.0, 3), (0.5, 3)))
    assert (m["clipped"], m["peak"]) == (6, 1.0)
