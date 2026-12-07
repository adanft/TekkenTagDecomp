#!/usr/bin/env python3
"""Linux / Windows netplay played by itself (docs/port/netplay.md): this machine's game against the game on a Windows
machine reached by SSH, through a matchmaking server here, both sides playing a generated recording.

Each session plays one input file for both pads: the menus to a VS fight (MENU_TO_VS, recorded in a quick-match
session), then random fighting on both pads from --seed (directions held, the four attack buttons, now and then the tag
button; never Start or Select), on through the round and match ends, the results and the next character select. Both
games play their own pad's column (TTT_INPUT_PLAY), run --frames VBlanks headless and as fast as they can
(TTT_NET_DRAW=0, TTT_NET_PACE_FROM=0) and report. A session passes when both exit 0, both made fingerprint checks with
no desync, and both end with the same state hash (and what the mode checks besides).

--mode picks what is tried (several: comma-separated; `all` is every one):
  quick           quick match on the server (hole punching: a direct path)
  relay           quick match with hole punching off on both sides (TTT_NET_PUNCH=0): every packet through the server
  room-linux      Linux creates a room, Windows joins with its code; chat both ways (UTF-8 kept)
  room-windows    Windows creates the room, Linux joins
  direct-linux    no server: Linux hosts (TTT_NET_HOST), Windows joins its address (TTT_NET_JOIN)
  direct-windows  Windows hosts, Linux joins
  refused         Windows asks for Linux's room as another build (TTT_NET_TEST_BUILD): refused (exit 4), the room
                  waits out TTT_NET_WAIT (exit 3)
  desync          Windows flips a bit of its state (TTT_NET_PERTURB): both report the desync and stop (exit 5)
  peer-gone       the Windows game is ended in the middle of the session: Linux stops on the lost peer (exit 3)
  update          the Windows game asks this machine's server for its signed update manifest (TTT_UPDATE_CHECK)

    python3 port/tools/net_cross.py --windows player@192.0.2.20 --windows-dir 'C:\\Users\\me\\TTT' [--push]
        [--mode quick] [--frames 12000] [--seed 1] [--runs 1] [--sim delay:40,jitter:10,loss:2] [--rollback 6]
        [--window]

The Windows folder holds a working portable game (ttt.exe, SDL3.dll, portable.txt, settings.ini with game.disc, the
data file made by a first start). --push copies build/port-win64/ttt.exe (and its .syms) there first (both programs
must come from the same tree: the session's terms compare the version). The Windows game runs as a scheduled task
(net-cross), so an SSH drop does not stop it; --window shows both games' windows (the Windows one on the logged-on
desktop). Logs, the input file and both sides' recordings (TTT_INPUT_RECORD, replayable offline) go to --out.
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
MODES = ("quick", "relay", "room-linux", "room-windows", "direct-linux", "direct-windows", "refused", "desync",
         "peer-gone", "update")
# (Windows: the game's environment comes through the system's code page, so its test line stays ASCII; the Linux line's
# accents check that UTF-8 arrives whole on Windows)
CHAT_LINUX, CHAT_WINDOWS = "¿qué tal? desde Linux", "hola desde Windows"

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


def start_server(port, log_path, *extra):
    """A matchmaking server on port (every interface)."""
    exe = ROOT / "build/server/ttt-server"
    if not exe.exists():
        raise SystemExit("net_cross: build/server/ttt-server not built (port/tools/build_server.py)")
    log = open(log_path, "w")
    p = subprocess.Popen([str(exe), "--listen", f"0.0.0.0:{port}", "--verbose", *extra], stdout=log,
                         stderr=subprocess.STDOUT)
    time.sleep(0.5)
    if p.poll() is not None:
        raise SystemExit(f"net_cross: port {port} is taken (another server?): stop it first")
    return p


def parse(log):
    """The facts of one side's report."""
    log = log.replace("\r\n", "\n")  # (the Windows side's lines end in CR LF)
    f = {}
    m = re.search(r"ttt: net: (\d+) checks .*?, (\d+) desyncs", log)
    f["checks"], f["desyncs"] = (int(m.group(1)), int(m.group(2))) if m else (0, None)
    m = re.search(r"ttt: state: .* hash (0x[0-9a-f]+)", log)
    f["hash"] = m.group(1) if m else None
    m = re.search(r"ttt: net: rollbacks (\d+)", log)
    f["rollbacks"] = int(m.group(1)) if m else None
    m = re.search(r"ttt: net: path: (.*)", log)
    f["path"] = m.group(1).strip() if m else None
    m = re.search(r"ttt: net: path (\S+(?: \S+)*?); peer", log)
    f["path_end"] = m.group(1) if m else None
    m = re.findall(r"ttt: modes: (.*)", log)
    f["modes"] = m[-1].strip() if m else None
    m = re.search(r"ttt: net: room (\w+): waiting", log)
    f["code"] = m.group(1) if m else None
    f["chat_from"] = re.findall(r"ttt: net: chat from \S+: (.*)", log)
    f["desync_lines"] = re.findall(r"ttt: net: desync .*", log)
    f["errors"] = [l for l in log.splitlines()
                   if re.search(r"ttt: net: (stopped|refused|cannot|error|the server refused|the peer is gone|nobody)",
                                l)]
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


