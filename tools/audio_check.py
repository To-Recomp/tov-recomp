#!/usr/bin/env python3
"""Measure a TOV_AUDIO_DUMP capture (raw stereo float32, 48 kHz): level, clipping, channel separation and dropouts.

  audio_check.py <dump> [--window SECONDS]

A dropout is a run of 2 ms or more of exact silence on both channels between audible samples that last at least 2 ms on
each side: a decoder or mixer gap, not a quiet passage. Numbers do not replace listening.
"""
import argparse
import array
import math
import sys

RATE = 48000
GAP = RATE // 500  # 2 ms


def dropouts(frames_silent):
    """Start indexes of silent runs of at least GAP with at least GAP audible frames on both sides."""
    runs = []  # (silent, start, length)
    for i, s in enumerate(frames_silent):
        if runs and runs[-1][0] == s:
            runs[-1][2] += 1
        else:
            runs.append([s, i, 1])
    return [start for (s, start, n), before, after in zip(runs[1:-1], runs, runs[2:])
            if s and n >= GAP and before[2] >= GAP and after[2] >= GAP]


def measure(samples):
    """samples: interleaved stereo floats. Returns a dict of the measurements of one window."""
    left, right = samples[0::2], samples[1::2]
    n = len(left)
    if not n:
        return {"rms": 0.0, "peak": 0.0, "clipped": 0, "correlation": 0.0, "dropouts": []}
    el = sum(x * x for x in left)
    er = sum(x * x for x in right)
    lr = sum(a * b for a, b in zip(left, right))
    return {
        "rms": math.sqrt((el + er) / (2 * n)),
        "peak": max(max(map(abs, left)), max(map(abs, right))),
        "clipped": sum(1 for x in samples if abs(x) >= 1.0),
        "correlation": lr / math.sqrt(el * er) if el and er else 0.0,
        "dropouts": dropouts([a == 0.0 and b == 0.0 for a, b in zip(left, right)]),
    }


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("dump")
    p.add_argument("--window", type=float, default=10.0)
    args = p.parse_args()
    size = int(args.window * RATE) * 8
    total = 0
    with open(args.dump, "rb") as f:
        start = 0.0
        while chunk := f.read(size):
            samples = array.array("f", chunk[: len(chunk) // 8 * 8])
            m = measure(samples)
            total += len(m["dropouts"])
            where = " ".join(f"{start + i / RATE:.3f}s" for i in m["dropouts"][:5])
            print(f"{start:7.1f}s rms {m['rms']:.4f} peak {m['peak']:.3f} clipped {m['clipped']:5d} "
                  f"L/R {m['correlation']:+.2f} dropouts {len(m['dropouts'])} {where}")
            start += len(samples) / 2 / RATE
    print(f"{start:.1f} s, {total} dropouts")
    return 0


if __name__ == "__main__":
    sys.exit(main())
