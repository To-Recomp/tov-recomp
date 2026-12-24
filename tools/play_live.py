#!/usr/bin/env python3
"""Steer a running `tov` from outside: hold buttons, walk, read the player's position, take screenshots.

The game is started with
  TOV_INPUT_FILE=/tmp/tov-input.txt TOV_SCREENSHOT=<dir>/f%u.ppm TOV_SCREENSHOT_REQUEST=/tmp/tov-shot
and this tool writes the buttons into the input file, reads the guest memory of the process (tools/guest_mem.py's
address of the player, x360-jp field maps) and asks for screenshots.

  play_live.py pos                          print the player's world position (x, y, z)
  play_live.py hold "lup a" 2.5             hold buttons for 2.5 s, release
  play_live.py tap a                        press a button for 0.25 s, then wait 1.6 s
  play_live.py mash 30                      tap A every second for 30 s (closes balloons, advances events)
  play_live.py walk "lright lup" 30         hold a direction for up to 30 s; closes balloons when the character stands still
                                            and tries other directions when it is stuck; stops on a map change (position jump)
  play_live.py goto X Z                     walk to a world position (learns which stick direction goes where)
  play_live.py seek SECONDS [X Z RADIUS]    random walk until the green action hint appears (stays within RADIUS of X,Z)
  play_live.py hint BUTTONS COUNT SECONDS   hold a direction COUNT times for SECONDS each until the action hint shows (prints HINT or no hint)
  play_live.py wait-field SECONDS           wait until the player position is readable (the first free roaming has started)
  play_live.py shot out.png [--crop X0,Y0,X1,Y1]   screenshot (640x360, or a crop at full size)

Options before the command: --input FILE, --request FILE, --shots DIR (the directory TOV_SCREENSHOT writes to), --pid N.
A state reached with this tool is reached by script, not by a player: say so in reports.
"""
import argparse
import re
import struct
import subprocess
import sys
import time
from pathlib import Path

PLAYER_POS = 0x1030F420  # x360-jp field: three big-endian floats; see docs/runtime.md