class Windows:
    """The Windows side: its folder, the files sent there, the task, its log."""

    def __init__(self, args):
        self.target = args.windows
        self.dir = args.windows_dir.rstrip("\\")
        self.dst = f"{self.target}:{self.dir.replace(chr(92), '/')}/"
        self.window = args.window

    def start(self, run, env, inp=None):
        env = dict(env)
        if inp is not None:
            scp(str(inp), self.dst + "net-cross-input.txt")
            env["TTT_INPUT_PLAY"] = f"{self.dir}\\net-cross-input.txt"
            env["TTT_INPUT_RECORD"] = f"{self.dir}\\net-cross-rec.txt"
        lines = [f'$r = "{self.dir}"', "Set-Location $r",
                 'Get-ChildItem Env:TTT_* | ForEach-Object { Remove-Item "Env:$($_.Name)" }',
                 'Remove-Item "$r\\net-cross-done.txt", "$r\\net-cross.log", "$r\\net-cross-rec.txt" '
                 '-ErrorAction SilentlyContinue']
        # (the script is UTF-8 with a byte order mark, so PowerShell 5 reads the chat's accents as written)
        lines += [f"$env:{k} = '{str(v).replace(chr(39), chr(39) * 2)}'" for k, v in env.items()]
        lines += ['cmd /c "ttt.exe > net-cross.log 2>&1"',
                  '"$LASTEXITCODE" | Set-Content -Encoding ascii "$r\\net-cross-done.txt"']
        (run / "net-cross.ps1").write_text("\r\n".join(lines) + "\r\n", encoding="utf-8-sig")
        (run / "net-cross-task.ps1").write_text(TASK_PS1)
        scp(str(run / "net-cross.ps1"), self.dst + "net-cross.ps1")
        scp(str(run / "net-cross-task.ps1"), self.dst + "net-cross-task.ps1")
        ssh(self.target, "taskkill /f /im ttt.exe", check=False)
        # (now, not in the task, which starts a moment later: wait() and log() must not read an earlier run's files)
        ssh(self.target, f"del /q {self.dir}\\net-cross-done.txt {self.dir}\\net-cross.log {self.dir}\\net-cross-rec.txt",
            check=False)
        ssh(self.target, f"powershell -NoProfile -ExecutionPolicy Bypass -File {self.dir}\\net-cross-task.ps1 "
                         f"-Script {self.dir}\\net-cross.ps1" + (" -Visible" if self.window else ""))

    def log(self):
        r = subprocess.run(["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", self.target,
                            f"type {self.dir}\\net-cross.log"], capture_output=True, timeout=30)
        return r.stdout.decode("utf-8", "replace") if r.returncode == 0 else ""

    def wait(self, timeout):
        """Its exit code once done (None after timeout seconds)."""
        for _ in range(max(1, int(timeout / 3))):
            r = subprocess.run(["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", self.target,
                                f"type {self.dir}\\net-cross-done.txt"], capture_output=True, text=True, timeout=30)
            if r.returncode == 0 and r.stdout.strip():
                return int(r.stdout.strip())
            time.sleep(3)
        return None

    def kill(self):
        ssh(self.target, "taskkill /f /im ttt.exe", check=False)

    def fetch(self, run):
        for name, local in (("net-cross.log", "windows.log"), ("net-cross-rec.txt", "rec-windows.txt")):
            try:
                scp(self.dst + name, str(run / local))
            except subprocess.CalledProcessError:
                pass
        p = run / "windows.log"
        return p.read_bytes().decode("utf-8", "replace") if p.exists() else ""


