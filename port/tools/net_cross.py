#!/usr/bin/env python3
"""A Linux / Windows netplay session played by itself (docs/port/netplay.md): this machine's game against the game on a
Windows machine reached by SSH, through a matchmaking server here, both sides playing a generated recording.

Each run makes one input file for both pads: the menus to a VS fight (MENU_TO_VS, recorded in a quick-match session),
then random fighting on both pads from --seed (directions held, the four attack buttons, now and then the tag
button; never Start or Select), on through the round and match ends, the results and the next character select. Both
games quick-match on the server, play their own pad's column (TTT_INPUT_PLAY), run --frames VBlanks headless and as
fast as they can (TTT_NET_DRAW=0, TTT_NET_PACE_FROM=0) and report. The run passes when both exit 0, both made
fingerprint checks with no desync, and both end with the same state hash.

    python3 port/tools/net_cross.py --windows player@192.0.2.20 --windows-dir 'C:\\Users\\me\\TTT' [--push]
        [--frames 12000] [--seed 1] [--runs 1] [--sim delay:40,jitter:10,loss:2] [--rollback 6] [--window]

The Windows folder holds a working portable game (ttt.exe, SDL3.dll, portable.txt, settings.ini with game.disc, the
data file made by a first start). --push copies build/port-win64/ttt.exe there first (both programs must come from the
same tree: the session's terms compare the version). The Windows game runs as a scheduled task (net-cross), so an SSH
drop does not stop it; --window shows both games' windows (the Windows one on the logged-on desktop).
Logs, the input file and both sides' recordings (TTT_INPUT_RECORD, replayable offline) go to --out.
"""

import argparse
import os
import random
import re
import socket
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
IDLE = "80808080"
SQUARE, TRIANGLE, CROSS, CIRCLE = 0x0080, 0x0010, 0x0040, 0x0020
L1, R1 = 0x0004, 0x0008
UP, RIGHT, DOWN, LEFT = 0x1000, 0x2000, 0x4000, 0x8000

# A quick-match session from boot to the first VS fight (main menu, VS mode, both character selects): the menu part of
# a recorded session (vblank, pad 1 buttons, pad 2 buttons). The fight starts by VBlank 1600.
MENU_TO_VS = (
    (307, 0, 0x4000), (317, 0, 0), (476, 0, 0x0004), (483, 0, 0), (560, 0, 0x2000), (569, 0, 0), (601, 0, 0x2000),
    (610, 0, 0), (646, 0, 0x0080), (655, 0, 0), (681, 0, 0x8000), (691, 0, 0), (711, 0, 0x0080), (719, 0, 0),
    (865, 0x8000, 0), (870, 0, 0), (897, 0x0080, 0), (905, 0, 0), (917, 0x8000, 0), (927, 0, 0), (934, 0x8000, 0),
    (942, 0, 0), (965, 0x1000, 0), (974, 0, 0), (978, 0x8000, 0), (986, 0, 0), (988, 0x0080, 0), (997, 0, 0),
    (1021, 0x0080, 0), (1028, 0, 0), (1049, 0x0080, 0), (1057, 0, 0), (1126, 0, 0x0080), (1134, 0, 0),
    (1386, 0x0080, 0), (1392, 0, 0), (1408, 0x0080, 0), (1416, 0, 0), (1423, 0, 0x0080), (1434, 0, 0),
    (1446, 0x0080, 0), (1453, 0x0080, 0x0080), (1454, 0, 0x0080), (1462, 0, 0),
)
FIGHT_FROM = 1500
DIRECTIONS = (0, 0, RIGHT, RIGHT, LEFT, UP, DOWN, DOWN | RIGHT, DOWN | LEFT, UP | RIGHT)
ATTACKS = (SQUARE, TRIANGLE, CROSS, CIRCLE, SQUARE | TRIANGLE, CROSS | CIRCLE, SQUARE | CROSS, TRIANGLE | CIRCLE)


def pad_presses(rng, start, end):
    """One pad's random fighting: (vblank, buttons) changes from start to end."""
    out, v = [], start
    while v < end:
        b = rng.choice(DIRECTIONS)
        r = rng.random()
        if r < 0.55:
            b |= rng.choice(ATTACKS)
        elif r < 0.60:
            b |= rng.choice((L1, R1))
        out.append((v, b))
        v += rng.randint(2, 18)
        if rng.random() < 0.35:
            out.append((v, 0))
            v += rng.randint(1, 12)
    out.append((end, 0))
    return out


