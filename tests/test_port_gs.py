"""The PC build's GS path (port/src/gs_core.c, gs_vif1.c, gs_vu1.c on vu_micro.c): DMA -> VIF1 (-> VU1) -> GIF -> GS
memory and the software reference rasteriser, checked on the built program build/port/ttt (made from your own SLUS_200.01 by port/tools/build.py).
Skipped when the program has not been built; the frame dump runs are also skipped without disc data. The frames are
written to a temporary directory and removed: they are pictures of the game and never belong in the repository."""

import re
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

from test_port_platform import EXE, ROOT, disc, run_ttt


def read_png(path):
    """(width, height, rows of RGB bytes) of an 8-bit RGB PNG with filter 0 rows, as the port writes them."""
    data = Path(path).read_bytes()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("not a PNG")
    pos, idat, width, height = 8, b"", 0, 0
    while pos < len(data):
        n, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + n]
        crc = struct.unpack(">I", data[pos + 8 + n:pos + 12 + n])[0]
        if zlib.crc32(kind + body) != crc:
            raise ValueError(f"bad CRC in {kind!r}")
        if kind == b"IHDR":
            width, height, depth, colour = struct.unpack(">IIBB", body[:10])
            if (depth, colour) != (8, 2):
                raise ValueError("not 8-bit RGB")
        elif kind == b"IDAT":
            idat += body
        pos += 12 + n
    raw = zlib.decompress(idat)
    stride = width * 3 + 1
    rows = [raw[y * stride + 1:(y + 1) * stride] for y in range(height)]
    if any(raw[y * stride] != 0 for y in range(height)):
        raise ValueError("unexpected row filter")
    return width, height, rows


@unittest.skipUnless(EXE.exists(), "build/port/ttt not built (port/tools/build.py)")
class GsSelfTest(unittest.TestCase):
    def test_gs(self):
        """GS memory swizzles (PSMCT32/24/16/16S, PSMT8/8H/4/4HL/4HH, the Z formats) against the GS's layout and
        between the per-pixel and the upload paths; a GIF PACKED packet on the GIF channel drawing a sprite (flat,
        textured through a CLUT, alpha blended, Z tested, scissored); the read circuits' PMODE merge (ALP or circuit 1
        alpha, SLBG, DISPLAY position); VIF1 UNPACK modes, STCYCL, masks and DIRECT."""
        r = run_ttt(TTT_SELFTEST="gs", TTT_FRAMES="1")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertNotIn("FAILED", r.stdout)
        self.assertIn("ttt: gs self-test OK", r.stdout)

    def test_queued_primitives_leave_out_only_unchanged_registers(self):
        """The GL back end's queued primitives (Cmd.same, T8): a primitive leaves out its Draw only while no register
        the Draw reads got a new value. Every such register written with a new value (both contexts, PRIM through
        PRMODE, TEX2, a CLUT load) makes the next primitive carry a Draw equal to one made afresh; the same value again,
        or a register the Draw does not read, keeps it left out; and after random writes over every register, a left
        out Draw always equals a fresh one."""
        r = run_ttt(TTT_SELFTEST="gs", TTT_FRAMES="1")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertNotIn("FAILED", r.stdout)
        m = re.search(r"ttt: gs self-test: same registers: (\d+) new values, (\d+) unchanged, (\d+) random writes", r.stdout)
        self.assertIsNotNone(m, r.stdout)
        self.assertGreaterEqual(int(m.group(1)), 40)
        self.assertGreaterEqual(int(m.group(2)), 40)
        self.assertGreaterEqual(int(m.group(3)), 10000)

    def test_unpack_fast_paths_match_the_general_loop(self):
        """VIF1 UNPACK's per-format fast paths (T13): every unmasked format, signed and unsigned, with STCYCL writing
        whole or skipping, short and 256-vector UNPACKs wrapping around the end of VU memory, random data over random
        memory, leave VU memory exactly as the general loop does."""
        r = run_ttt(TTT_SELFTEST="gs", TTT_FRAMES="1")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        m = re.search(r"ttt: gs self-test: unpack: 16 formats, (\d+) cases, (\d+) differ from the general loop", r.stdout)
        self.assertIsNotNone(m, r.stdout)
        self.assertEqual(int(m.group(1)), 16 * 2 * 6 * 3)
        self.assertEqual(int(m.group(2)), 0)

    def test_8_bit_uploads_by_columns_match_the_row_loop(self):
        """PSMT8 uploads four rows at a time, a 16 x 4 column per 64-byte store (T15): random buffers, widths,
        positions (aligned and not), heights, transfers split part way through and pages wrapping around the end of GS
        memory, over random GS memory, leave GS memory exactly as the pixel-at-a-time row loop does."""
        r = run_ttt(TTT_SELFTEST="gs", TTT_FRAMES="1")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        m = re.search(r"ttt: gs self-test: 8-bit uploads: (\d+) cases, (\d+) columns, (\d+) wrapping, (\d+) differ "
                      r"from the row loop", r.stdout)
        self.assertIsNotNone(m, r.stdout)
        self.assertEqual(int(m.group(1)), 400)
        self.assertGreater(int(m.group(2)), 2000)
        self.assertGreater(int(m.group(3)), 0)
        self.assertEqual(int(m.group(4)), 0)


