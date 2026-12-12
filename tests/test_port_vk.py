"""The Vulkan device (port/src/gpu_vk.c, docs/port/gpu.md) on the built program build/port/ttt: the same pictures and
game state as the GL device on the scripted fight, the settings overlay drawn through it, and no message from the
Khronos validation layer when that layer is installed.

Skipped when the program has not been built, without disc data or SDL3, without a display (Vulkan needs a real
window surface: SDL's offscreen driver has none, so these runs use the session's own video driver with a hidden
window), and when no Vulkan device starts there (the window then falls back to OpenGL). Without a GPU the fallback
itself is checked by tests/test_port_gpu.py (GpuCleanup)."""

import os
import re
import shutil
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from test_port_platform import EXE, disc, run_ttt
from test_port_window import NO_SDL, SDL_LIBS

HAVE_DISPLAY = bool(os.environ.get("WAYLAND_DISPLAY") or os.environ.get("DISPLAY"))
LAYER_DIRS = (
    "/usr/share/vulkan/explicit_layer.d",
    "/etc/vulkan/explicit_layer.d",
    os.path.expanduser("~/.local/share/vulkan/explicit_layer.d"),
)


def state(r):
    m = re.search(r"ttt: state: .*", r.stdout)
    return m.group(0) if m else None


def validation_layer():
    """Whether the Khronos validation layer is installed (its manifest in a standard layer directory)."""
    return any((Path(d) / "VkLayer_khronos_validation.json").exists() for d in LAYER_DIRS)


def window_run(renderer, frames, **env):
    """A run in a hidden window with the given renderer on the headless clock (TTT_FRAMES: the same VBlanks, the
    same game, whatever the GPU's speed)."""
    return run_ttt(
        timeout=900,
        TTT_FRAMES=frames,
        TTT_SEED="1",
        TTT_WINDOW="1",
        TTT_WINDOW_HIDDEN="1",
        TTT_RENDERER=renderer,
        TTT_AUDIO="0",
        TTT_VSYNC="0",
        **env,
    )


@unittest.skipUnless(EXE.exists(), "build/port/ttt not built (port/tools/build.py)")
@unittest.skipUnless(disc() is not None, "no disc data (TTT_DISC or iso/TEKKEN.BIN)")
@unittest.skipUnless(any(p.exists() for p in SDL_LIBS), NO_SDL)
@unittest.skipUnless(HAVE_DISPLAY, "no display (WAYLAND_DISPLAY / DISPLAY): Vulkan needs a window surface")
class Vulkan(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.d = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def need_vulkan(self, r):
        self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
        if "Vulkan renderer" not in r.stdout:
            self.skipTest("no Vulkan device here: " + r.stdout[-500:])

    def test_first_run_prepares_pipelines_before_drawing(self):
        # Portable mode isolates both the first run and the restart from the player's pipeline cache.
        exe = self.d / "ttt"
        shutil.copy2(EXE, exe)
        (self.d / "portable.txt").touch()
        cache = self.d / "vulkan-pipelines.bin"
        with patch("test_port_platform.EXE", exe):
            on_demand = window_run("vk", "300", TTT_VK_CACHE="0")
            self.need_vulkan(on_demand)
            self.assertIsNotNone(state(on_demand))
            self.assertRegex(on_demand.stdout, r"pipelines: 0 made at start .*?, [1-9]\d* made while drawing")
            self.assertFalse(cache.exists())
            for eds in ("1", "0"):
                if eds == "0":
                    cache.write_bytes(b"interrupted write")
                for origin in ("built-in states", "the cache file"):
                    with self.subTest(eds=eds, origin=origin):
                        r = window_run("vk", "300", TTT_VK_EDS=eds)
                        self.assertEqual(r.returncode, 0, r.stderr[-500:])
                        pattern = rf"pipelines: [1-9]\d* made at start from {origin} \(\d+ ms\), 0 made while drawing"
                        self.assertRegex(r.stdout, pattern)
                        self.assertTrue(cache.is_file())
                        self.assertNotIn("no pipeline for program", r.stderr)
                        self.assertEqual(state(r), state(on_demand))

    def test_fight_pictures_and_state_match_gl(self):
        """The scripted fight (title, menus, character select, the fight) with both devices: every dumped picture
        byte-identical and the same game state. The renderer only draws; GS read backs are bit-exact on both."""
        from test_port_input import TO_THE_FIGHT, stream

        play = self.d / "in.txt"
        play.write_text(stream(*TO_THE_FIGHT))
        runs = {}
        for renderer in ("vk", "gl"):
            out = self.d / renderer
            out.mkdir()
            r = window_run(renderer, "901", TTT_INPUT_PLAY=str(play), TTT_DUMP=str(out), TTT_DUMP_EVERY="150")
            if renderer == "vk":
                self.need_vulkan(r)
            elif "OpenGL renderer" not in r.stdout:
                self.skipTest("no OpenGL 3.3 context here: " + r.stdout[-500:])
            runs[renderer] = r
        self.assertIsNotNone(state(runs["vk"]), runs["vk"].stdout[-2000:])
        self.assertEqual(state(runs["vk"]), state(runs["gl"]))
        names = sorted(p.name for p in (self.d / "gl").iterdir())
        self.assertGreaterEqual(len(names), 5)
        self.assertEqual(names, sorted(p.name for p in (self.d / "vk").iterdir()))
        for name in names:
            self.assertEqual((self.d / "vk" / name).read_bytes(), (self.d / "gl" / name).read_bytes(), name)

    def test_overlay_draws_through_the_vulkan_device(self):
        """The settings overlay (TTT_OVERLAY_TEST: F1, every page, a key bound, Escape asks Quit?) drawn by the
        overlay renderer on the Vulkan device, which the report names."""
        # The script advances on window frames, not VBlanks. On the headless clock newer pictures
        # can replace queued ones, leaving fewer than 40 window frames in the first 900 VBlanks.
        r = window_run("vk", "2551", TTT_OVERLAY_TEST="1", TTT_CONFIG=str(self.d / "settings.ini"))
        self.need_vulkan(r)
        m = re.search(r"ttt: overlay: (\d+) frames drawn \((\w+)\), pages (\d)/9", r.stdout)
        self.assertIsNotNone(m, r.stdout[-2000:])
        self.assertEqual(m.group(2), "vk")
        self.assertGreater(int(m.group(1)), 40)
        self.assertEqual(m.group(3), "9")
        self.assertNotIn("ImGui check failed", r.stderr)

    @unittest.skipUnless(validation_layer(), "the Khronos validation layer is not installed (vulkan-validation-layers)")
    def test_validation_layer_reports_nothing(self):
        """TTT_VK_VALIDATE=1 through the title, menus and the start of the fight: the layer reports no error or
        warning on the device's use of Vulkan."""
        from test_port_input import TO_THE_FIGHT, stream

        play = self.d / "in.txt"
        play.write_text(stream(*TO_THE_FIGHT))
        r = window_run("vk", "901", TTT_VK_VALIDATE="1", TTT_INPUT_PLAY=str(play))
        self.need_vulkan(r)
        found = re.findall(r"(?:Validation (?:Error|Warning)|VUID-)[^\n]*", r.stdout + r.stderr)
        self.assertEqual(found[:5], [], f"{len(found)} validation messages")


if __name__ == "__main__":
    unittest.main()