def make_input(seed, frames):
    """The recording both games play: the menus, then random fighting on both pads."""
    events = {0: [0, 0]}
    for v, a, b in MENU_TO_VS:
        events[v] = [a, b]
    pads = [pad_presses(random.Random(seed * 2 + k), FIGHT_FROM + k * 3, frames) for k in (0, 1)]
    state = [0, 0]
    changes = sorted({v for p in pads for v, _ in p})
    cursor = [0, 0]
    for v in changes:
        for k in (0, 1):
            while cursor[k] < len(pads[k]) and pads[k][cursor[k]][0] <= v:
                state[k] = pads[k][cursor[k]][1]
                cursor[k] += 1
        events[v] = list(state)
    lines = ["ttt-input 1 pads 2", "# vblank buttons0 analog0 buttons1 analog1 (port/tools/net_cross.py)"]
    for v in sorted(events):
        a, b = events[v]
        lines.append(f"{v} {a:04x} {IDLE} {b:04x} {IDLE}")
    return "\n".join(lines) + "\n"


def ssh(target, command, check=True, timeout=60):
    r = subprocess.run(["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", target, command],
                       capture_output=True, text=True, timeout=timeout)
    if check and r.returncode != 0:
        raise SystemExit(f"net_cross: ssh {target} {command!r} failed ({r.returncode}): {r.stdout}{r.stderr}")
    return r.stdout


def scp(src, dst):
    subprocess.run(["scp", "-q", "-o", "BatchMode=yes", src, dst], check=True, timeout=600)


def local_address(peer_host):
    """This machine's address on the way to the Windows machine (the server's address both games use)."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect((socket.gethostbyname(peer_host), 9))
        return s.getsockname()[0]
    finally:
        s.close()


def start_server(port, out):
    """The matchmaking server on port (every interface), or None when one already listens there (it is used)."""
    exe = ROOT / "build/server/ttt-server"
    if not exe.exists():
        raise SystemExit("net_cross: build/server/ttt-server not built (port/tools/build_server.py)")
    log = open(out / "server.log", "w")
    p = subprocess.Popen([str(exe), "--listen", f"0.0.0.0:{port}", "--verbose"], stdout=log, stderr=subprocess.STDOUT)
    time.sleep(0.5)
    if p.poll() is not None:
        print(f"net_cross: a server already listens on port {port}: using it", flush=True)
        return None
    return p


def parse(log):
    """The facts of one side's report."""
    f = {}
    m = re.search(r"ttt: net: (\d+) checks .*?, (\d+) desyncs", log)
    f["checks"], f["desyncs"] = (int(m.group(1)), int(m.group(2))) if m else (0, None)
    m = re.search(r"ttt: state: .* hash (0x[0-9a-f]+)", log)
    f["hash"] = m.group(1) if m else None
    m = re.search(r"ttt: net: rollbacks (\d+)", log)
    f["rollbacks"] = int(m.group(1)) if m else None
    m = re.search(r"ttt: net: paired with (\S+)", log)
    f["peer"] = m.group(1) if m else None
    m = re.search(r"ttt: net: path: (.*)", log)
    f["path"] = m.group(1).strip() if m else None
    m = re.findall(r"ttt: modes: (.*)", log)
    f["modes"] = m[-1].strip() if m else None
    f["desync_lines"] = re.findall(r"ttt: net: desync .*", log)
    f["errors"] = [l for l in log.splitlines() if re.search(r"ttt: net: (stopped|refused|cannot|error)", l)]
    return f


# The scheduled task that runs the Windows side in the logged-on session: schtasks' tasks do not start on battery (they
# stay "Queued"), these do.
TASK_PS1 = """param([string]$Script, [switch]$Visible)
$arg = "-NoProfile -ExecutionPolicy Bypass " + $(if ($Visible) { "" } else { "-WindowStyle Hidden " }) + "-File `"$Script`""
$a = New-ScheduledTaskAction -Execute "powershell.exe" -Argument $arg
$s = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit (New-TimeSpan -Hours 2) -MultipleInstances IgnoreNew
$p = New-ScheduledTaskPrincipal -UserId $env:USERNAME -LogonType Interactive
Register-ScheduledTask -TaskName net-cross -Action $a -Settings $s -Principal $p -Force | Out-Null
Start-ScheduledTask -TaskName net-cross
""".replace("\n", "\r\n")