def base_env(args, name, frames=True):
    # (TTT_GUARD=0: an error window would wait for a click; the runs read the logs)
    env = {"TTT_NET_NAME": name, "TTT_NET_WAIT": "180", "TTT_NET_TIMEOUT": "20", "TTT_NET_ROLLBACK": str(args.rollback),
           "TTT_GUARD": "0"}
    if frames:
        env["TTT_FRAMES"] = str(args.frames)
    if not args.window:
        env.update(TTT_NET_DRAW="0", TTT_NET_PACE_FROM="0")
    else:
        env["TTT_WINDOW"] = "1"
    if args.sim:
        env["TTT_NET_SIM"] = args.sim
    return env


def start_linux(run, env, inp=None):
    e = {k: v for k, v in os.environ.items() if not k.startswith("TTT_")}
    e.update(env)
    if inp is not None:
        e.update(TTT_INPUT_PLAY=str(inp), TTT_INPUT_RECORD=str(run / "rec-linux.txt"))
    log = open(run / "linux.log", "w")
    return subprocess.Popen([str(ROOT / "build/port/ttt")], env=e, stdout=log, stderr=subprocess.STDOUT)


def wait_for(read, pattern, timeout):
    """The first match of pattern in read() within timeout seconds, else None."""
    t0 = time.time()
    while time.time() - t0 < timeout:
        m = re.search(pattern, read())
        if m:
            return m
        time.sleep(1)
    return None


def linux_log(run):
    p = run / "linux.log"
    return p.read_text(errors="replace") if p.exists() else ""