@unittest.skipUnless(EXE.exists(), "build/port/ttt not built (port/tools/build.py)")
class Vu1SelfTest(unittest.TestCase):
    def test_vu1(self):
        """VU1 micro mode (port/src/vu_micro.c, gs_vu1.c) on hand-assembled programs sent through VIF1 (MPG, MSCAL,
        MSCNT): upper / lower pairing, branch and E-bit delay slots, Q and P latency, MAC and clipping flag delay,
        integer and EFU instructions, XTOP / XITOP through the double buffer, XGKICK to the GS (also across the end of
        VU memory), and no instruction left unimplemented."""
        r = run_ttt(TTT_SELFTEST="vu1")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertNotIn("FAILED", r.stdout)
        self.assertIn("ttt: vu1 self-test OK", r.stdout)

    def test_predecoded_interpreter_agrees_with_the_reference(self):
        """The predecoded interpreter (Vu_Run with a VuOp cache) and the one-step reference (Vu_RunRef) end random
        programs of every implemented instruction (dest masks, broadcasts, branches, flags, Q / P, XGKICK) in the same
        registers, memory, pipeline state and kicked packets; its 4-lane add / multiply / max / min agree with the
        scalar model on edge and random operands; rewriting micro memory is seen by the cache."""
        r = run_ttt(TTT_SELFTEST="vu1")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        m = re.search(r"ttt: vu fast: (\d+) random programs, (\d+) instructions, (\d+) differ; "
                      r"(\d+) lane operations, (\d+) differ", r.stdout)
        self.assertTrue(m, r.stdout[-2000:])
        self.assertGreaterEqual(int(m.group(1)), 2000)
        self.assertEqual(m.group(3), "0")
        self.assertGreaterEqual(int(m.group(4)), 1000000)
        self.assertEqual(m.group(5), "0")

    def test_programs_in_c_agree_with_the_interpreter_on_random_states(self):
        """old-hw-perf T5: every VU1 program of src/vu1/vu1.vsm in C (port/tools/vu1gen.py) is recognised in micro
        memory (and no more after one changed word), then runs from random states (registers, VU memory, results in
        flight, vf0 / vi0 out of place, settling on or off) from each of its entries, also handing over to the
        interpreter part way (a lowered step-count check, an exponent-255 value met in VU memory), and leaves the same
        registers, memory, pipeline state and kicked packets as the reference interpreter, the host's MXCSR as it was.
        release-0.1.6 R1: the programs' words come from the game's boot packet in the game data (the program holds
        none); without the disc the part is skipped and says so."""
        r = run_ttt(timeout=300, TTT_SELFTEST="vu1")
        self.assertEqual(r.returncode, 0, r.stdout[-3000:] + r.stderr[-3000:])
        if disc() is None:
            self.assertIn("ttt: vu1 native: self-test skipped: no game data", r.stdout)
            self.assertIn("ttt: vu1 self-test OK", r.stdout)
            self.skipTest("no disc data (TTT_DISC or iso/TEKKEN.BIN): the programs in C were not checked")
        self.assertNotIn("self-test skipped", r.stdout)
        m = re.search(r"ttt: vu1 native: (\d+) programs \((\d+) entries\) recognised; (\d+) random runs, (\d+) handed "
                      r"over to the interpreter, (\d+) on it \(vf0 / vi0\), (\d+) differ", r.stdout)
        self.assertTrue(m, r.stdout[-2000:])
        self.assertEqual(m.group(1), "15")
        self.assertEqual(m.group(2), "32")
        self.assertGreaterEqual(int(m.group(3)), 20000)
        self.assertGreater(int(m.group(4)), 0)
        self.assertGreater(int(m.group(5)), 0)
        self.assertEqual(m.group(6), "0")
        # old-hw-perf T12: edge values only in VU memory (the C programs hand over part way at their loads), Q on its
        # way with exponent 255 from each entry, and the host's MXCSR kept around the programs and inside XGKICK
        e = re.search(r"ttt: vu1 native: (\d+) runs with edge values in VU memory only \((\d+) handed over part way, "
                      r"(\d+) differ\), (\d+) with Q on its way at exponent 255 \((\d+) differ\), host MXCSR (\d+) kicks, "
                      r"(\d+) wrong", r.stdout)
        self.assertTrue(e, r.stdout[-2000:])
        self.assertGreaterEqual(int(e.group(1)), 20000)
        self.assertGreater(int(e.group(2)), 5000)
        self.assertEqual(e.group(3), "0")
        self.assertEqual(int(e.group(4)), 14 * 32)
        self.assertEqual(e.group(5), "0")
        self.assertGreater(int(e.group(6)), 0)
        self.assertEqual(e.group(7), "0")
        self.assertIn("ttt: vu1 self-test OK", r.stdout)

    def test_programs_in_c_skipped_without_game_data(self):
        """release-0.1.6 R1: without game data (an empty disc folder, no data file) the check of the programs in C is
        skipped with its reason, the rest of the VU1 self-test runs and passes."""
        with tempfile.TemporaryDirectory(prefix="ttt-nodata-") as tmp:
            r = run_ttt(timeout=300, TTT_SELFTEST="vu1", TTT_DISC=tmp, TTT_DATA=str(Path(tmp) / "none.dat"))
        self.assertEqual(r.returncode, 0, r.stdout[-3000:] + r.stderr[-3000:])
        self.assertIn("ttt: vu1 native: self-test skipped: no game data", r.stdout)
        self.assertNotIn("programs (", r.stdout)
        self.assertIn("ttt: vu fast: ", r.stdout)
        self.assertIn("ttt: vu1 self-test OK", r.stdout)


