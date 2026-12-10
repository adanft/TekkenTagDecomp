"""The PC build's GL back end and GS threads (T30 batch 4), checked on the built program build/port/ttt (made from your
own SLUS_200.01 by port/tools/build.py): the GL back end's batching and hazard rules on made-up primitives
(TTT_SELFTEST=gl, no GL context needed), the two GS threads against one and none, and the TTT_TIME_FROM measurement;
the video options of T37 (internal resolution, widescreen, the game's flicker filter, low latency) in a hidden window.
Texture packs (T39): dumps named as PCSX2 names them, replacements drawn instead, in a hidden window. Skipped when the
program has not been built; the game runs are also skipped without disc data."""

import os
import re
import struct
import tempfile
import unittest
import zlib
from pathlib import Path

from test_port_platform import EXE, disc, run_ttt
from test_port_window import NO_SDL, SDL_LIBS, png_rgb


def state(r):
    m = re.search(r"ttt: state: .*", r.stdout)
    return m.group(0) if m else None


@unittest.skipUnless(EXE.exists(), "build/port/ttt not built (port/tools/build.py)")
class GlSelfTest(unittest.TestCase):
    def test_gl_rules(self):
        """The alpha test's outcome over a primitive's alpha range (CLUT rows, TEXA, TFX / TCC, Gouraud), the depth write
        a repeated pass may share, the texels a UV sprite or triangle reads (nearest / bilinear, the sprite's right edge,
        CLAMP / REPEAT) and the CLUT halves a load or read touches: pure rules of gs_hw.c, no GL context."""
        r = run_ttt(TTT_SELFTEST="gl", TTT_FRAMES="1")
        self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
        self.assertIn("ttt: gl self-test OK", r.stdout)

    def test_texture_pack_names(self):
        """PCSX2's texture names (T39) on a made-up GS memory: the stored blocks of a PSMCT32 texture in block-grid
        order, the expanded texels of a small one and of a CLAMP region, TEXA in the bits, the CLUT's hash; names read
        back from file names, malformed ones refused (no GL context, no files)."""
        r = run_ttt(TTT_SELFTEST="texpack", TTT_FRAMES="1")
        self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
        self.assertIn("ttt: texpack self-test OK", r.stdout)


@unittest.skipUnless(EXE.exists(), "build/port/ttt not built (port/tools/build.py)")
@unittest.skipUnless(disc() is not None, "no disc data (TTT_DISC or iso/TEKKEN.BIN)")
class GsThreads(unittest.TestCase):
    def test_two_gs_threads_change_nothing(self):
        """VIF1 / VU1 and the GIF / GS front end on two threads (TTT_GS_ASYNC=2) give the same state and
        the same pictures as one GS thread (1) and none (0), through the title, the menu and the attract cycle's
        loading."""
        with tempfile.TemporaryDirectory() as d:
            runs = []
            for on in ("0", "1", "2"):
                out = Path(d) / on
                out.mkdir()
                r = run_ttt(TTT_FRAMES="760", TTT_SEED="1", TTT_GS_ASYNC=on, TTT_DUMP=str(out), TTT_DUMP_EVERY="95")
                self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
                runs.append((r, out))
            self.assertIsNotNone(state(runs[0][0]))
            names = sorted(p.name for p in runs[0][1].iterdir())
            self.assertEqual(len(names), 8)
            for r, out in runs[1:]:
                self.assertEqual(state(r), state(runs[0][0]))
                self.assertEqual(names, sorted(p.name for p in out.iterdir()))
                for name in names:
                    self.assertEqual((out / name).read_bytes(), (runs[0][1] / name).read_bytes(), name)

    def test_time_from(self):
        """TTT_TIME_FROM=<vblank> reports the host time from that VBlank to the end of the run, the GS path drained at
        both ends (with TTT_GS_STATS also each thread's CPU time over it), and changes nothing else."""
        timed = run_ttt(TTT_FRAMES="200", TTT_SEED="1", TTT_TIME_FROM="100")
        stats = run_ttt(TTT_FRAMES="200", TTT_SEED="1", TTT_TIME_FROM="100", TTT_GS_STATS="1")
        plain = run_ttt(TTT_FRAMES="200", TTT_SEED="1")
        self.assertEqual(timed.returncode, 0, timed.stdout[-2000:] + timed.stderr[-2000:])
        self.assertRegex(timed.stdout, r"ttt: time: vblanks 100-200 in \d+ ms")
        self.assertNotIn("ttt: time: CPU", timed.stdout)
        self.assertRegex(stats.stdout, r"ttt: time: CPU over those VBlanks: game thread \d+ ms, GS thread \d+ ms, "
                                       r"GIF thread \d+ ms, window thread \d+ ms; process \d+ ms")
        self.assertEqual(state(stats), state(plain))
        self.assertNotIn("ttt: time:", plain.stdout)
        self.assertEqual(state(timed), state(plain))



