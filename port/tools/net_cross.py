#!/usr/bin/env python3
"""Netplay between two machines played by itself (docs/port/netplay.md): side A, this machine's game (or, with --a, the
game on a second Windows machine), against side B, the game on a Windows machine reached by SSH, through a matchmaking
server here, both sides playing a generated recording.

Each session plays one input file for both pads: the menus to a VS fight (MENU_TO_VS, recorded in a quick-match
session), then random fighting on both pads from --seed (directions held, the four attack buttons, now and then the tag
button; never Start or Select), on through the round and match ends, the results and the next character select. Both
games play their own pad's column (TTT_INPUT_PLAY), run --frames VBlanks headless and as fast as they can
(TTT_NET_DRAW=0, TTT_NET_PACE_FROM=0) and report. A session passes when both exit 0, both made fingerprint checks with
no desync, and both end with the same state hash (and what the mode checks besides).

--mode picks what is tried (several: comma-separated; `all` is every one):
  quick           quick match on the server (hole punching: a direct path)
  relay           quick match with hole punching off on both sides (TTT_NET_PUNCH=0): every packet through the server
  room-a          A creates a room, B joins with its code; chat both ways (UTF-8 kept on the way to Windows)
  room-b          B creates the room, A joins
  direct-a        no server: A hosts (TTT_NET_HOST), B joins its address (TTT_NET_JOIN)
  direct-b        B hosts, A joins
  refused         B asks for A's room as another build (TTT_NET_TEST_BUILD): refused (exit 4), the room waits out
                  TTT_NET_WAIT (exit 3)
  desync          B flips a bit of its state (TTT_NET_PERTURB): both report the desync and stop (exit 5)
  peer-gone       B's game is ended in the middle of the session: A stops on the lost peer (exit 3)
  update          B's game asks this machine's server for its signed update manifest (TTT_UPDATE_CHECK)
  restart-quick   both games start without a session and press the overlay's Quick match (TTT_NET_TEST_RESTART: the
                  same call as the button), which starts each again in a session; the guardian on (TTT_GUARD=print)
  restart-room-a  A presses Create a room, B types A's code and presses Join this room
  restart-room-b  the same with the sides swapped
(room-linux, room-windows, direct-linux, direct-windows: the older names of room-a, room-b, direct-a, direct-b.)

    python3 port/tools/net_cross.py --windows player@192.0.2.20 --windows-dir 'C:\\Users\\me\\TTT' [--push]
        [--a player@192.0.2.21 --a-dir 'C:\\Users\\me\\TTT'] [--mode quick] [--frames 12000] [--seed 1] [--runs 1]
        [--sim delay:40,jitter:10,loss:2] [--rollback 6] [--window]

A Windows folder holds a working portable game (ttt.exe, SDL3.dll, portable.txt, settings.ini with game.disc, the
data file made by a first start). --push copies build/port-win64/ttt.exe (and its .syms) there first (both programs
must come from the same tree: the session's terms compare the version). A Windows game runs as a scheduled task
(net-cross), so an SSH drop does not stop it; --window shows both games' windows (a Windows one on the logged-on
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
MODES = ("quick", "relay", "room-a", "room-b", "direct-a", "direct-b", "refused", "desync", "peer-gone", "update",
         "restart-quick", "restart-room-a", "restart-room-b")
OLD_NAMES = {"room-linux": "room-a", "room-windows": "room-b", "direct-linux": "direct-a", "direct-windows": "direct-b"}
# (Windows: the game's environment comes through the system's code page, so its test line stays ASCII; the Linux line's
# accents check that UTF-8 arrives whole on Windows)
CHAT_LINUX = "¿qué tal? desde Linux"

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
    f["chat_from"] = re.findall(r"ttt: net: chat from .+?: (.*)", log)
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
    """A Windows side: its folder, the files sent there, the task, its log."""

    def __init__(self, target, wdir, window, label):
        self.target, self.label, self.window = target, label, window
        self.host = target.split("@")[-1]
        self.dir = wdir.rstrip("\\")
        self.dst = f"{self.target}:{self.dir.replace(chr(92), '/')}/"
        self.tag = re.sub(r"\W+", "-", label).strip("-").lower()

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
        script, task = run / f"net-cross-{self.tag}.ps1", run / "net-cross-task.ps1"
        script.write_text("\r\n".join(lines) + "\r\n", encoding="utf-8-sig")
        task.write_text(TASK_PS1)
        scp(str(script), self.dst + "net-cross.ps1")
        scp(str(task), self.dst + "net-cross-task.ps1")
        self.kill()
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
        t0 = time.time()
        while True:
            r = subprocess.run(["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", self.target,
                                f"type {self.dir}\\net-cross-done.txt"], capture_output=True, text=True, timeout=30)
            if r.returncode == 0 and r.stdout.strip():
                return int(r.stdout.strip())
            if time.time() - t0 > timeout:
                return None
            time.sleep(3)

    def kill(self):
        ssh(self.target, "taskkill /f /im ttt.exe", check=False)

    def wait_gone(self, timeout):
        """Until no ttt.exe runs (a restart into a session goes on in a new process after the first one ended)."""
        t0 = time.time()
        while time.time() - t0 < timeout:
            out = ssh(self.target, 'tasklist /fi "imagename eq ttt.exe" /nh', check=False)
            if "ttt.exe" not in out:
                return True
            time.sleep(3)
        return False

    def fetch(self, run):
        for name, local in (("net-cross.log", f"{self.tag}.log"), ("net-cross-rec.txt", f"rec-{self.tag}.txt")):
            try:
                scp(self.dst + name, str(run / local))
            except subprocess.CalledProcessError:
                pass
        p = run / f"{self.tag}.log"
        return p.read_bytes().decode("utf-8", "replace") if p.exists() else ""

    def push(self):
        exe = ROOT / "build/port-win64/ttt.exe"
        if not exe.exists():
            raise SystemExit("net_cross: build/port-win64/ttt.exe not built (TTT_CC=win64 port/tools/build.py)")
        self.kill()
        scp(str(exe), self.dst + "ttt.exe")
        if exe.with_name("ttt.exe.syms").exists():
            scp(str(exe.with_name("ttt.exe.syms")), self.dst + "ttt.exe.syms")

    def cleanup(self):
        self.kill()
        ssh(self.target, "schtasks /delete /tn net-cross /f", check=False)


class Linux:
    """This machine's side: build/port/ttt."""

    label, tag, host = "Linux", "linux", None

    def __init__(self):
        self.p, self.run = None, None

    def start(self, run, env, inp=None):
        e = {k: v for k, v in os.environ.items() if not k.startswith("TTT_")}
        e.update(env)
        if inp is not None:
            e.update(TTT_INPUT_PLAY=str(inp), TTT_INPUT_RECORD=str(run / "rec-linux.txt"))
        self.run = run
        self.p = subprocess.Popen([str(ROOT / "build/port/ttt")], env=e, stdout=open(run / "linux.log", "w"),
                                  stderr=subprocess.STDOUT)

    def log(self):
        p = self.run / "linux.log" if self.run else None
        return p.read_text(errors="replace") if p and p.exists() else ""

    def wait(self, timeout):
        if self.p is None:
            return None
        try:
            return self.p.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.p.kill()
            return None
        finally:
            self.p = None

    def kill(self):
        if self.p is not None:
            self.p.kill()

    def fetch(self, run):
        return self.log()

    def wait_gone(self, timeout):
        return True

    def push(self):
        pass

    def cleanup(self):
        self.kill()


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