def one_run(args, ctx, mode, n):
    seed = args.seed + n
    run = ctx["out"] / f"{mode}-run{n + 1}-seed{seed}"
    run.mkdir(parents=True, exist_ok=True)
    inp = run / "input.txt"
    inp.write_text(make_input(seed, args.frames))
    win, server, waddr = ctx["windows"], ctx["server"], ctx["windows_addr"]
    lenv, wenv = base_env(args, "Linux"), base_env(args, "Windows")
    session = mode not in ("refused", "update")
    t0 = time.time()
    lp = None
    checks = []  # (description, passed)

    if mode in ("quick", "relay", "desync", "peer-gone"):
        for e in (lenv, wenv):
            e.update(TTT_NET_SERVER=server, TTT_NET_QUICK="1")
            if mode == "relay":
                e["TTT_NET_PUNCH"] = "0"
        if mode == "desync":
            wenv["TTT_NET_PERTURB"] = str(FIGHT_FROM + 300)
        if mode == "peer-gone":
            lenv["TTT_NET_TIMEOUT"] = "8"
        win.start(run, wenv, inp)
        time.sleep(3)  # the Windows game queues first: it hosts (pad 1), this side joins (pad 2)
        lp = start_linux(run, lenv, inp)
        if mode == "peer-gone":
            ok = wait_for(lambda: linux_log(run), r"ttt: net: playing as", 120) is not None
            time.sleep(15)
            win.kill()
            checks.append(("the session started before the Windows game was ended", ok))
    elif mode in ("room-linux", "room-windows", "refused"):
        lenv["TTT_NET_SERVER"] = wenv["TTT_NET_SERVER"] = server
        creator_linux = mode in ("room-linux", "refused")
        cenv, jenv = (lenv, wenv) if creator_linux else (wenv, lenv)
        cenv["TTT_NET_CREATE"] = "1"
        if mode == "refused":
            for e in (lenv, wenv):
                e.pop("TTT_FRAMES", None)
            cenv["TTT_NET_WAIT"] = "20"
            jenv["TTT_NET_TEST_BUILD"] = "123456789abcdef0"
        else:
            lenv["TTT_NET_CHAT"], wenv["TTT_NET_CHAT"] = CHAT_LINUX, CHAT_WINDOWS
        if creator_linux:
            lp = start_linux(run, lenv, inp if session else None)
            m = wait_for(lambda: linux_log(run), r"ttt: net: room (\w+): waiting", 60)
        else:
            win.start(run, wenv, inp)
            m = wait_for(win.log, r"ttt: net: room (\w+): waiting", 90)
        checks.append(("the room's code was given", m is not None))
        if m is not None:
            jenv["TTT_NET_ROOM"] = m.group(1)
            if creator_linux:
                win.start(run, wenv, inp if session else None)
            else:
                lp = start_linux(run, lenv, inp)
    elif mode in ("direct-linux", "direct-windows"):
        host_linux = mode == "direct-linux"
        henv, jenv = (lenv, wenv) if host_linux else (wenv, lenv)
        # (the matchmaking server's port: the one a host here is reached on, ctx["servers"] has stopped the server)
        henv["TTT_NET_HOST"] = f"0.0.0.0:{args.port}"
        jenv["TTT_NET_JOIN"] = f"{ctx['linux_addr'] if host_linux else waddr}:{args.port}"
        if host_linux:
            lp = start_linux(run, lenv, inp)
            time.sleep(2)
            win.start(run, wenv, inp)
        else:
            win.start(run, wenv, inp)
            time.sleep(5)
            lp = start_linux(run, lenv, inp)
    elif mode == "update":
        wenv = {"TTT_UPDATE_CHECK": "1", "TTT_NET_SERVER": server, "TTT_NET_UPDATE_KEY": ctx["update_key"]}
        win.start(run, wenv)

    rc = None
    if lp is not None:
        try:
            rc = lp.wait(timeout=args.timeout)
        except subprocess.TimeoutExpired:
            lp.kill()
            rc = "timeout"
    wrc = win.wait(30 if mode == "peer-gone" else args.timeout)
    secs = time.time() - t0
    wlog = win.fetch(run)
    lin, wn = parse(linux_log(run)), parse(wlog)

    if session and mode not in ("desync", "peer-gone"):
        checks += [("both exited with 0", rc == 0 and wrc == 0),
                   ("both made fingerprint checks", lin["checks"] > 0 and wn["checks"] > 0),
                   ("no desync", lin["desyncs"] == 0 and wn["desyncs"] == 0),
                   ("the same end state", lin["hash"] is not None and lin["hash"] == wn["hash"])]
    if mode == "quick" or mode.startswith("room"):
        checks.append(("a direct path", "direct" in (lin["path"] or "") + (wn["path"] or "")))
    if mode == "relay":
        checks.append(("relayed by the server", "relayed" in (lin["path"] or "") and "relayed" in (wn["path_end"] or "")))
    if mode.startswith("room"):
        checks.append(("the chat went both ways", CHAT_WINDOWS in lin["chat_from"] and CHAT_LINUX in wn["chat_from"]))
    if mode == "refused":
        jl, jrc, cl, crc = (wn, wrc, lin, rc)
        checks += [("the other build was refused (exit 4)", jrc == 4 and any("another build" in l for l in jl["errors"])),
                   ("the room waited out its time (exit 3)", crc == 3)]
    if mode == "desync":
        checks += [("both stopped on the desync (exit 5)", rc == 5 and wrc == 5),
                   ("both named the VBlank and the region", bool(lin["desync_lines"]) and bool(wn["desync_lines"]))]
    if mode == "peer-gone":
        checks.append(("Linux stopped on the lost peer (exit 3)",
                       rc == 3 and any("the peer is gone" in l for l in lin["errors"])))
    if mode == "update":
        checks += [("exit 0", wrc == 0),
                   ("the signed manifest was read", "ttt: update: version 9.8.7 is available" in wlog)]

    ok = all(p for _, p in checks)
    print(f"{mode} run {n + 1} (seed {seed}, {secs:.0f} s): {'OK' if ok else 'FAILED'}", flush=True)
    for what, passed in checks:
        print(f"  {'ok  ' if passed else 'FAIL'} {what}", flush=True)
    print(f"  exit       Linux {rc}, Windows {wrc}", flush=True)
    if session:
        print(f"  checks     Linux {lin['checks']} ({lin['desyncs']} desyncs), Windows {wn['checks']} "
              f"({wn['desyncs']} desyncs); path {lin['path'] or wn['path']}", flush=True)
        print(f"  rollbacks  Linux {lin['rollbacks']}, Windows {wn['rollbacks']}", flush=True)
        print(f"  state      Linux {lin['hash']}, Windows {wn['hash']}", flush=True)
    for line in lin["desync_lines"][:1] + wn["desync_lines"][:1] + lin["errors"][:2] + wn["errors"][:2]:
        print(f"  {line}", flush=True)
    print(f"  logs       {run}", flush=True)
    return ok


def update_manifest(out):
    """A signed update manifest (with a fresh key) for the server to hand out: (its path, the public key)."""
    sign = ROOT / "build/server/ttt-sign"
    if not sign.exists():
        raise SystemExit("net_cross: build/server/ttt-sign not built (port/tools/build_server.py)")
    key, src, signed = out / "update.key", out / "manifest.txt", out / "manifest.signed"
    pk = subprocess.run([str(sign), "keygen", str(key)], capture_output=True, text=True, check=True).stdout.strip()
    src.write_text("ttt-update 1\nversion 9.8.7\nbuild 00000000000000ff\nurl example.invalid/ttt\n")
    subprocess.run([str(sign), "sign", str(key), str(src), str(signed)], check=True)
    return signed, pk


