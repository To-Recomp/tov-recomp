#!/usr/bin/env python3
"""Builds a TOV_INPUT_SCRIPT value (see docs/runtime.md): presses at presented-frame numbers, for automated runs.

  input_script.py press start@2300 up@2480 a@2540            single presses (button@frame[xhold])
  input_script.py mash a --from 2900 --to 9000 --every 45    a button pressed every N frames
  Several parts join with spaces; the result is printed on one line, ready for `TOV_INPUT_SCRIPT=$(...)`.

Buttons: a b x y start back up down left right lb rb, left stick lup ldown lleft lright.
"""
import argparse
import sys


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("press")
    p.add_argument("presses", nargs="+", help="button@frame or button@framexhold (default hold 8 frames)")
    m = sub.add_parser("mash")
    m.add_argument("button")
    m.add_argument("--from", dest="first", type=int, required=True)
    m.add_argument("--to", dest="last", type=int, required=True)
    m.add_argument("--every", type=int, default=45)
    m.add_argument("--hold", type=int, default=6)
    ap.add_argument("--append", default="", help="existing script to extend")
    args = ap.parse_args()
    items = [args.append] if args.append else []
    if args.cmd == "press":
        for spec in args.presses:
            button, _, rest = spec.partition("@")
            frame, _, hold = rest.partition("x")
            items.append(f"{int(frame)}:{button}:{int(hold) if hold else 8}")
    else:
        items += [f"{f}:{args.button}:{args.hold}" for f in range(args.first, args.last, args.every)]
    print(",".join(i for i in items if i))
    return 0


if __name__ == "__main__":
    sys.exit(main())
