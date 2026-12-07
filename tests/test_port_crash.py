"""Crash reports (port/src/plat_crash.c, T41, docs/port/README.md "Crash reports"), checked on the built program
build/port/ttt: TTT_CRASH_TEST makes the chosen fault at a VBlank, and the report file must be there with its fields.
Core dumps are switched off for these runs (RLIMIT_CORE 0) and they run in a temporary directory: no core file and no
report lands in the repository. Skipped without the program or without disc data."""

import os
import re
import resource
import signal
import subprocess
import tempfile
import unittest
from pathlib import Path

from test_port_platform import EXE, disc

SYMS = EXE.with_name(EXE.name + ".syms")


def no_core():
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))


def crash_run(where, kind, at="30", args=(), **extra):
    """A headless run that faults at VBlank `at` (no fault: kind None), with its settings file (and so its user
    directory) in `where`."""
    e = {k: v for k, v in os.environ.items() if not k.startswith("TTT_")}
    e.update(TTT_DISC=str(disc()), TTT_MOVIES="0", TTT_FRAMES="100", TTT_SEED="1", TTT_SAVES=str(Path(where) / "saves"),
             TTT_CONFIG=str(Path(where) / "settings.ini"), TTT_TEXTURES=str(Path(where) / "textures"))
    e.update(extra)
    if kind is not None:
        e["TTT_CRASH_TEST"] = f"{kind}@{at}"
    return subprocess.run([str(EXE), *args], env=e, cwd=where, capture_output=True, text=True, timeout=120,
                          preexec_fn=no_core)


def personal():
    """What a report must never hold: the user's and the computer's names."""
    import getpass
    import socket
    return [n for n in (getpass.getuser(), socket.gethostname()) if len(n) >= 3]