class Game:
    def __init__(self, args):
        if args.pid:
            self.pid = args.pid
        else:
            pids = subprocess.run(["pgrep", "-x", "tov"], capture_output=True, text=True).stdout.split()
            if len(pids) != 1:
                sys.exit(f"{len(pids)} tov processes running: pass --pid (several games would also share one input file)")
            self.pid = int(pids[0])
        self.input = Path(args.input)
        self.request = Path(args.request)
        self.shots = Path(args.shots) if args.shots else None
        base = None
        for line in open(f"/proc/{self.pid}/maps"):
            m = re.match(r"([0-9a-f]+)-([0-9a-f]+) ", line)
            if m and int(m.group(2), 16) - int(m.group(1), 16) == 0xA0000000:
                base = int(m.group(1), 16)
        if base is None:
            sys.exit("guest memory mapping not found")
        self.base = base
        self.mem = open(f"/proc/{self.pid}/mem", "rb", buffering=0)

    def pos(self):
        self.mem.seek(self.base + PLAYER_POS)
        return struct.unpack(">3f", self.mem.read(12))

    def press(self, buttons):
        self.input.write_text(buttons)

    def hold(self, buttons, seconds):
        self.press(buttons)
        time.sleep(seconds)
        self.press("")

    def tap(self, button="a", wait=1.6):
        self.hold(button, 0.25)
        time.sleep(wait)

    def mash(self, seconds):
        end = time.time() + seconds
        while time.time() < end:
            self.hold("a", 0.2)
            time.sleep(0.9)

    def walk(self, main, seconds):
        alts = ["", " lleft", " lright", " lleft ldown", " lright ldown"]
        last = self.pos()
        t0 = time.time()
        still = k = 0
        while time.time() - t0 < seconds:
            if still >= 4 and still % 8 == 4:  # frozen: a balloon is probably open
                self.hold("a", 0.2)
                time.sleep(1.2)
            self.press(main + (alts[k % len(alts)] if still >= 10 else ""))
            time.sleep(0.5)
            p = self.pos()
            if abs(p[0] - last[0]) + abs(p[2] - last[2]) < 5:
                still += 1
            else:
                still = k = 0
            if still >= 10 and still % 6 == 0:
                k += 1
            if abs(p[1] - last[1]) > 3000:
                print("map change", [round(v) for v in last], "->", [round(v) for v in p])
                break
            last = p
        self.press("")
        return last

    def goto(self, tx, tz, tol=350.0, seconds=60.0):
        """Walk to a world position. The stick directions are relative to the camera, which changes with the area, so the
        displacement of each direction is measured (a short probe) and refreshed while walking."""
        dirs = ["lup", "ldown", "lleft", "lright", "lup lleft", "lup lright", "ldown lleft", "ldown lright"]
        vec = {}

        def step(d, sec):
            a = self.pos()
            self.hold(d, sec)
            time.sleep(0.15)
            b = self.pos()
            vec[d] = (b[0] - a[0], b[2] - a[2])
            return b

        def dist(p):
            return ((p[0] - tx) ** 2 + (p[2] - tz) ** 2) ** 0.5

        t0 = time.time()
        p = self.pos()
        while dist(p) > tol and time.time() - t0 < seconds:
            if not vec:
                for d in dirs:
                    p = step(d, 0.3)
            want = (tx - p[0], tz - p[2])
            best = max(vec, key=lambda d: (vec[d][0] * want[0] + vec[d][1] * want[1]) / ((vec[d][0] ** 2 + vec[d][1] ** 2) ** 0.5 + 1e-6))
            before = dist(p)
            p = step(best, min(1.2, dist(p) / 3000 + 0.3))
            if dist(p) > before - 30:  # no progress: the camera moved or a wall; measure again
                vec.clear()
                self.hold("a", 0.2)
                time.sleep(0.8)
        return p

    def prompt_visible(self):
        """True when the green action hint (A: Talk / Enter / Examine) is on screen: it sits at the bottom right."""
        import tempfile
        from PIL import Image
        with tempfile.TemporaryDirectory() as d:
            out = Path(d) / "s.png"
            self.shot(str(out), crop=(940, 600, 1280, 680))
            im = Image.open(out).convert("RGB")
        px = im.get_flattened_data() if hasattr(im, 'get_flattened_data') else im.getdata()
        pill = sum(1 for r, g, b in px if 88 <= r <= 125 and 118 <= g <= 150 and 40 <= b <= 75)  # the olive pill of the hint
        return pill > 1500

    def hint(self, buttons, count, seconds):
        """Hold `buttons` up to `count` times for `seconds` each, stopping as soon as the action hint is on screen."""
        for _ in range(count):
            self.hold(buttons, seconds)
            time.sleep(0.2)
            if self.prompt_visible():
                return True
        return False

    def wait_field(self, seconds):
        """The player's position words stay zero until the first field map is loaded."""
        end = time.time() + seconds
        while time.time() < end:
            if any(abs(v) > 1 for v in self.pos()):
                return True
            time.sleep(2)
        return False

    def seek(self, seconds, around=None, radius=6000.0):
        """Random walk (optionally within `radius` of a point) until an action hint shows up; presses A on it."""
        import random
        dirs = ["lup", "ldown", "lleft", "lright", "lup lleft", "lup lright", "ldown lleft", "ldown lright"]
        t0 = time.time()
        while time.time() - t0 < seconds:
            p = self.pos()
            if around and ((p[0] - around[0]) ** 2 + (p[2] - around[1]) ** 2) ** 0.5 > radius:
                self.goto(around[0], around[1], tol=radius / 2, seconds=20)
            self.hold(random.choice(dirs), random.choice([0.5, 1.0, 1.5]))
            time.sleep(0.3)
            if self.prompt_visible():
                return self.pos()
        return None

    def shot(self, out, crop=None):
        from PIL import Image
        before = set(self.shots.glob("f*.ppm"))
        self.request.touch()
        for _ in range(40):
            time.sleep(0.25)
            new = set(self.shots.glob("f*.ppm")) - before
            if new:
                time.sleep(1.0)  # let the writer finish
                f = max(new, key=lambda p: p.stat().st_mtime)
                im = Image.open(f).convert("RGB")
                if crop:
                    im = im.crop(crop)
                else:
                    im = im.resize((640, 360))
                im.save(out)
                return f
        sys.exit("no screenshot written: the game does not present frames (frozen?)")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--input", default="/tmp/tov-input.txt")
    ap.add_argument("--request", default="/tmp/tov-shot")
    ap.add_argument("--shots")
    ap.add_argument("--pid", type=int)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("pos")
    p = sub.add_parser("hold"); p.add_argument("buttons"); p.add_argument("seconds", type=float)
    p = sub.add_parser("tap"); p.add_argument("button", nargs="?", default="a")
    p = sub.add_parser("mash"); p.add_argument("seconds", type=float)
    p = sub.add_parser("walk"); p.add_argument("buttons"); p.add_argument("seconds", type=float)
    p = sub.add_parser("goto"); p.add_argument("x", type=float); p.add_argument("z", type=float); p.add_argument("--tol", type=float, default=350.0)
    p = sub.add_parser("seek"); p.add_argument("seconds", type=float); p.add_argument("area", type=float, nargs="*")
    p = sub.add_parser("hint"); p.add_argument("buttons"); p.add_argument("count", type=int); p.add_argument("seconds", type=float)
    p = sub.add_parser("wait-field"); p.add_argument("seconds", type=float)
    p = sub.add_parser("shot"); p.add_argument("out"); p.add_argument("--crop")
    a = ap.parse_args()
    g = Game(a)
    if a.cmd == "pos":
        print([round(v) for v in g.pos()])
    elif a.cmd == "hold":
        g.hold(a.buttons, a.seconds); print([round(v) for v in g.pos()])
    elif a.cmd == "tap":
        g.tap(a.button)
    elif a.cmd == "mash":
        g.mash(a.seconds)
    elif a.cmd == "walk":
        print("end", [round(v) for v in g.walk(a.buttons, a.seconds)])
    elif a.cmd == "goto":
        print("end", [round(v) for v in g.goto(a.x, a.z, tol=a.tol)])
    elif a.cmd == "hint":
        print("HINT" if g.hint(a.buttons, a.count, a.seconds) else "no hint", [round(v) for v in g.pos()])
    elif a.cmd == "wait-field":
        ok = g.wait_field(a.seconds)
        print("field" if ok else "timeout")
        sys.exit(0 if ok else 1)
    elif a.cmd == "seek":
        r = g.seek(a.seconds, tuple(a.area[:2]) if a.area else None, a.area[2] if len(a.area) > 2 else 6000.0)
        print("hint at", [round(v) for v in r] if r else None)
    elif a.cmd == "shot":
        if not g.shots:
            sys.exit("--shots DIR is required")
        crop = tuple(int(v) for v in a.crop.split(",")) if a.crop else None
        print(g.shot(a.out, crop))


if __name__ == "__main__":
    main()