class Servers:
    """The matchmaking server here (with the update manifest): on for every mode but a host here (direct-linux),
    which listens on its port instead (a firewall may let only that one in)."""

    def __init__(self, port, out, manifest):
        self.port, self.out, self.manifest, self.p, self.n = port, out, manifest, None, 0

    def want(self, on):
        if on and self.p is None:
            self.n += 1
            self.p = start_server(self.port, self.out / f"server{self.n}.log", "--manifest", str(self.manifest))
        elif not on and self.p is not None:
            self.p.terminate()
            self.p.wait()
            self.p = None

    def stop(self):
        self.want(False)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--windows", required=True, help="the Windows machine's SSH target (user@host)")
    ap.add_argument("--windows-dir", required=True, help="the game's folder there (C:\\...)")
    ap.add_argument("--push", action="store_true", help="copy build/port-win64/ttt.exe there first")
    ap.add_argument("--mode", default="quick", help="what to try: " + ", ".join(MODES) + " (comma-separated) or all")
    ap.add_argument("--frames", type=int, default=12000, help="VBlanks per session (default 12000, about 3:20 of play)")
    ap.add_argument("--seed", type=int, default=1, help="the random fighting's seed (run n uses seed + n - 1)")
    ap.add_argument("--runs", type=int, default=1, help="runs of each mode")
    ap.add_argument("--sim", help="TTT_NET_SIM on both sides, e.g. delay:40,jitter:10,loss:2")
    ap.add_argument("--rollback", type=int, default=6, help="TTT_NET_ROLLBACK on both sides (0: lockstep)")
    ap.add_argument("--window", action="store_true", help="show both games, paced in real time")
    ap.add_argument("--port", type=int, default=7100, help="the matchmaking server's port here")
    ap.add_argument("--timeout", type=int, default=1800, help="seconds a run may take")
    ap.add_argument("--out", type=Path, default=ROOT / "build/net-cross")
    args = ap.parse_args()
    modes = MODES if args.mode == "all" else tuple(m.strip() for m in args.mode.split(","))
    for m in modes:
        if m not in MODES:
            raise SystemExit(f"net_cross: unknown mode {m} ({', '.join(MODES)}, all)")

    if not (ROOT / "build/port/ttt").exists():
        raise SystemExit("net_cross: build/port/ttt not built (port/tools/build.py)")
    out = args.out / time.strftime("%Y%m%d-%H%M%S")
    out.mkdir(parents=True, exist_ok=True)
    host = args.windows.split("@")[-1]
    linux_addr = local_address(host)
    ctx = {"out": out, "windows": Windows(args), "server": f"{linux_addr}:{args.port}", "linux_addr": linux_addr,
           "windows_addr": socket.gethostbyname(host)}
    wdir = args.windows_dir.rstrip("\\").replace("\\", "/")
    if args.push:
        exe = ROOT / "build/port-win64/ttt.exe"
        if not exe.exists():
            raise SystemExit("net_cross: build/port-win64/ttt.exe not built (TTT_CC=win64 port/tools/build.py)")
        ssh(args.windows, "taskkill /f /im ttt.exe", check=False)
        scp(str(exe), f"{args.windows}:{wdir}/ttt.exe")
        if exe.with_name("ttt.exe.syms").exists():
            scp(str(exe.with_name("ttt.exe.syms")), f"{args.windows}:{wdir}/ttt.exe.syms")
    print(f"net_cross: server {ctx['server']}, Windows {args.windows} ({args.windows_dir}), modes {', '.join(modes)}, "
          f"logs {out}", flush=True)
    manifest, ctx["update_key"] = update_manifest(out)
    servers = Servers(args.port, out, manifest)
    results = []
    try:
        for m in modes:
            servers.want(m != "direct-linux")
            results += [one_run(args, ctx, m, n) for n in range(args.runs)]
    finally:
        servers.stop()
        ssh(args.windows, "taskkill /f /im ttt.exe", check=False)
        ssh(args.windows, "schtasks /delete /tn net-cross /f", check=False)
    print(f"net_cross: {sum(results)} of {len(results)} runs OK", flush=True)
    sys.exit(0 if all(results) else 1)


if __name__ == "__main__":
    main()