def windows_script(args, server, wdir):
    env = {"TTT_NET_SERVER": server, "TTT_NET_QUICK": "1", "TTT_NET_NAME": "Windows", "TTT_FRAMES": str(args.frames),
           "TTT_NET_WAIT": "180", "TTT_NET_TIMEOUT": "20", "TTT_INPUT_PLAY": f"{wdir}\\net-cross-input.txt",
           "TTT_INPUT_RECORD": f"{wdir}\\net-cross-rec.txt", "TTT_NET_ROLLBACK": str(args.rollback)}
    if not args.window:
        env.update(TTT_NET_DRAW="0", TTT_NET_PACE_FROM="0")
    else:
        env["TTT_WINDOW"] = "1"
    if args.sim:
        env["TTT_NET_SIM"] = args.sim
    lines = [f'$r = "{wdir}"', "Set-Location $r",
             'Get-ChildItem Env:TTT_* | ForEach-Object { Remove-Item "Env:$($_.Name)" }',
             'Remove-Item "$r\\net-cross-done.txt", "$r\\net-cross.log", "$r\\net-cross-rec.txt" -ErrorAction SilentlyContinue']
    lines += [f'$env:{k} = "{v}"' for k, v in env.items()]
    lines += ['cmd /c "ttt.exe > net-cross.log 2>&1"', '"$LASTEXITCODE" | Set-Content -Encoding ascii "$r\\net-cross-done.txt"']
    return "\r\n".join(lines) + "\r\n"


