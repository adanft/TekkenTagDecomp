#!/usr/bin/env python3
"""The screen shapes checked over the whole game (docs/port/video.md "Widescreen"): the same scripted tours played at
4:3, 16:9 and 21:9, every picture compared.

The wider camera only scales the picture horizontally around its middle, and the 2D comes back to its shape squeezed
the same way, so the middle of a 16:9 or 21:9 picture, stretched back by 1 / s (s = 640 * 9 / (448 * 16 or 21)), must be
the 4:3 picture: 2D and 3D alike. Each tour (from boot through the main menu into one mode, then pressing on: the
selects, the fights with random attacks and tags, a pause, the results) runs headless in a hidden GL window at each
aspect with TTT_DUMP; every picture is compared with the wide one's middle stretched back at 80 x 56 (blocks of 8 x 8 GS
pixels): the blocks differing by more than 40 (of 255) are counted, with the brightness of the wide picture's sides.
Resampling (text and edges squeezed by a fraction of a pixel) stays under a few blocks; something missing, cut or out
of place is many. Pictures above --limit blocks are listed and kept: what does not keep its shape there. --video
writes each tour's pictures as videos at the shape a full screen shows them (1440 x 1080, 1920 x 1080, 2520 x 1080).

    python3 port/tools/aspect_audit.py [--tours arcade,vs,...] [--frames 3000] [--every 15] [--video] [--out DIR]
"""

import argparse
import os
import random
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
EXE = ROOT / "build/port/ttt"
IDLE = "80808080"
UP, DOWN, LEFT, RIGHT, START, SELECT = 0x1000, 0x4000, 0x8000, 0x2000, 0x0800, 0x0100
SQUARE, TRIANGLE, CROSS, CIRCLE, L1, R1 = 0x0080, 0x0010, 0x0040, 0x0020, 0x0004, 0x0008
ASPECTS = {"4:3": None, "16:9": 16, "21:9": 21}
SIZE = {"4:3": (1440, 1080), "16:9": (1920, 1080), "21:9": (2520, 1080)}
MENU = 200      # the first press on the main menu (vs.py)
RES = 2         # the internal resolution of the runs (2D squeezed at 1x loses its pixels' edges, not its places)
MOVE = 12       # VBlanks between menu presses
# The main menu with every mode unlocked (TTT_CHEAT_UNLOCK=1): DOWN presses from ARCADE. A tour's name is the entry it
# starts from; the presses after it wander (a tour may end in another mode: "vs" in the game options, "theater" in
# fights on the temple stage), which is fine: the tours together cover the menus, the selects, fights and the rest.
TOURS = {"arcade": 0, "vs": 1, "team": 2, "time": 3, "survival": 4, "practice": 5, "bowl": 6, "theater": 7,
         "gallery": 8, "options": 9, "intro": -1}