@unittest.skipUnless(EXE.exists(), "build/port/ttt not built (port/tools/build.py)")
@unittest.skipUnless(disc() is not None, "no disc data (TTT_DISC or iso/TEKKEN.BIN)")
class FrameDump(unittest.TestCase):
    FRAMES = 360
    EVERY = 60

    def test_dump_writes_the_displayed_frames_and_leaves_the_game_alone(self):
        """TTT_DUMP writes the displayed buffer every TTT_DUMP_EVERY VBlanks as PNG; the title screen has a picture
        (many colours); dumping does not change the game's state (the same hash as a run without it)."""
        with tempfile.TemporaryDirectory(prefix="ttt-gs-") as tmp:
            r = run_ttt(TTT_FRAMES=str(self.FRAMES), TTT_SEED="1", TTT_DUMP=tmp, TTT_DUMP_EVERY=str(self.EVERY))
            self.assertEqual(r.returncode, 0, r.stdout[-3000:] + r.stderr[-3000:])
            files = sorted(Path(tmp).glob("frame_*.png"))
            self.assertEqual([f.name for f in files],
                             [f"frame_{n:05d}.png" for n in range(self.EVERY, self.FRAMES + 1, self.EVERY)])
            colours = 0
            for f in files:
                w, h, rows = read_png(f)
                self.assertEqual((w, h), (640, 448))
                colours = max(colours, len({row[i:i + 3] for row in rows[::4] for i in range(0, len(row), 12)}))
            self.assertGreater(colours, 16, "every dumped frame is (nearly) one colour")
        plain = run_ttt(TTT_FRAMES=str(self.FRAMES), TTT_SEED="1")
        state = [re.search(r"ttt: state: .*", x.stdout) for x in (r, plain)]
        self.assertTrue(all(state), plain.stdout[-2000:])
        self.assertEqual(state[0].group(0), state[1].group(0))