def wait_for(read, pattern, timeout):
    """The first match of pattern in read() within timeout seconds, else None."""
    t0 = time.time()
    while time.time() - t0 < timeout:
        m = re.search(pattern, read())
        if m:
            return m
        time.sleep(1)
    return None


def one_run(args, ctx, mode, n):
    """One run of a mode between side A (this machine, or --a's Windows) and side B (--windows)."""
    seed = args.seed + n
    A, B = ctx["a"], ctx["b"]
    run = ctx["out"] / f"{mode}-run{n + 1}-seed{seed}"
    run.mkdir(parents=True, exist_ok=True)
    inp = run / "input.txt"
    inp.write_text(make_input(seed, args.frames))
    server = ctx["server"]
    aenv, benv = base_env(args, A.label), base_env(args, B.label)
    session = mode not in ("refused", "update")
    t0 = time.time()
    checks = []  # (description, passed)
    started_a = started_b = False

    if mode in ("quick", "relay", "desync", "peer-gone"):
        for e in (aenv, benv):
            e.update(TTT_NET_SERVER=server, TTT_NET_QUICK="1")
            if mode == "relay":
                e["TTT_NET_PUNCH"] = "0"
        if mode == "desync":
            benv["TTT_NET_PERTURB"] = str(FIGHT_FROM + 300)
        if mode == "peer-gone":
            aenv["TTT_NET_TIMEOUT"] = "8"
        B.start(run, benv, inp)
        time.sleep(4 if isinstance(A, Linux) else 1)  # B queues first: it hosts (pad 1), A joins (pad 2)
        A.start(run, aenv, inp)
        started_a = started_b = True
        if mode == "peer-gone":
            ok = wait_for(A.log, r"ttt: net: playing as", 120) is not None
            time.sleep(15)
            B.kill()
            checks.append((f"the session started before the {B.label} game was ended", ok))
    elif mode in ("room-a", "room-b", "refused"):
        aenv["TTT_NET_SERVER"] = benv["TTT_NET_SERVER"] = server
        C, J = (A, B) if mode in ("room-a", "refused") else (B, A)
        cenv, jenv = (aenv, benv) if C is A else (benv, aenv)
        cenv["TTT_NET_CREATE"] = "1"
        if mode == "refused":
            for e in (aenv, benv):
                e.pop("TTT_FRAMES", None)
            cenv["TTT_NET_WAIT"] = "20"
            jenv["TTT_NET_TEST_BUILD"] = "123456789abcdef0"
        else:
            aenv["TTT_NET_CHAT"] = CHAT_LINUX if isinstance(A, Linux) else f"hola desde {A.label}"
            benv["TTT_NET_CHAT"] = f"hola desde {B.label}"
        C.start(run, cenv, inp if session else None)
        m = wait_for(C.log, r"ttt: net: room (\w+): waiting", 90)
        started_a, started_b = (C is A), (C is B)
        checks.append(("the room's code was given", m is not None))
        if m is not None:
            jenv["TTT_NET_ROOM"] = m.group(1)
            J.start(run, jenv, inp if session else None)
            started_a = started_b = True
    elif mode.startswith("restart-"):
        for e in (aenv, benv):
            e.update(TTT_NET_SERVER=server, TTT_GUARD="print")
        if mode == "restart-quick":
            benv["TTT_NET_TEST_RESTART"] = aenv["TTT_NET_TEST_RESTART"] = "quick"
            B.start(run, benv, inp)
            wait_for(B.log, r"waiting in the quick-match queue", 90)
            A.start(run, aenv, inp)
            started_a = started_b = True
        else:
            C, J = (A, B) if mode == "restart-room-a" else (B, A)
            cenv, jenv = (aenv, benv) if C is A else (benv, aenv)
            cenv["TTT_NET_TEST_RESTART"] = "create"
            C.start(run, cenv, inp)
            m = wait_for(C.log, r"ttt: net: room (\w+): waiting", 90)
            started_a, started_b = (C is A), (C is B)
            checks.append(("the room's code was given", m is not None))
            if m is not None:
                jenv["TTT_NET_TEST_RESTART"] = f"join:{m.group(1)}"
                J.start(run, jenv, inp)
                started_a = started_b = True
    elif mode in ("direct-a", "direct-b"):
        H, J = (A, B) if mode == "direct-a" else (B, A)
        henv, jenv = (aenv, benv) if H is A else (benv, aenv)
        # (the matchmaking server's port: the one a host here is let in on; Servers stops the server for it)
        henv["TTT_NET_HOST"] = f"0.0.0.0:{args.port}"
        jenv["TTT_NET_JOIN"] = f"{ctx['addr'][H.tag]}:{args.port}"
        H.start(run, henv, inp)
        time.sleep(2 if isinstance(H, Linux) else 5)
        J.start(run, jenv, inp)
        started_a = started_b = True
    elif mode == "update":
        benv = {"TTT_UPDATE_CHECK": "1", "TTT_NET_SERVER": server, "TTT_NET_UPDATE_KEY": ctx["update_key"]}
        B.start(run, benv)
        started_b = True

    # A first when it is this machine (its process); the B side's done file then follows
    rc = A.wait(args.timeout) if started_a else None
    wrc = B.wait(30 if mode == "peer-gone" else args.timeout) if started_b else None
    if not isinstance(A, Linux) and started_a and rc is None:
        rc = A.wait(60)
    if mode.startswith("restart-"):  # (Windows: the first process ends at the restart; the session goes on)
        for side, started in ((A, started_a), (B, started_b)):
            if started:
                side.wait_gone(args.timeout)
    secs = time.time() - t0
    alog, blog = A.fetch(run), B.fetch(run)
    la, lb = parse(alog), parse(blog)
    expect_a = CHAT_LINUX if isinstance(A, Linux) else f"hola desde {A.label}"

    if session and mode not in ("desync", "peer-gone"):
        checks += [("both exited with 0", rc == 0 and wrc == 0),
                   ("both made fingerprint checks", la["checks"] > 0 and lb["checks"] > 0),
                   ("no desync", la["desyncs"] == 0 and lb["desyncs"] == 0),
                   ("the same end state", la["hash"] is not None and la["hash"] == lb["hash"])]
    if mode.startswith("restart-"):
        checks.append(("both pressed the button and started again in a session",
                       all("ttt: net: starting again in a matchmaking session" in l for l in (alog, blog))))
        checks.append(("no error window (the guardian saw normal ends)", "ttt: guard:" not in alog + blog))
    if mode == "quick" or mode.startswith("room"):
        checks.append(("a direct path", "direct" in (la["path"] or "") + (lb["path"] or "")))
    if mode == "relay":
        checks.append(("relayed by the server", "relayed" in (la["path"] or "") and "relayed" in (lb["path_end"] or "")))
    if mode.startswith("room"):
        checks.append(("the chat went both ways",
                       f"hola desde {B.label}" in la["chat_from"] and expect_a in lb["chat_from"]))
    if mode == "refused":
        checks += [("the other build was refused (exit 4)", wrc == 4 and any("another build" in l for l in lb["errors"])),
                   ("the room waited out its time (exit 3)", rc == 3)]
    if mode == "desync":
        checks += [("both stopped on the desync (exit 5)", rc == 5 and wrc == 5),
                   ("both named the VBlank and the region", bool(la["desync_lines"]) and bool(lb["desync_lines"]))]
    if mode == "peer-gone":
        checks.append((f"{A.label} stopped on the lost peer (exit 3)",
                       rc == 3 and any("the peer is gone" in l for l in la["errors"])))
    if mode == "update":
        checks += [("exit 0", wrc == 0),
                   ("the signed manifest was read", "ttt: update: version 9.8.7 is available" in blog)]

    ok = all(p for _, p in checks)
    print(f"{mode} run {n + 1} ({A.label} / {B.label}, seed {seed}, {secs:.0f} s): {'OK' if ok else 'FAILED'}",
          flush=True)
    for what, passed in checks:
        print(f"  {'ok  ' if passed else 'FAIL'} {what}", flush=True)
    print(f"  exit       {A.label} {rc}, {B.label} {wrc}", flush=True)
    if session:
        print(f"  checks     {A.label} {la['checks']} ({la['desyncs']} desyncs), {B.label} {lb['checks']} "
              f"({lb['desyncs']} desyncs); path {la['path'] or lb['path']}", flush=True)
        print(f"  rollbacks  {A.label} {la['rollbacks']}, {B.label} {lb['rollbacks']}", flush=True)
        print(f"  state      {A.label} {la['hash']}, {B.label} {lb['hash']}", flush=True)
    for line in la["desync_lines"][:1] + lb["desync_lines"][:1] + la["errors"][:2] + lb["errors"][:2]:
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
    """The matchmaking server here (with the update manifest): on for every mode but this machine hosting (direct-a
    with A here), which listens on its port instead (a firewall may let only that one in)."""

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
    ap.add_argument("--windows", required=True, help="side B: a Windows machine's SSH target (user@host)")
    ap.add_argument("--windows-dir", required=True, help="the game's folder there (C:\\...)")
    ap.add_argument("--a", help="side A on a second Windows machine (user@host) instead of this one")
    ap.add_argument("--a-dir", help="the game's folder there (default: --windows-dir)")
    ap.add_argument("--push", action="store_true", help="copy build/port-win64/ttt.exe to the Windows sides first")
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
    modes = MODES if args.mode == "all" else tuple(OLD_NAMES.get(m.strip(), m.strip()) for m in args.mode.split(","))
    for m in modes:
        if m not in MODES:
            raise SystemExit(f"net_cross: unknown mode {m} ({', '.join(MODES)}, all)")

    if args.a is None and not (ROOT / "build/port/ttt").exists():
        raise SystemExit("net_cross: build/port/ttt not built (port/tools/build.py)")
    out = args.out / time.strftime("%Y%m%d-%H%M%S")
    out.mkdir(parents=True, exist_ok=True)
    bhost = args.windows.split("@")[-1]
    here = local_address(bhost)
    B = Windows(args.windows, args.windows_dir, args.window, f"Windows {bhost}")
    if args.a:
        ahost = args.a.split("@")[-1]
        A = Windows(args.a, args.a_dir or args.windows_dir, args.window, f"Windows {ahost}")
        B.label = f"Windows {bhost}"
    else:
        A = Linux()
        B.label, B.tag = "Windows", "windows"
    addr = {A.tag: socket.gethostbyname(A.host) if A.host else here, B.tag: socket.gethostbyname(bhost)}
    ctx = {"out": out, "a": A, "b": B, "server": f"{here}:{args.port}", "addr": addr}
    if args.push:
        for side in (A, B):
            side.push()
    print(f"net_cross: server {ctx['server']}, A {A.label}, B {B.label}, modes {', '.join(modes)}, logs {out}",
          flush=True)
    manifest, ctx["update_key"] = update_manifest(out)
    servers = Servers(args.port, out, manifest)
    results = []
    try:
        for m in modes:
            servers.want(not (m == "direct-a" and isinstance(A, Linux)))
            results += [one_run(args, ctx, m, n) for n in range(args.runs)]
    finally:
        servers.stop()
        for side in (A, B):
            side.cleanup()
    print(f"net_cross: {sum(results)} of {len(results)} runs OK", flush=True)
    sys.exit(0 if all(results) else 1)


if __name__ == "__main__":
    main()