def one_run(args, server, out, n):
    seed = args.seed + n
    run = out / f"run{n + 1}-seed{seed}"
    run.mkdir(parents=True, exist_ok=True)
    inp = run / "input.txt"
    inp.write_text(make_input(seed, args.frames))
    wdir = args.windows_dir.rstrip("\\")
    wdst = f"{args.windows}:{wdir.replace(chr(92), '/')}/"
    (run / "net-cross.ps1").write_text(windows_script(args, server, wdir))
    scp(str(inp), wdst + "net-cross-input.txt")
    scp(str(run / "net-cross.ps1"), wdst + "net-cross.ps1")
    (run / "net-cross-task.ps1").write_text(TASK_PS1)
    scp(str(run / "net-cross-task.ps1"), wdst + "net-cross-task.ps1")
    ssh(args.windows, "taskkill /f /im ttt.exe", check=False)
    ssh(args.windows, f"powershell -NoProfile -ExecutionPolicy Bypass -File {wdir}\\net-cross-task.ps1 "
                      f"-Script {wdir}\\net-cross.ps1" + (" -Visible" if args.window else ""))
    time.sleep(3)  # the Windows game queues first: it hosts (pad 1), this side joins (pad 2)

    env = {k: v for k, v in os.environ.items() if not k.startswith("TTT_")}
    env.update(TTT_NET_SERVER=server, TTT_NET_QUICK="1", TTT_NET_NAME="Linux", TTT_FRAMES=str(args.frames),
               TTT_NET_WAIT="180", TTT_NET_TIMEOUT="20", TTT_INPUT_PLAY=str(inp),
               TTT_INPUT_RECORD=str(run / "rec-linux.txt"), TTT_NET_ROLLBACK=str(args.rollback))
    if not args.window:
        env.update(TTT_NET_DRAW="0", TTT_NET_PACE_FROM="0")
    else:
        env["TTT_WINDOW"] = "1"
    if args.sim:
        env["TTT_NET_SIM"] = args.sim
    t0 = time.time()
    with open(run / "linux.log", "w") as log:
        rc = subprocess.run([str(ROOT / "build/port/ttt")], env=env, stdout=log, stderr=subprocess.STDOUT,
                            timeout=args.timeout).returncode
    # the Windows side ends with this one (both wait for the other's last inputs); give it time to write its files
    wrc = None
    for _ in range(int(args.timeout / 5)):
        r = subprocess.run(["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", args.windows,
                            f"type {wdir}\\net-cross-done.txt"], capture_output=True, text=True, timeout=30)
        if r.returncode == 0 and r.stdout.strip():
            wrc = int(r.stdout.strip())
            break
        time.sleep(5)
    secs = time.time() - t0
    for name, local in (("net-cross.log", "windows.log"), ("net-cross-rec.txt", "rec-windows.txt")):
        try:
            scp(wdst + name, str(run / local))
        except subprocess.CalledProcessError:
            pass
    lin = parse((run / "linux.log").read_text(errors="replace"))
    win = parse((run / "windows.log").read_text(errors="replace")) if (run / "windows.log").exists() else parse("")
    ok = (rc == 0 and wrc == 0 and lin["checks"] > 0 and win["checks"] > 0 and lin["desyncs"] == 0
          and win["desyncs"] == 0 and lin["hash"] is not None and lin["hash"] == win["hash"])
    print(f"run {n + 1} (seed {seed}, {args.frames} VBlanks, {secs:.0f} s): {'OK' if ok else 'FAILED'}", flush=True)
    print(f"  exit       Linux {rc}, Windows {wrc}", flush=True)
    print(f"  checks     Linux {lin['checks']} ({lin['desyncs']} desyncs), Windows {win['checks']} "
          f"({win['desyncs']} desyncs); path {lin['path']}", flush=True)
    print(f"  rollbacks  Linux {lin['rollbacks']}, Windows {win['rollbacks']}", flush=True)
    print(f"  state      Linux {lin['hash']}, Windows {win['hash']}", flush=True)
    print(f"  modes      {lin['modes']}", flush=True)
    for line in lin["desync_lines"][:2] + lin["errors"][:3] + win["errors"][:3]:
        print(f"  {line}", flush=True)
    print(f"  logs       {run}", flush=True)
    return ok


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--windows", required=True, help="the Windows machine's SSH target (user@host)")
    ap.add_argument("--windows-dir", required=True, help="the game's folder there (C:\\...)")
    ap.add_argument("--push", action="store_true", help="copy build/port-win64/ttt.exe there first")
    ap.add_argument("--frames", type=int, default=12000, help="VBlanks per session (default 12000, about 3:20 of play)")
    ap.add_argument("--seed", type=int, default=1, help="the random fighting's seed (run n uses seed + n - 1)")
    ap.add_argument("--runs", type=int, default=1)
    ap.add_argument("--sim", help="TTT_NET_SIM on both sides, e.g. delay:40,jitter:10,loss:2")
    ap.add_argument("--rollback", type=int, default=6, help="TTT_NET_ROLLBACK on both sides (0: lockstep)")
    ap.add_argument("--window", action="store_true", help="show both games, paced in real time")
    ap.add_argument("--port", type=int, default=7100, help="the matchmaking server's port here")
    ap.add_argument("--timeout", type=int, default=1800, help="seconds a run may take")
    ap.add_argument("--out", type=Path, default=ROOT / "build/net-cross")
    args = ap.parse_args()

    if not (ROOT / "build/port/ttt").exists():
        raise SystemExit("net_cross: build/port/ttt not built (port/tools/build.py)")
    out = args.out / time.strftime("%Y%m%d-%H%M%S")
    out.mkdir(parents=True, exist_ok=True)
    host = args.windows.split("@")[-1]
    server = f"{local_address(host)}:{args.port}"
    if args.push:
        exe = ROOT / "build/port-win64/ttt.exe"
        if not exe.exists():
            raise SystemExit("net_cross: build/port-win64/ttt.exe not built (TTT_CC=win64 port/tools/build.py)")
        ssh(args.windows, "taskkill /f /im ttt.exe", check=False)
        scp(str(exe), f"{args.windows}:{args.windows_dir.rstrip(chr(92)).replace(chr(92), '/')}/ttt.exe")
    print(f"net_cross: server {server}, Windows {args.windows} ({args.windows_dir}), logs {out}", flush=True)
    srv = start_server(args.port, out)
    try:
        results = [one_run(args, server, out, n) for n in range(args.runs)]
    finally:
        if srv is not None:
            srv.terminate()
        ssh(args.windows, "schtasks /delete /tn net-cross /f", check=False)
    print(f"net_cross: {sum(results)} of {len(results)} runs OK", flush=True)
    sys.exit(0 if all(results) else 1)


if __name__ == "__main__":
    main()