@unittest.skipUnless(EXE.exists(), "build/port/ttt not built (port/tools/build.py)")
@unittest.skipUnless(disc() is not None, "no disc data (TTT_DISC or iso/TEKKEN.BIN)")
class CrashReport(unittest.TestCase):
    KINDS = {"segv": signal.SIGSEGV, "stack": signal.SIGSEGV, "ill": signal.SIGILL, "fpe": signal.SIGFPE,
             "bus": signal.SIGBUS, "abrt": signal.SIGABRT, "thread": signal.SIGSEGV}

    def report(self, kind, at="30"):
        with tempfile.TemporaryDirectory(prefix="ttt-crash-") as d:
            r = crash_run(d, kind, at)
            sig = self.KINDS[kind]
            self.assertEqual(r.returncode, -sig, r.stdout[-1500:] + r.stderr[-1500:])
            m = re.search(r"ttt: crash: (\w+); report written to (\S+)\n", r.stderr)
            self.assertIsNotNone(m, r.stderr[-1500:])
            self.assertEqual(m.group(1), sig.name)
            path = Path(m.group(2))
            self.assertEqual(path.parent, Path(d) / "crash")
            self.assertRegex(path.name, r"^ttt-crash-\d{8}-\d{6}-\d+\.txt$")
            self.assertEqual(sorted(p.name for p in Path(d).iterdir() if p.name.startswith("core")), [])
            text = path.read_text()
            self.assertNotIn(d, text)  # no path (the settings, the disc and the textures are in it)
            return text

    def fields(self, text):
        return dict(l.split(": ", 1) for l in text.splitlines()[1:] if ": " in l and not l.startswith(" "))

    def check_common(self, text, sig):
        f = self.fields(text)
        self.assertTrue(text.startswith("Tekken Tag Tournament PC port: crash report\n"))
        self.assertTrue(f["signal"].startswith(f"{sig.name} ({int(sig)})"), f["signal"])
        # x86-64's registers in full, r8-r15 included, or the 32-bit build's (TTT_EXE=build/port-gcc/ttt)
        self.assertRegex(f["registers"],
                         r"^eip 0x[0-9a-f]{8} esp 0x[0-9a-f]{8} |^rip 0x[0-9a-f]{16} rsp 0x[0-9a-f]{16} ")
        if f["registers"].startswith("rip"):
            self.assertRegex(text, r"\n {11}r14 0x[0-9a-f]{16} r15 0x[0-9a-f]{16}\n")
        self.assertEqual(f["last vblank"], "30")
        self.assertIn("thread", f)
        self.assertRegex(f["build"], r"^(v[0-9][\w.]*(-[0-9]+-g[0-9a-f]{7,})?|[0-9a-f]{7,})(-dirty)?$|^unknown$")
        self.assertTrue(f["renderer"].startswith("no window"), f["renderer"])
        self.assertIn("video.renderer=gl", f["settings"])
        self.assertIn("game.movies=0 (env)", f["settings"])
        self.assertEqual(f["game data"], "USA release (verified)")
        self.assertLess(len(text), 8192)  # a few words of the machine, nothing of the game's memory
        self.check_machine(text, f)
        return f

    def check_machine(self, text, f):
        """The machine and the run, and nothing personal: the settings that hold a path or a name only as "(set)"."""
        self.assertIn(f["platform"], ("Linux x86-64", "Linux x86"))
        self.assertTrue(f["system"].startswith("Linux "), f["system"])
        self.assertRegex(f["cpu"], r", \d+ threads$")
        self.assertRegex(f["memory"], r"^\d+\.\d GB$")
        self.assertIn("gpu", f)
        self.assertEqual(f["netplay"], "off")
        self.assertIn("game.disc=(set)", f["settings"])
        self.assertIn("video.texture_dir=(set)", f["settings"])
        for name in personal():
            self.assertNotIn(name, text)

    def test_segv(self):
        """A write to a page with no access: the fault address, the function it happened in (from build/port/ttt.syms)
        and, through the EE stack pointer Port_OffEe left, the game's functions with their PS2 addresses."""
        text = self.report("segv")
        f = self.check_common(text, signal.SIGSEGV)
        self.assertRegex(f["fault address"], r"^0x[0-9a-f]{8}$|^0x[0-9a-f]{16}$")
        self.assertTrue(f["function"].startswith("Port_CrashVBlank+0x"), f["function"])
        self.assertIn("stack code address: ", text)
        self.assertRegex(text, r"EE stack code address: 0x[0-9a-f]{8} \w+\+0x[0-9a-f]{8} \(EE 0x00[0-9a-f]{6}\)")

    def test_bad_stack_pointer(self):
        """A fault with the stack pointer on an unmapped page: the handler runs on its own stack (sigaltstack)."""
        f = self.check_common(self.report("stack"), signal.SIGSEGV)
        self.assertTrue(f["function"].startswith("Port_CrashVBlank+0x"), f["function"])

    def test_host_thread_stack(self):
        """A fault on a thread of the port's own (the window, GS and audio threads' kind): its host stack (above 4 GB in
        the x86-64 build, read through process_vm_readv) gives the faulting function's caller."""
        text = self.report("thread")
        f = self.check_common(text, signal.SIGSEGV)
        self.assertTrue(f["function"].startswith("crash_write+0x"), f["function"])
        self.assertTrue(f["thread"].startswith("other"), f["thread"])
        self.assertRegex(text, r"\nstack code address: 0x[0-9a-f]{8} crash_thread\+0x")

    def test_other_signals(self):
        """SIGILL, SIGFPE, SIGBUS and SIGABRT: each written, and the program ends by the same signal."""
        for kind in ("ill", "fpe", "bus", "abrt"):
            with self.subTest(kind=kind):
                f = self.check_common(self.report(kind), self.KINDS[kind])
                if kind in ("bus", "abrt"):  # raised, not a fault: no address
                    self.assertTrue(f["fault address"].startswith("(none"), f["fault address"])
                else:
                    self.assertTrue(f["function"].startswith("Port_CrashVBlank+0x"), f["function"])