@unittest.skipUnless(EXE.exists(), "build/port/ttt not built (port/tools/build.py)")
@unittest.skipUnless(disc() is not None, "no disc data (TTT_DISC or iso/TEKKEN.BIN)")
class Vu1Check(unittest.TestCase):
    FRAMES = 1200  # the demo fight draws its fighters through VU1 from about VBlank 1090

    def test_game_microcode_runs_the_same_on_both_interpreters(self):
        """TTT_VU_CHECK=1 runs every VU1 program of the game twice, on the reference interpreter (a copy of the unit)
        and on the predecoded one: the registers, VU memory, pipeline state and kicked packets agree, and the game's
        state is the same as without the check."""
        r = run_ttt(timeout=300, TTT_FRAMES=str(self.FRAMES), TTT_SEED="1", TTT_VU_CHECK="1")
        self.assertEqual(r.returncode, 0, r.stdout[-3000:] + r.stderr[-3000:])
        m = re.search(r"ttt: vu1 check: (\d+) runs, (\d+) differ", r.stdout)
        self.assertTrue(m, r.stdout[-2000:])
        self.assertGreater(int(m.group(1)), 10000)
        self.assertEqual(m.group(2), "0")
        native = re.search(r"ttt: vu1: (\d+) program runs in C \(on\), (\d+) on the interpreter", r.stdout)
        self.assertTrue(native, r.stdout[-2000:])
        self.assertGreater(int(native.group(1)), 10000)  # (the check compared those with the reference too)
        plain = run_ttt(timeout=300, TTT_FRAMES=str(self.FRAMES), TTT_SEED="1")
        state = [re.search(r"ttt: state: .*", x.stdout) for x in (r, plain)]
        self.assertTrue(all(state), plain.stdout[-2000:])
        self.assertEqual(state[0].group(0), state[1].group(0))

    def test_programs_in_c_by_default_and_the_same_game_without_them(self):
        """old-hw-perf T5: the VU1 programs run in C by default (reported), TTT_VU1_NATIVE=0 runs every program on the
        interpreter, and the game's state is the same both ways."""
        on = run_ttt(timeout=300, TTT_FRAMES=str(self.FRAMES), TTT_SEED="1")
        off = run_ttt(timeout=300, TTT_FRAMES=str(self.FRAMES), TTT_SEED="1", TTT_VU1_NATIVE="0")
        self.assertEqual(on.returncode, 0, on.stdout[-3000:] + on.stderr[-3000:])
        self.assertEqual(off.returncode, 0, off.stdout[-3000:] + off.stderr[-3000:])
        m = re.search(r"ttt: vu1: (\d+) program runs in C \(on\), (\d+) on the interpreter", on.stdout)
        self.assertTrue(m, on.stdout[-2000:])
        self.assertGreater(int(m.group(1)), 10000)
        self.assertRegex(off.stdout, r"ttt: vu1: 0 program runs in C \(off\), \d+ on the interpreter")
        state = [re.search(r"ttt: state: .*", x.stdout) for x in (on, off)]
        self.assertTrue(all(state), off.stdout[-2000:])
        self.assertEqual(state[0].group(0), state[1].group(0))

    def test_calls_report_runs_and_time_per_entry(self):
        """TTT_VU1_CALLS=1 lists the runs per entry and the time spent in the programs by entry (their sum), and
        changes nothing else."""
        r = run_ttt(timeout=300, TTT_FRAMES=str(self.FRAMES), TTT_SEED="1", TTT_VU1_CALLS="1")
        plain = run_ttt(timeout=300, TTT_FRAMES=str(self.FRAMES), TTT_SEED="1")
        self.assertEqual(r.returncode, 0, r.stdout[-3000:] + r.stderr[-3000:])
        entries = re.findall(r"ttt: vu1: entry 0x([0-9A-F]{3}): (\d+) runs$", r.stdout, re.M)
        self.assertIn("050", [e for e, _ in entries])
        m = re.search(r"ttt: vu1: (\d+) ms in programs:((?: 0x[0-9A-F]{3} \d+ ms)+)$", r.stdout, re.M)
        self.assertTrue(m, r.stdout[-2000:])
        times = re.findall(r"0x([0-9A-F]{3}) (\d+) ms", m.group(2))
        self.assertEqual([e for e, _ in times], [e for e, _ in entries])
        self.assertLessEqual(sum(int(t) for _, t in times), int(m.group(1)))
        self.assertNotIn("ms in programs", plain.stdout)
        state = [re.search(r"ttt: state: .*", x.stdout) for x in (r, plain)]
        self.assertEqual(state[0].group(0), state[1].group(0))