def gl_run(d, name, frames="301", every="150", **env):
    """A run with the GL back end in a hidden window (SDL's offscreen driver), dumps into d/name."""
    out = Path(d) / name
    out.mkdir()
    r = run_ttt(timeout=600, TTT_FRAMES=frames, TTT_SEED="1", TTT_WINDOW="1", TTT_WINDOW_HIDDEN="1", TTT_RENDERER="gl",
                TTT_AUDIO="0", TTT_VSYNC="0", SDL_VIDEO_DRIVER="offscreen", TTT_DUMP=str(out), TTT_DUMP_EVERY=every, **env)
    return r, out


def downscaled(w, h, px, k):
    """A k x k box filter of an RGB picture (w x h, k divides both)."""
    out = bytearray((w // k) * (h // k) * 3)
    for y in range(h // k):
        for x in range(w // k):
            for c in range(3):
                t = 0
                for dy in range(k):
                    row = ((y * k + dy) * w + x * k) * 3 + c
                    t += sum(px[row + dx * 3] for dx in range(k))
                out[(y * (w // k) + x) * 3 + c] = (t + k * k // 2) // (k * k)
    return bytes(out)


def mean_diff(a, b):
    return sum(abs(x - y) for x, y in zip(a, b)) / len(a)


@unittest.skipUnless(EXE.exists(), "build/port/ttt not built (port/tools/build.py)")
@unittest.skipUnless(disc() is not None, "no disc data (TTT_DISC or iso/TEKKEN.BIN)")
@unittest.skipUnless(any(p.exists() for p in SDL_LIBS), NO_SDL)
class Video(unittest.TestCase):
    """T37 (docs/port/video.md) on the title and the main menu (VBlanks 150 and 300)."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.d = self.tmp.name

    def tearDown(self):
        self.tmp.cleanup()

    def run_gl(self, name, **env):
        r, out = gl_run(self.d, name, **env)
        self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
        self.assertNotIn("OpenGL back end: shader:", r.stdout, r.stdout[-2000:])
        if "OpenGL renderer" not in r.stdout:
            self.skipTest("no OpenGL 3.3 context here: " + r.stdout[-500:])
        return r, out

    def test_internal_resolution(self):
        """2x and 4x: pictures twice and four times as wide and high whose content is the 1x picture's: the title's
        k x k box-filtered within 2 levels on average; the menu's (textures minified from finer ones: the 1x picture
        aliases what the finer one resolves) compared over 8 x 8 blocks of the 1x picture. The game's state does not
        change."""
        one, d1 = self.run_gl("x1")
        for k in (2, 4):
            r, dk = self.run_gl(f"x{k}", TTT_RESOLUTION=str(k))
            self.assertEqual(state(r), state(one))
            self.assertIn(f"ttt: gl: video {k}x, margin 0", r.stdout)
            for name, n, limit in (("frame_00150.png", 1, 2.0), ("frame_00300.png", 8, 8.0)):
                w, h, a = png_rgb(d1 / name)
                wk, hk, b = png_rgb(dk / name)
                self.assertEqual((wk, hk), (w * k, h * k), name)
                self.assertLess(mean_diff(downscaled(w, h, a, n) if n > 1 else a, downscaled(wk, hk, b, k * n)), limit, f"{k}x {name}")

    def test_widescreen(self):
        """16:9 and 21:9 by a wider camera: the pictures stay 640 x 448 (the window shows them stretched to the aspect)
        and the menus' 2D comes back to its shape, squeezed toward the middle by 640 * 9 / (448 * 16 or 21): the
        middle of a 2D screen is the 4:3 picture squeezed, its sides are black."""
        four, d4 = self.run_gl("a43")
        for aspect, num in (("16:9", 16), ("21:9", 21)):
            r, dw = self.run_gl(aspect.replace(":", "_"), TTT_ASPECT=aspect)
            s = 640 * 9 / (448 * num)
            half = int(320 * s)
            for name in ("frame_00150.png", "frame_00300.png"):
                w, h, a = png_rgb(d4 / name)
                ww, hh, b = png_rgb(dw / name)
                self.assertEqual((ww, hh), (640, 448), name)
                cols = range(320 - half + 2, 320 + half - 2)
                mid = b"".join(b[(y * ww + x) * 3:(y * ww + x + 1) * 3] for y in range(hh) for x in cols)
                want = b"".join(a[(y * w + int(320 + (x + 0.5 - 320) / s)) * 3:][:3] for y in range(h) for x in cols)
                self.assertLess(mean_diff(want, mid), 12.0, f"{aspect} {name}")
                left = b"".join(b[y * ww * 3:(y * ww + 320 - half - 2) * 3] for y in range(hh))
                self.assertLess(sum(left) / len(left), 8.0, f"{aspect} {name}: the title and menu have black sides")

    def test_flicker_filter_and_low_latency(self):
        """Without the game's flicker filter the picture is its frame before the half-height copy (sharper: not the
        same picture); low latency (its frames' snapshots at 1x) changes no picture; same state."""
        on, d1 = self.run_gl("on")
        off, d0 = self.run_gl("off", TTT_DEFLICKER="0")
        ll, dl = self.run_gl("ll", TTT_LOW_LATENCY="1")
        self.assertEqual(state(off), state(on))
        self.assertEqual(state(ll), state(on))
        self.assertIn("flicker filter off", off.stdout)
        self.assertIn("low latency on", ll.stdout)
        w, h, a = png_rgb(d1 / "frame_00300.png")
        w0, h0, b = png_rgb(d0 / "frame_00300.png")
        self.assertEqual((w0, h0), (w, h))
        self.assertGreater(mean_diff(a, b), 0.5)
        for name in ("frame_00150.png", "frame_00300.png"):
            self.assertEqual((dl / name).read_bytes(), (d1 / name).read_bytes(), name)

    def test_submission_report(self):
        """The report says what started each batch (their sum less the merged ones is the batch count) and ended each
        flush, and the time spent in flushes; TTT_GL_TIMER=1 adds the GPU time per VBlank picture. Neither it nor the
        batching of old hardware (merged blends, TTT_GS_MERGE; depth kept by the last 64 depth writers, TTT_GS_ZSET)
        nor the texture cache's textures in targets' pages (TTT_GS_TEXTARGET) changes a picture or the state; the batching
        makes fewer batches."""
        plain, d0 = self.run_gl("plain", TTT_PACE_FROM="100")
        timed, d1 = self.run_gl("timed", TTT_PACE_FROM="100", TTT_GL_TIMER="1")
        old, d2 = self.run_gl("old", TTT_PACE_FROM="100", TTT_GS_MERGE="0", TTT_GS_ZSET="1", TTT_GS_TEXTARGET="0")
        self.assertEqual(state(timed), state(plain))
        self.assertEqual(state(old), state(plain))
        for name in ("frame_00150.png", "frame_00300.png"):
            self.assertEqual((d1 / name).read_bytes(), (d0 / name).read_bytes(), name)
            self.assertEqual((d2 / name).read_bytes(), (d0 / name).read_bytes(), name)
        counts = {}
        for r in (plain, timed, old):
            batches = int(re.search(r"ttt: gl: \d+ draw calls in (\d+) batches", r.stdout).group(1))
            m = re.search(r"ttt: gl: batches started: (.*); (\d+) merged \(TTT_GS_MERGE (on|off)\)", r.stdout)
            self.assertIsNotNone(m, r.stdout[-2000:])
            started = sum(int(n) for n in re.findall(r" (\d+)", m.group(1)))
            joined = re.search(r"pieces drawn key by key \((\d+) batches fewer\)", r.stdout)
            self.assertIsNotNone(joined, m.group(0))
            self.assertEqual(started - int(m.group(2)) - int(joined.group(1)), batches, m.group(0))
            self.assertEqual(m.group(3), "off" if r is old else "on")
            self.assertRegex(r.stdout, r"ttt: gl: between batches: \d+ program changes, \d+ blend changes")
            self.assertRegex(r.stdout, r"ttt: gl: window thread per VBlank picture from VBlank 100: CPU \d+\.\d\d ms; flushes "
                                       r"\d+\.\d\d, resolves \d+\.\d\d, uploads \d+\.\d\d, copies \d+\.\d\d, CLUT loads "
                                       r"\d+\.\d\d, pictures \d+\.\d\d ms \(swap \d+\.\d\d\); primitives and the rest "
                                       r"\d+\.\d\d ms; waiting for commands \d+\.\d\d ms")
            counts[id(r)] = batches
            # the texture cache also serves textures in a target's pages (decoded again after a resolve of them) unless
            # a target is drawing those pages (TTT_GS_TEXTARGET, 1 by default; 0 reads them from GS memory as before):
            # the decodes in targets' pages are among all the decodes
            t = re.search(r"ttt: gl: texture cache: on, targets' pages (\d), (\d+) decodes \((\d+) texels; in targets' "
                          r"pages (\d+), (\d+) texels\), \d+ hits, \d+ read from GS memory \(pages a target draws, or too "
                          r"large\), \d+ atlas resets; checked \d+ batches, \d+ differing pixels", r.stdout)
            self.assertIsNotNone(t, r.stdout[-2000:])
            self.assertEqual(t.group(1), "0" if r is old else "1", t.group(0))
            self.assertLessEqual(int(t.group(4)), int(t.group(2)), t.group(0))
            self.assertLessEqual(int(t.group(5)), int(t.group(3)), t.group(0))
            if r is old:
                self.assertEqual((t.group(4), t.group(5)), ("0", "0"), t.group(0))
        self.assertLess(counts[id(plain)], counts[id(old)])
        # TTT_GS_TEXTARGET=2 also caches a finished target read while another one is drawn (an entry of its rectangle):
        # same pictures and state, and no cached texel differs from GS memory's (TTT_GS_TEXCHECK); each CLUT row found
        # by its CLUT entries (T15) is the row its colours give (TTT_GS_PALCHECK)
        narrow, d3 = self.run_gl("narrow", TTT_PACE_FROM="100", TTT_GS_TEXTARGET="2", TTT_GS_TEXCHECK="1",
                                 TTT_GS_PALCHECK="1")
        self.assertEqual(state(narrow), state(plain))
        for name in ("frame_00150.png", "frame_00300.png"):
            self.assertEqual((d3 / name).read_bytes(), (d0 / name).read_bytes(), name)
        self.assertRegex(narrow.stdout, r"ttt: gl: texture cache: on, targets' pages 2, .*checked [1-9]\d* batches, "
                                        r"0 differing pixels")
        p = re.search(r"ttt: gl: CLUT rows: (\d+) found by their CLUT entries; checked by their colours (\d+), another row "
                      r"(\d+)", narrow.stdout)
        self.assertIsNotNone(p, narrow.stdout[-2000:])
        self.assertGreater(int(p.group(2)), 0, p.group(0))
        self.assertEqual(p.group(1), p.group(2), p.group(0))
        self.assertEqual(p.group(3), "0", p.group(0))
        for r in (plain, timed):
            f = re.search(r"ttt: gl: (\d+) flushes: (.*); from VBlank 100: \d+\.\d\d ms in flushes per VBlank picture "
                          r"\(\d+\.\d\d uploading, \d+\.\d\d of it grouping, \d+\.\d\d in draw calls, \d+\.\d\d in mask changes\)", r.stdout)
            self.assertIsNotNone(f, r.stdout[-2000:])
            self.assertEqual(sum(int(n) for n in re.findall(r" (\d+)", f.group(2))), int(f.group(1)), f.group(0))
            self.assertGreater(int(f.group(1)), 0)
        self.assertNotIn("GPU time", plain.stdout)
        g = re.search(r"ttt: gl: GPU time per VBlank picture from VBlank 100: (\d+) measured, (\d+) dropped, "
                      r"mean \d+\.\d\d ms, max \d+\.\d\d ms, \d+ over 16\.7 ms", timed.stdout)
        self.assertIsNotNone(g, timed.stdout[-2000:])
        self.assertGreater(int(g.group(1)), 0)

    def test_gpu_time_by_kind(self):
        """TTT_GL_TIMER=2 splits the GPU time of each VBlank picture by kind of work (draw calls, GS memory uploads, CLUT
        work, resolves, target loads, snapshots, texture decodes, read backs, pictures, the window), and the draw calls'
        share by class (blending, depth, texture source, alpha test), each split adding up to its whole; the picture's
        whole GPU time is still reported. Without it neither line appears. It only measures: the same pictures, the same
        draw calls, the same state."""
        plain, d0 = self.run_gl("plain", TTT_PACE_FROM="100")
        kinds, d1 = self.run_gl("kinds", TTT_PACE_FROM="100", TTT_GL_TIMER="2")
        self.assertEqual(state(kinds), state(plain))
        for name in ("frame_00150.png", "frame_00300.png"):
            self.assertEqual((d1 / name).read_bytes(), (d0 / name).read_bytes(), name)
        calls = r"ttt: gl: \d+ draw calls in \d+ batches"
        self.assertEqual(re.search(calls, kinds.stdout).group(0), re.search(calls, plain.stdout).group(0))
        self.assertNotIn("GPU time", plain.stdout)
        self.assertRegex(kinds.stdout, r"ttt: gl: GPU time per VBlank picture from VBlank 100: [1-9]\d* measured")
        k = re.search(r"ttt: gl: GPU time per VBlank picture by kind from VBlank 100: ([1-9]\d*) pictures, ([1-9]\d*) spans "
                      r"\((\d+) dropped, an empty one \d+\.\d\d\d ms\), (\d+\.\d\d) ms measured; (.*)", kinds.stdout)
        self.assertIsNotNone(k, kinds.stdout[-3000:])
        entries = re.findall(r"([a-zA-Z ]+?) (\d+\.\d\d) ms (\d+\.\d)% \d+ spans(?:, |$)", k.group(5))
        names = [e[0] for e in entries]
        self.assertEqual(names, ["draw calls", "GS memory uploads", "CLUT rows", "CLUT on the GPU", "resolves", "target loads",
                                 "snapshots", "texture decodes", "read backs", "pictures", "window"], k.group(0))
        measured = float(k.group(4))
        self.assertAlmostEqual(sum(float(e[1]) for e in entries), measured, delta=0.01 * len(entries))
        self.assertAlmostEqual(sum(float(e[2]) for e in entries), 100.0, delta=0.1 * len(entries))
        draws = float(entries[0][1])
        self.assertGreater(draws, 0.0)
        c = re.search(r"ttt: gl: GPU time per VBlank picture of draw calls by class from VBlank 100 \(ms, share of the draw "
                      r"calls, GL primitives, GS pixels covered\): (.*)", kinds.stdout)
        self.assertIsNotNone(c, kinds.stdout[-3000:])
        groups = dict(g.split(": ", 1) for g in c.group(1).split("; "))
        self.assertEqual(list(groups), ["blending", "depth", "texture", "alpha test", "top"], c.group(0))
        expect = {"blending": ["opaque", "blended", "two-output blended"], "depth": ["off", "test", "test and write"],
                  "texture": ["none", "texture cache", "CLUT from GS memory", "colour from GS memory", "snapshot",
                              "replacement", "mixed"], "alpha test": ["no test", "discard", "two passes"]}
        prims = None
        for g, want in expect.items():
            e = re.findall(r"([a-zA-Z -]+?) (\d+\.\d\d) ms (\d+\.\d)% (\d+) prims (\d+) px(?:, |$)", groups[g])
            self.assertEqual([x[0] for x in e], want, groups[g])
            self.assertAlmostEqual(sum(float(x[1]) for x in e), draws, delta=0.01 * len(e), msg=groups[g])
            n = sum(int(x[3]) for x in e)
            self.assertGreater(n, 0, groups[g])
            if prims is not None:  # the same primitives in each split (means per picture, each rounded down)
                self.assertAlmostEqual(n, prims, delta=len(e), msg=groups[g])
            prims = n
        self.assertRegex(groups["top"], r"^[a-zA-Z -]+/[a-zA-Z -]+/[a-zA-Z -]+/[a-zA-Z -]+ \d+\.\d\d ms \d+\.\d%")

    def test_texture_uploads_through_the_pixel_buffer_ring(self):
        """Texture uploads go through the pixel buffer ring by default (TTT_GL_PBO=0: from the CPU's memory, as
        before): the report counts them, and the pictures and the state are the same either way."""
        ring, d1 = self.run_gl("ring")
        plain, d0 = self.run_gl("plain", TTT_GL_PBO="0")
        up = r"ttt: gl: texture uploads: (\d+) through the pixel buffer ring, (\d+) from memory \(TTT_GL_PBO (on|off)\)"
        a, b = re.search(up, ring.stdout), re.search(up, plain.stdout)
        self.assertTrue(a and b, ring.stdout[-2000:])
        self.assertEqual((a.group(3), b.group(3)), ("on", "off"))
        self.assertGreater(int(a.group(1)), 0)
        self.assertEqual(a.group(2), "0")
        self.assertEqual((b.group(1), b.group(2)), ("0", a.group(1)))
        self.assertEqual(state(ring), state(plain))
        for name in ("frame_00150.png", "frame_00300.png"):
            self.assertEqual((d1 / name).read_bytes(), (d0 / name).read_bytes(), name)

    def test_vsync_adaptive_by_default(self):
        """V-sync is adaptive by default (a late picture does not wait for the next refresh), plain v-sync where the
        driver cannot (or with TTT_VSYNC_ADAPTIVE=0), off with TTT_VSYNC=0; the game is the same."""
        env = dict(TTT_FRAMES="120", TTT_SEED="1", TTT_WINDOW="1", TTT_WINDOW_HIDDEN="1", TTT_RENDERER="gl",
                   TTT_AUDIO="0", SDL_VIDEO_DRIVER="offscreen")
        runs = {k: run_ttt(timeout=300, **env, **v) for k, v in (("adaptive", {}), ("plain", {"TTT_VSYNC_ADAPTIVE": "0"}),
                                                                ("off", {"TTT_VSYNC": "0"}))}
        for r in runs.values():
            self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
        if "OpenGL renderer" not in runs["off"].stdout:
            self.skipTest("no OpenGL 3.3 context here")
        self.assertRegex(runs["adaptive"].stdout, r"ttt: window: v-sync (adaptive|on \(adaptive not supported here\))\n")
        self.assertIn("ttt: window: v-sync on\n", runs["plain"].stdout)
        self.assertIn("ttt: window: v-sync off\n", runs["off"].stdout)
        self.assertEqual(state(runs["adaptive"]), state(runs["off"]))

    def test_one_gs_thread_by_default(self):
        """With the GL back end the GS path runs on one GS thread by default (VIF1, the VU1 programs, the GIF and the
        GS front end): no GIF thread time; TTT_GS_ASYNC=2 still splits it."""
        one, _ = self.run_gl("one", TTT_GS_STATS="1", TTT_TIME_FROM="100")
        two, _ = self.run_gl("two", TTT_GS_STATS="1", TTT_TIME_FROM="100", TTT_GS_ASYNC="2")
        cpu = r"ttt: time: CPU over those VBlanks: game thread \d+ ms, GS thread (\d+) ms, GIF thread (\d+) ms"
        a, b = re.search(cpu, one.stdout), re.search(cpu, two.stdout)
        self.assertTrue(a and b, one.stdout[-2000:])
        self.assertGreater(int(a.group(1)), 0)
        self.assertEqual(a.group(2), "0", a.group(0))
        self.assertGreater(int(b.group(2)), 0, b.group(0))
        self.assertEqual(state(one), state(two))

    def test_a_window_thread_behind_still_shows_pictures(self):
        """The scripted fight on the headless clock: the game queues VBlank pictures faster than the window thread
        draws them, so a newer one is always queued. Pictures are still shown, at least one per 50 ms (a window
        picture is skipped only within 1.5 VBlanks of the last one shown), and the state is the same."""
        from test_port_input import IN_THE_FIGHT, TO_THE_FIGHT, stream
        inp = Path(self.d) / "in.txt"
        inp.write_text(stream(*TO_THE_FIGHT, *IN_THE_FIGHT))
        r = run_ttt(timeout=600, TTT_FRAMES="1451", TTT_SEED="1", TTT_INPUT_PLAY=str(inp), TTT_TIME_FROM="1101",
                    TTT_PACE_FROM="1101", TTT_WINDOW="1", TTT_WINDOW_HIDDEN="1", TTT_RENDERER="gl", TTT_AUDIO="0",
                    TTT_VSYNC="0", TTT_GS_ASYNC="2", SDL_VIDEO_DRIVER="offscreen")
        self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
        if "OpenGL renderer" not in r.stdout:
            self.skipTest("no OpenGL 3.3 context here: " + r.stdout[-500:])
        p = re.search(r"ttt: gl: pacing: (\d+) VBlank pictures, \d+ without a new game frame, (\d+) not shown", r.stdout)
        t = re.search(r"ttt: time: vblanks 1101-1451 in (\d+) ms", r.stdout)
        self.assertTrue(p and t, r.stdout[-2000:])
        shown = int(p.group(1)) - int(p.group(2))
        self.assertGreaterEqual(shown, int(t.group(1)) // 50, p.group(0) + " / " + t.group(0))
        plain = run_ttt(timeout=600, TTT_FRAMES="1451", TTT_SEED="1", TTT_INPUT_PLAY=str(inp))
        self.assertEqual(state(r), state(plain))

    @unittest.skipUnless(os.environ.get("TTT_SLOW_TESTS") == "1", "slow (about a minute): TTT_SLOW_TESTS=1")
    def test_scale_and_filter_change_no_state_over_the_fight(self):
        """The scripted fight (test_port_input.py): the internal resolution, the flicker filter and low latency are
        presentation only (the same state hash at 4:3 1x, 4:3 2x without the filter, with low latency); the aspect sets
        the game's camera (16:9 and 21:9: other states, the same at 1x and 2x)."""
        from test_port_input import IN_THE_FIGHT, TO_THE_FIGHT, stream
        p = Path(self.d) / "in.txt"
        p.write_text(stream(*TO_THE_FIGHT, *IN_THE_FIGHT))
        runs = {n: self.run_gl(n, frames="1450", every="725", TTT_INPUT_PLAY=str(p), **env)[0] for n, env in (
            ("f43", {}), ("f43b", {"TTT_RESOLUTION": "2", "TTT_DEFLICKER": "0", "TTT_LOW_LATENCY": "1"}),
            ("f169", {"TTT_ASPECT": "16:9"}), ("f169b", {"TTT_ASPECT": "16:9", "TTT_RESOLUTION": "2"}),
            ("f219", {"TTT_ASPECT": "21:9"}))}
        self.assertIsNotNone(state(runs["f43"]))
        self.assertEqual(state(runs["f43b"]), state(runs["f43"]))
        self.assertEqual(state(runs["f169b"]), state(runs["f169"]))
        self.assertNotEqual(state(runs["f169"]), state(runs["f43"]))
        self.assertNotEqual(state(runs["f219"]), state(runs["f169"]))


def solid_png(path, w, h, rgba):
    """An 8-bit RGBA PNG of one colour (a made-up replacement: no game data)."""
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
    rows = b"".join(b"\0" + bytes(rgba) * w for _ in range(h))
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) +
                     chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


def png_size(path):
    w, h = struct.unpack(">II", path.read_bytes()[16:24])
    return w, h


NAME = re.compile(r"^[0-9a-f]{1,16}-(?:[0-9a-f]{1,16}-)?(?:r\d+x\d+-)?[0-9a-f]{8}\.png$")


@unittest.skipUnless(EXE.exists(), "build/port/ttt not built (port/tools/build.py)")
@unittest.skipUnless(disc() is not None, "no disc data (TTT_DISC or iso/TEKKEN.BIN)")
@unittest.skipUnless(any(p.exists() for p in SDL_LIBS), NO_SDL)
class TexturePacks(unittest.TestCase):
    """T39 (docs/port/textures.md) from the title to the versus screen (the scripted start of tests/test_port_input.py,
    VBlanks 150 to 600: the menu, the character select, the versus screen; the title and the menu draw no texture a pack
    can name), textures in a temporary folder (TTT_TEXTURES): nothing of the game's is kept."""

    PICS = ("frame_00150.png", "frame_00300.png", "frame_00450.png", "frame_00600.png")

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.d = self.tmp.name

    def tearDown(self):
        self.tmp.cleanup()

    def run_gl(self, name, **env):
        from test_port_input import TO_THE_FIGHT, stream
        p = Path(self.d) / "in.txt"
        if not p.exists():
            p.write_text(stream(*TO_THE_FIGHT))
        r, out = gl_run(self.d, name, frames="601", TTT_INPUT_PLAY=str(p), **env)
        self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
        if "OpenGL renderer" not in r.stdout:
            self.skipTest("no OpenGL 3.3 context here: " + r.stdout[-500:])
        return r, out

    def test_dump_names_are_deterministic_and_replacements_are_drawn(self):
        """Dump mode writes each texture once, as a PNG named from its data, CLUT and format (PCSX2's names): two runs
        write the same files, and the pictures and the state are those of a run without it. A replacement for every
        dumped name (one colour, twice the size: made up here) is drawn instead of the texture in replace mode: the
        fighter on the character select turns that colour, the state hash stays the same."""
        plain, d0 = self.run_gl("plain")
        tx = [Path(self.d) / f"tx{k}" for k in (1, 2)]
        runs = [self.run_gl(f"dump{k}", TTT_TEXTURE_DUMP="1", TTT_TEXTURES=str(t)) for k, t in zip((1, 2), tx)]
        dumps = [t / "SLUS-20001" / "dumps" for t in tx]
        names = sorted(p.name for p in dumps[0].iterdir())
        self.assertGreater(len(names), 10, runs[0][0].stdout[-1500:])
        self.assertEqual([n for n in names if not NAME.match(n)], [])
        self.assertEqual(names, sorted(p.name for p in dumps[1].iterdir()))
        for n in names:
            self.assertEqual((dumps[0] / n).read_bytes(), (dumps[1] / n).read_bytes(), n)
        self.assertRegex(runs[0][0].stdout, rf"ttt: textures: .*dump on, replace off; \d+ textures named, {len(names)} dumped \(0 on")
        for r, out in runs:
            self.assertEqual(state(r), state(plain))
            for pic in self.PICS:
                self.assertEqual((out / pic).read_bytes(), (d0 / pic).read_bytes(), pic)
        # replacements: every dumped name, magenta, twice as wide and high, in a sub-folder
        repl = tx[0] / "SLUS-20001" / "replacements" / "pack"
        repl.mkdir(parents=True)
        for n in names:
            w, h = png_size(dumps[0] / n)
            solid_png(repl / n, 2 * w, 2 * h, (255, 0, 255, 128))
        r, out = self.run_gl("replace", TTT_TEXTURE_REPLACE="1", TTT_TEXTURES=str(tx[0]))
        self.assertEqual(state(r), state(plain))
        m = re.search(r"ttt: textures: .*replace on; .* (\d+) replacements \((\d+) decoded, 0 failed.*?(\d+) uploaded, (\d+) primitives drawn with one", r.stdout)
        self.assertIsNotNone(m, r.stdout[-1500:])
        self.assertEqual(int(m.group(1)), len(names))
        self.assertEqual(int(m.group(2)), len(names))
        self.assertGreater(int(m.group(3)), 0)
        self.assertGreater(int(m.group(4)), 0)

        def magenta(path):
            w, h, px = png_rgb(path)
            return sum(1 for i in range(0, len(px), 3) if px[i] > 200 and px[i + 1] < 60 and px[i + 2] > 200) / (w * h)

        # the character select: the fighter turns magenta (about 3% of the picture)
        self.assertLess(magenta(d0 / "frame_00450.png"), 0.002)
        self.assertGreater(magenta(out / "frame_00450.png"), 0.015)


if __name__ == "__main__":
    unittest.main()