def tour_input(downs, frames, seed):
    """Both pads: the menu to the mode, then pressing on (Start / a face button, now and then a direction) through the
    selects and results, random attacks and tags in between, one pause (Start, then Start again)."""
    rng = random.Random(seed)
    ev = {}

    def press(v, pad, b, held=4):
        for k in (0, 1):
            ev.setdefault(v, [None, None])
            ev.setdefault(v + held, [None, None])
        ev[v][pad] = b
        ev[v + held][pad] = 0

    if downs < 0:  # the intro: no input (the movies play)
        return "ttt-input 1 pads 2\n0 0000 " + IDLE + " 0000 " + IDLE + "\n"
    t = MENU
    for _ in range(downs):
        press(t, 0, DOWN)
        t += MOVE
    press(t + MOVE, 0, START)
    t += 60
    confirm_until = t + 900  # the selects: confirming only, both pads (the defaults are taken)
    while t < confirm_until:
        press(t, 0, rng.choice((START, SQUARE)))
        press(t + 6, 1, rng.choice((START, SQUARE)))
        t += 40
    pause_at = max(t + 300, frames * 2 // 3)
    paused = False
    while t < frames - 20:
        r = rng.random()
        pad = 0 if rng.random() < 0.7 else 1
        if not paused and t >= pause_at:
            press(t, 0, START, 6)
            press(t + 120, 0, START, 6)
            paused = True
            t += 160
            continue
        if r < 0.25:
            b = rng.choice((START, CROSS, CIRCLE, SQUARE))
        elif r < 0.35:
            b = rng.choice((LEFT, RIGHT, UP, DOWN))
        elif r < 0.42:
            b = rng.choice((L1, R1))
        else:
            b = rng.choice((SQUARE, TRIANGLE, CROSS, CIRCLE)) | rng.choice((0, 0, RIGHT, LEFT, DOWN))
        press(t, pad, b, rng.randint(3, 10))
        t += rng.randint(8, 30)
    lines = ["ttt-input 1 pads 2", "# port/tools/aspect_audit.py"]
    state = [0, 0]
    for v in sorted(ev):
        for k in (0, 1):
            if ev[v][k] is not None:
                state[k] = ev[v][k]
        lines.append(f"{v} {state[0]:04x} {IDLE} {state[1]:04x} {IDLE}")
    return "\n".join(lines) + "\n"


def png_rgb(path):
    """A picture as (w, h, 8-bit RGB bytes), through ImageMagick (fast)."""
    w, h = struct.unpack(">II", path.read_bytes()[16:24])
    raw = subprocess.run(["magick", str(path), "-depth", "8", "rgb:-"], capture_output=True, check=True).stdout
    return w, h, raw


def small(path, crop=None):
    """A picture reduced to 80 x 56 (blocks of 8 x 8 GS pixels: what the eye sees, not each pixel's edge), optionally
    its middle `crop` (width, x, in its pixels) stretched back to the full width first; 8-bit RGB bytes."""
    w, h = struct.unpack(">II", path.read_bytes()[16:24])
    cmd = ["magick", str(path)]
    if crop is not None:
        cmd += ["-crop", f"{crop[0]}x{h}+{crop[1]}+0", "+repage", "-resize", f"{w}x{h}!"]
    cmd += ["-resize", "80x56!", "-depth", "8", "rgb:-"]
    return subprocess.run(cmd, capture_output=True, check=True).stdout


def compare(four, wide, num):
    """(blocks of the 4:3 picture and the wide picture's middle stretched back differing by more than 40, at 80 x 56; mean
    brightness of the wide picture's sides)."""
    s = 640 * 9 / (448 * num)
    W, H = struct.unpack(">II", wide.read_bytes()[16:24])
    cw = int(round(W * s))
    x0 = (W - cw) // 2
    a = small(four)
    b = small(wide, (cw, x0))
    diff = sum(1 for i in range(0, len(a), 3) if abs(a[i] - b[i]) + abs(a[i + 1] - b[i + 1]) + abs(a[i + 2] - b[i + 2]) > 120)
    _, _, raw = png_rgb(wide)
    side = sn = 0
    for y in range(0, H, 4 * W // 640):
        for x in list(range(0, x0 - 1, 2)) + list(range(W - x0 + 1, W, 2)):
            j = (y * W + x) * 3
            side += raw[j] + raw[j + 1] + raw[j + 2]
            sn += 3
    return diff, (side / sn if sn else 0.0)


def run(name, aspect, inp, frames, every, out):
    d = out / name / aspect.replace(":", "_")
    d.mkdir(parents=True, exist_ok=True)
    for old in d.glob("frame_*.png"):
        old.unlink()
    e = {k: v for k, v in os.environ.items() if not k.startswith("TTT_")}
    e.update(TTT_WINDOW="1", TTT_WINDOW_HIDDEN="1", TTT_HEADLESS="1", TTT_FRAMES=str(frames), TTT_SEED="1",
             TTT_MOVIES="1" if name == "intro" else "0", TTT_ASPECT=aspect, TTT_GUARD="0", TTT_CHEAT_UNLOCK="1", TTT_INPUT_PLAY=str(inp),
             TTT_CONFIG=str(out / "settings.ini"), TTT_SAVES=str(out / "saves"), TTT_DUMP=str(d),
             TTT_DUMP_EVERY=str(every), TTT_RESOLUTION=str(RES), TTT_DUMP_FROM=str(0 if name == "intro" else MENU), TTT_AUDIO="0")
    r = subprocess.run([str(EXE)], env=e, capture_output=True, text=True, timeout=1800)
    modes = [l for l in r.stdout.splitlines() if l.startswith("ttt: modes:")]
    return d, (modes[-1] if modes else "?"), r.returncode


def video(d, aspect, path, fps=15):
    w, h = SIZE[aspect]
    subprocess.run(["ffmpeg", "-y", "-loglevel", "error", "-framerate", str(fps), "-pattern_type", "glob", "-i",
                    str(d / "frame_*.png"), "-vf", f"scale={w}:{h}:flags=lanczos", "-c:v", "libx264", "-pix_fmt",
                    "yuv420p", "-crf", "20", str(path)], check=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--tours", default="arcade,vs", help="comma-separated: " + ", ".join(TOURS))
    ap.add_argument("--frames", type=int, default=3000)
    ap.add_argument("--every", type=int, default=15)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--limit", type=int, default=12, help="differing blocks (of 4480) above which a picture is listed")
    ap.add_argument("--video", action="store_true")
    ap.add_argument("--out", type=Path, default=ROOT / "build/aspect-audit")
    args = ap.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    bad_total = 0
    for name in args.tours.split(","):
        inp = args.out / f"{name}.txt"
        inp.write_text(tour_input(TOURS[name], args.frames, args.seed))
        dirs = {}
        for aspect in ASPECTS:
            dirs[aspect], modes, rc = run(name, aspect, inp, args.frames, args.every, args.out)
            print(f"{name} {aspect}: exit {rc}, {modes}", flush=True)
            if args.video:
                video(dirs[aspect], aspect, args.out / f"{name}-{aspect.replace(':', '_')}.mp4")
        frames = sorted(p.name for p in dirs["4:3"].glob("frame_*.png"))
        for aspect, num in ASPECTS.items():
            if num is None:
                continue
            rows = []
            for f in frames:
                if (dirs[aspect] / f).exists():
                    diff, side = compare(dirs["4:3"] / f, dirs[aspect] / f, num)
                    rows.append((f, diff, side))
            bad = [r for r in rows if r[1] > args.limit]
            bad_total += len(bad)
            print(f"  {name} {aspect}: {len(rows)} pictures, {len(bad)} above {args.limit} differing blocks", flush=True)
            for f, diff, side in sorted(bad, key=lambda r: -r[1])[:12]:
                print(f"    {f}: {diff} blocks, sides {side:.0f}", flush=True)
            (args.out / f"{name}-{aspect.replace(':', '_')}.tsv").write_text(
                "".join(f"{f}\t{d}\t{s:.1f}\n" for f, d, s in rows))
            keep = {f for f, _, _ in bad}
            for f, _, _ in rows:
                if f not in keep:
                    (dirs[aspect] / f).unlink()
        flagged = {p.name for a in ASPECTS if a != "4:3" for p in dirs[a].glob("frame_*.png")}
        for p in dirs["4:3"].glob("frame_*.png"):
            if p.name not in flagged:
                p.unlink()
    print(f"aspect_audit: {bad_total} pictures above {args.limit}", flush=True)
    sys.exit(0 if bad_total == 0 else 1)


if __name__ == "__main__":
    main()