class Vu1Generator(unittest.TestCase):
    def test_generated_programs_are_current_and_deterministic(self):
        """port/src/vu1_native_inl.h is what port/tools/vu1gen.py makes from src/vu1/vu1.vsm (the build writes it when
        the listings change), every program translated, and generating twice gives the same bytes."""
        tool = [sys.executable, str(ROOT / "port/tools/vu1gen.py")]
        r = subprocess.run(tool + ["--check"], cwd=ROOT, capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        a, b = (subprocess.run(tool + ["--stdout"], cwd=ROOT, capture_output=True, text=True, check=True).stdout
                for _ in range(2))
        self.assertEqual(a, b)
        self.assertNotIn("left to the interpreter", a)
        self.assertEqual(len(re.findall(r"^static __attribute__\(\(noinline\)\) int n1_\w+\(", a, re.M)), 15)

    def test_mesh_program_maps_no_operand_and_queues_only_visible_flags(self):
        """old-hw-perf T12: the mesh program (most of the GS thread's time) uses its add / multiply operands as they
        are (the denormals-are-zero bit, values from outside checked for exponent 255 where they come in, N1_CHECK /
        the entry) instead of mapping each one (N1_IN), and keeps its MAC flags' results aside (N1_MP) to write only
        the last eight of each stretch into the queue (N1_MS) where it is read or control flow joins."""
        a = subprocess.run([sys.executable, str(ROOT / "port/tools/vu1gen.py"), "--stdout"], cwd=ROOT,
                           capture_output=True, text=True, check=True).stdout
        mesh = a[a.index("int n1_mesh("):]
        mesh = mesh[:mesh.index("\n}\n")]
        self.assertEqual(mesh.count("N1_IN("), 0)
        self.assertEqual(mesh.count("N1_MAC("), 0)
        self.assertGreaterEqual(mesh.count("N1_MP("), 150)
        self.assertIn("N1_CHECK(", mesh)
        flushes = re.findall(r"((?:N1_MS\(\d+, \d+, \d+, \d+\); )*)N1_MF\((\d+)\)", mesh)
        self.assertTrue(flushes)
        for stores, n in flushes:
            self.assertEqual(stores.count("N1_MS("), min(int(n), 8), stores)
        self.assertGreater(max(int(n) for _, n in flushes), 8)  # (a stretch whose earlier entries are never written)


def game_executable():
    """The game's SLUS_200.01 on this machine (the disc directory, else build/), or None."""
    d = disc()
    for p in ([d / "SLUS_200.01"] if d is not None and d.is_dir() else []) + [ROOT / "build/SLUS_200.01"]:
        if p.is_file():
            return p
    return None


class NoGameVuWords(unittest.TestCase):
    VUDATA = (0x1B6F00, 0x1BC810)  # .vudata (0x4F5F00): the VU0 packets and the VU1 boot packet D_004F7A00
    BOOT = 0x1B8A00 - 0x1B6F00     # the boot packet's DMA tag in it

    def test_programs_hold_no_window_of_the_vu_microcode(self):
        """release-0.1.6 R1: the programs carry none of the game's VU microcode (the release content check refuses
        an archive whose program holds the game's bytes): no 64-byte window of .vudata (the VU1 boot packet, the VU0
        packets), at every 16 bytes, is in build/port/ttt or build/port-win64/ttt.exe. Skipped without the game's
        executable or a built program."""
        slus = game_executable()
        if slus is None:
            self.skipTest("no SLUS_200.01 (TTT_DISC, iso/ or build/)")
        vudata = slus.read_bytes()[self.VUDATA[0]:self.VUDATA[1]]
        self.assertEqual(vudata[self.BOOT:self.BOOT + 4], bytes.fromhex("01000010"))  # DMA tag cnt, 1 quadword
        windows = [vudata[i:i + 64] for i in range(0, len(vudata) - 63, 16) if len(set(vudata[i:i + 64])) >= 16]
        self.assertGreater(len(windows), 1000)
        programs = [p for p in (EXE, ROOT / "build/port-win64/ttt.exe") if p.exists()]
        if not programs:
            self.skipTest("no program built")
        for prog in programs:
            data = prog.read_bytes()
            found = [i for i, w in enumerate(windows) if w in data]
            self.assertEqual(found, [], f"{prog.relative_to(ROOT)} holds {len(found)} of {len(windows)} windows")


@unittest.skipUnless(EXE.exists(), "build/port/ttt not built (port/tools/build.py)")
@unittest.skipUnless(disc() is not None, "no disc data (TTT_DISC or iso/TEKKEN.BIN)")
class Vu0Native(unittest.TestCase):
    FRAMES = 900  # the scripted way to the fight (tests/test_port_input.py): its fighters are skinned from about 830

    def test_programs_in_c_agree_with_the_interpreter_on_random_states(self):
        """TTT_SELFTEST=vu0 (T31): the game's two VIF0 packets from the game data, each program recognised in micro
        memory (and skin_specular not after one changed word); then each C program and the interpreter run from the
        same random states (edge operands, one to four bones, every branch, results in flight in the pipeline) and
        leave the same bytes."""
        r = run_ttt(TTT_SELFTEST="vu0")
        self.assertEqual(r.returncode, 0, r.stdout[-3000:] + r.stderr[-3000:])
        self.assertIn("ttt: vu0 self-test OK", r.stdout)
        m = re.search(r"ttt: vu0 native: (\d+) random runs, (\d+) with exponent-255 operands, (\d+) differ", r.stdout)
        self.assertTrue(m, r.stdout[-2000:])
        self.assertGreaterEqual(int(m.group(1)), 100000)
        self.assertGreater(int(m.group(2)), 0)
        self.assertEqual(m.group(3), "0")
        # old-hw-perf T14: a run across the step count's wrap-around can leave MAC flags' entries that never arrive;
        # skin_hide after it must still match the interpreter (Vu0_RunNative: n0_macq_late)
        m = re.search(r"ttt: vu0 self-test: across the wrap-around then skin_hide: (\d+) runs, (\d+) differ", r.stdout)
        self.assertTrue(m, r.stdout[-2000:])
        self.assertGreaterEqual(int(m.group(1)), 20000)
        self.assertEqual(m.group(2), "0")

    def test_game_runs_the_same_with_and_without_the_programs_in_c(self):
        """TTT_VU0_CHECK=1 runs every VU0 program the game starts in C and on the interpreter (from a copy of the
        unit): the same registers, data memory and pipeline, byte for byte; and the game's state equals the run with
        TTT_VU0_NATIVE=0 (the interpreter only)."""
        from test_port_input import TO_THE_FIGHT, stream
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "in.txt"
            p.write_text(stream(*TO_THE_FIGHT))
            env = dict(TTT_FRAMES=str(self.FRAMES), TTT_SEED="1", TTT_INPUT_PLAY=str(p), TTT_AUDIO="0")
            r = run_ttt(timeout=600, TTT_VU0_CHECK="1", **env)
            off = run_ttt(timeout=600, TTT_VU0_NATIVE="0", **env)
        self.assertEqual(r.returncode, 0, r.stdout[-3000:] + r.stderr[-3000:])
        m = re.search(r"ttt: vu0 check: (\d+) runs, (\d+) differ", r.stdout)
        self.assertTrue(m, r.stdout[-2000:])
        self.assertGreater(int(m.group(1)), 100000)
        self.assertEqual(m.group(2), "0")
        self.assertRegex(r.stdout, r"ttt: vu0: \d+ program runs, \d+ in C \(on\)")
        self.assertRegex(off.stdout, r"ttt: vu0: \d+ program runs, 0 in C \(off\)")
        state = [re.search(r"ttt: state: .*", x.stdout) for x in (r, off)]
        self.assertTrue(all(state), off.stdout[-2000:])
        self.assertEqual(state[0].group(0), state[1].group(0))


@unittest.skipUnless(EXE.exists(), "build/port/ttt not built (port/tools/build.py)")
@unittest.skipUnless(disc() is not None, "no disc data (TTT_DISC or iso/TEKKEN.BIN)")
class RasterThreads(unittest.TestCase):
    FRAMES = 420
    EVERY = 30

    def test_raster_threads_draw_the_same_frames(self):
        """TTT_GS_THREADS=n splits the drawing between n workers (gs_core.c): the frames, the report and the state
        hash are the same as drawing on the game's thread alone (TTT_GS_THREADS=0)."""
        runs = []
        for n in ("0", "4"):
            with tempfile.TemporaryDirectory(prefix="ttt-gs-") as tmp:
                r = run_ttt(timeout=300, TTT_FRAMES=str(self.FRAMES), TTT_SEED="1", TTT_DUMP=tmp, TTT_DUMP_EVERY=str(self.EVERY),
                            TTT_GS_THREADS=n)
                self.assertEqual(r.returncode, 0, r.stdout[-3000:] + r.stderr[-3000:])
                frames = {f.name: f.read_bytes() for f in sorted(Path(tmp).glob("frame_*.png"))}
                runs.append((frames, [l for l in r.stdout.splitlines() if l.startswith("ttt: ")]))
        self.assertEqual(len(runs[0][0]), self.FRAMES // self.EVERY)
        self.assertEqual(sorted(runs[0][0]), sorted(runs[1][0]))
        for name in runs[0][0]:
            self.assertEqual(runs[0][0][name], runs[1][0][name], name)
        self.assertEqual(runs[0][1], runs[1][1])


def row_profile(path):
    """The mean of each row of a dumped picture, averaged over two rows (the doubled lines of interlaced frame mode)."""
    w, h, rows = read_png(path)
    r = [sum(row) / len(row) for row in rows]
    return [(r[y] + r[y + 1]) / 2 for y in range(h - 1)]


def vertical_shift(a, b, most=2.0, step=0.125):
    """The vertical shift s (in rows, a multiple of step within +-most) for which b(y + s), linearly interpolated, is
    closest to a(y) on average: how far the content of picture b moved from picture a."""
    best = None
    for i in range(int(2 * most / step) + 1):
        s, err = -most + i * step, 0.0
        for y in range(16, len(a) - 16):
            k, f = int(y + s), y + s - int(y + s)
            err += abs(a[y] - (b[k] * (1 - f) + b[k + 1] * f))
        if best is None or err < best[1]:
            best = (s, err)
    return best[0]


@unittest.skipUnless(EXE.exists(), "build/port/ttt not built (port/tools/build.py)")
@unittest.skipUnless(disc() is not None, "no disc data (TTT_DISC or iso/TEKKEN.BIN)")
class FieldPlacement(unittest.TestCase):
    """docs/port/video.md, Field placement: the game's flicker filter makes each field's 224-line picture from the even
    or the odd lines of its frame, and the odd field is shown one raster line lower, as a TV does. Consecutive VBlank
    pictures of the main menu (the scripted run of test_port_input.py, VBlanks 290-330) stay in place: before the fix
    the picture moved 0.75-1.25 rows up and down at every VBlank (the content of the odd lines one line higher), now
    at most 0.5 (what remains is the filter's own difference between the fields, about 0.25). The pictures are written
    to a temporary directory and removed. Software renderer about 15 s, the GL one in a hidden window about 10 s."""

    FROM, TO = 290, 330

    def shifts(self, out):
        prev, shifts = None, []
        for v in range(self.FROM, self.TO + 1):
            p = row_profile(Path(out) / f"frame_{v:05d}.png")
            if prev is not None:
                shifts.append(vertical_shift(prev, p))
            prev = p
        return shifts

    def run_menu(self, d, **env):
        from test_port_input import TO_THE_FIGHT, stream
        p = Path(d) / "in.txt"
        p.write_text(stream(*TO_THE_FIGHT))
        out = Path(d) / "dump"
        out.mkdir()
        r = run_ttt(timeout=600, TTT_FRAMES=str(self.TO), TTT_SEED="1", TTT_INPUT_PLAY=str(p), TTT_DUMP=str(out),
                    TTT_DUMP_EVERY="1", TTT_DUMP_FROM=str(self.FROM), **env)
        self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
        return r, out

    def check(self, shifts):
        self.assertEqual(len(shifts), self.TO - self.FROM)
        self.assertLessEqual(max(abs(s) for s in shifts), 0.5, shifts)

    def test_software(self):
        with tempfile.TemporaryDirectory(prefix="ttt-field-") as d:
            _, out = self.run_menu(d)
            self.check(self.shifts(out))

    def test_gl_with_and_without_the_flicker_filter(self):
        """Without the filter (video.deflicker 0) the frame itself is shown, the same in both fields: no shift."""
        from test_port_window import NO_SDL, SDL_LIBS
        if not any(p.exists() for p in SDL_LIBS):
            self.skipTest("no SDL3 for the program's word size")
        gl = dict(TTT_WINDOW="1", TTT_WINDOW_HIDDEN="1", TTT_RENDERER="gl", TTT_AUDIO="0", TTT_VSYNC="0",
                  SDL_VIDEO_DRIVER="offscreen")
        for deflicker in ("1", "0"):
            with tempfile.TemporaryDirectory(prefix="ttt-field-") as d:
                r, out = self.run_menu(d, TTT_DEFLICKER=deflicker, **gl)
                if "OpenGL renderer" not in r.stdout:
                    self.skipTest("no OpenGL 3.3 context here: " + r.stdout[-500:])
                shifts = self.shifts(out)
                self.check(shifts)
                if deflicker == "0":
                    self.assertEqual(set(shifts), {0.0}, shifts)


if __name__ == "__main__":
    unittest.main()