@unittest.skipUnless(EXE.exists(), "build/port/ttt not built (port/tools/build.py)")
@unittest.skipUnless(disc() is not None, "no disc data (TTT_DISC or iso/TEKKEN.BIN)")
class ErrorWindow(CrashReport):
    """Error reports (Port_Fatal) and the guardian (port/src/plat_guard.c), whose window's text TTT_GUARD=print writes
    on stdout instead of showing it."""

    GUARD = re.compile(r"ttt: guard: ([^\n]*)\n(.*?)\nttt: guard: end\n", re.S)

    def test_error_report(self):
        """An error the program ends on: its exit code and a report with the message and the machine. Without a window
        or a guardian only when asked (TTT_ERROR_REPORT=1): tests and headless runs leave nothing behind."""
        with tempfile.TemporaryDirectory(prefix="ttt-crash-") as d:
            r = crash_run(d, "fatal")
            self.assertEqual(r.returncode, 7, r.stderr[-1500:])
            self.assertFalse((Path(d) / "crash").exists())
            r = crash_run(d, "fatal", TTT_ERROR_REPORT="1")
            self.assertEqual(r.returncode, 7, r.stderr[-1500:])
            m = re.search(r"ttt: error report written to (\S+)\n", r.stderr)
            self.assertIsNotNone(m, r.stderr[-1500:])
            path = Path(m.group(1))
            self.assertEqual(path.parent, Path(d) / "crash")
            self.assertRegex(path.name, r"^ttt-error-\d{8}-\d{6}-\d+\.txt$")
            text = path.read_text()
            self.assertNotIn(d, text)
            self.assertTrue(text.startswith("Tekken Tag Tournament PC port: error report\n"))
            f = self.fields(text)
            self.assertEqual(f["error"], "crash test: an error at this vblank")
            self.assertEqual(f["exit code"], "7")
            self.assertEqual(f["last vblank"], "30")
            self.check_machine(text, f)

    def guarded(self, kind, **extra):
        with tempfile.TemporaryDirectory(prefix="ttt-crash-") as d:
            r = crash_run(d, kind, TTT_GUARD="print", TTT_LANG="en", **extra)
            return r, self.GUARD.search(r.stdout), sorted(p.name for p in (Path(d) / "crash").glob("*.txt")) \
                if (Path(d) / "crash").exists() else []

    def test_guardian_after_a_crash(self):
        """The game crashes in the guardian's copy: the guardian writes the window from the copy's report, then ends by
        the same signal."""
        r, m, reports = self.guarded("segv")
        self.assertEqual(r.returncode, -signal.SIGSEGV, r.stdout[-1500:] + r.stderr[-1500:])
        self.assertIsNotNone(m, r.stdout[-1500:])
        self.assertEqual(m.group(1), "Tekken Tag Tournament: error")
        text = m.group(2)
        self.assertTrue(text.startswith("The game closed because of an error.\n"), text)
        self.assertRegex(text, r"\nWhat happened: SIGSEGV \(11\), code \d in Port_CrashVBlank\+0x")
        self.assertRegex(text, r"\nVersion: \S+ \(Linux x86")
        self.assertRegex(text, r"\nSystem: Linux ")
        self.assertRegex(text, r"\nMemory: \d+\.\d GB\n")
        self.assertIn("\nWhen: VBlank 30, netplay off\n", text)
        self.assertEqual(len(reports), 1)
        self.assertIn(f"\nReport: {reports[0]}\n", text)  # the file's name only, not its folder
        self.assertRegex(r.stdout, r"ttt: guard search: .*, since \d{8}-\d{6}, guardian \d+\n")
        for name in personal():
            self.assertNotIn(name, text)

    def test_guardian_leaves_the_settings_to_the_game(self):
        """The guardian loads the settings file too (for the language), which sets the variables of the values the
        environment does not hold; the game must not inherit them as its environment's (the overlay could not change
        those settings): its report shows the file's values without "(env)"."""
        with tempfile.TemporaryDirectory(prefix="ttt-crash-") as d:
            (Path(d) / "settings.ini").write_text("ui.language = es\nvideo.scale = 3\n")
            r = crash_run(d, "segv", TTT_GUARD="print")
            self.assertEqual(r.returncode, -signal.SIGSEGV, r.stdout[-1500:] + r.stderr[-1500:])
            reports = list((Path(d) / "crash").glob("ttt-crash-*.txt"))
            self.assertEqual(len(reports), 1)
            f = self.fields(reports[0].read_text())
            self.assertRegex(f["settings"], r"(^| )ui\.language=es( |$)")
            self.assertRegex(f["settings"], r"(^| )video\.scale=3( |$)")
            self.assertIn("game.movies=0 (env)", f["settings"])  # the test's own variable stays the environment's
            self.assertIn("El juego se cerró por un error.", r.stdout)

    def test_guardian_after_an_error(self):
        """An error the game ends on: the window with its message, and the guardian's exit code is the game's."""
        r, m, reports = self.guarded("fatal")
        self.assertEqual(r.returncode, 7, r.stdout[-1500:] + r.stderr[-1500:])
        self.assertIsNotNone(m, r.stdout[-1500:])
        self.assertTrue(m.group(2).startswith("The game stopped because of an error.\n"), m.group(2))
        self.assertIn("\nWhat happened: crash test: an error at this vblank\n", m.group(2))
        self.assertEqual(len(reports), 1)
        self.assertTrue(reports[0].startswith("ttt-error-"), reports)

    def test_guardian_quiet_after_a_normal_end(self):
        """A run that ends normally: no window, exit code 0."""
        r, m, reports = self.guarded(None, TTT_FRAMES="40")
        self.assertEqual(r.returncode, 0, r.stdout[-1500:] + r.stderr[-1500:])
        self.assertIsNone(m)
        self.assertEqual(reports, [])

    def test_error_dialog_of_a_report(self):
        """`ttt --error-dialog <report>`: the window of a report file (here written on stdout)."""
        with tempfile.TemporaryDirectory(prefix="ttt-crash-") as d:
            rep = Path(d) / "ttt-error-20261207-120000-42.txt"
            rep.write_text("Tekken Tag Tournament PC port: error report\nbuild: v9.9\nerror: netplay: the peer is gone\n"
                           "platform: Windows x86-64\nsystem: Windows 10.0.19045 x86-64\nlast vblank: 1200\n"
                           "netplay: on, pad 2\n")
            r = crash_run(d, None, args=("--error-dialog", str(rep)), TTT_GUARD="print", TTT_LANG="es")
            self.assertEqual(r.returncode, 0, r.stderr[-1500:])
            m = self.GUARD.search(r.stdout)
            self.assertIsNotNone(m, r.stdout[-1500:])
            text = m.group(2)
            self.assertTrue(text.startswith("El juego se detuvo por un error.\n"), text)
            self.assertIn("\nQué pasó: netplay: the peer is gone\n", text)
            self.assertIn("\nVersión: v9.9 (Windows x86-64)\n", text)
            self.assertIn("\nCuándo: VBlank 1200, netplay on, pad 2\n", text)
            self.assertIn(f"\nInforme: {rep.name}\n", text)

    # (the crash report's own tests run once, in CrashReport)
    test_segv = test_bad_stack_pointer = test_host_thread_stack = test_other_signals = None


@unittest.skipUnless(SYMS.exists(), "build/port/ttt.syms not built (port/tools/build.py)")
class SymbolTable(unittest.TestCase):
    def test_names_and_addresses_only(self):
        """ttt.syms: "<host address> <PS2 address> <name>" lines in address order, the game's functions with the PS2
        address their name gives."""
        lines = SYMS.read_text().splitlines()
        self.assertGreater(len(lines), 1000)
        addrs = []
        for l in lines:
            self.assertRegex(l, r"^[0-9a-f]{8} [0-9a-f]{8} \S+$")
            addrs.append(int(l[:8], 16))
        self.assertEqual(addrs, sorted(addrs))
        m = [l for l in lines if l.endswith(" func_0035D790")]
        self.assertEqual(len(m), 1)
        self.assertEqual(m[0].split()[1], "0035d790")


if __name__ == "__main__":
    unittest.main()
