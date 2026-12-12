"""The PC build's EE float model (port/src/softfloat_ps2.c), maths library (third_party/newlib_libm) and newlib rand,
checked on the built program build/port/ttt (TTT_SELFTEST=float, port/src/plat_floattest.c), plus the build's rule
that no host float code is linked. The program tests are skipped when the program has not been built."""

import importlib.util
import re
import subprocess
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_port_platform import EXE, ROOT  # noqa: E402  (TTT_EXE picks another build)

OBJ = EXE.parent / "obj"  # that build's objects, whatever TTT_CC says
TOOLS = ROOT / "port" / "tools"
sys.path.insert(0, str(TOOLS))


def _load(name):
    spec = importlib.util.spec_from_file_location("port_" + name, TOOLS / f"{name}.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


toolchain = _load("toolchain")

# x87 instructions that compute or move floats, and scalar SSE float instructions (on an %xmm register).
X87 = re.compile(r"\t(fld|fst|fadd|fsub|fmul|fdiv|fsqrt|fsin|fcos|fsincos|fpatan|fptan|fild|fist|fcom|fucom|fyl2x"
                 r"|f2xm1|fscale|fprem|frndint|fchs|fabs)\w*\b")
SSE = re.compile(r"\t\w+(ss|sd|ps|pd)\s.*%xmm")
FUNC = re.compile(r"^[0-9a-f]+ <([^>]+)>:$")


def functions(objs, kinds="tTW"):
    """Names of the functions the objects define (local, global and weak: ImGui's inline functions)."""
    out = set()
    for obj in objs:
        syms = subprocess.run(["nm", "--defined-only", str(obj)], capture_output=True, text=True, check=True).stdout
        out |= {l.split()[2].split(".")[0] for l in syms.splitlines()  # f, or f.isra.0 / .part.0 / .cold
                if len(l.split()) == 3 and l.split()[1] in kinds}
    return out


def check_no_host_float_code(test, exe, obj):
    """FloatSelfTest.test_no_host_float_code on the program `exe` built from the objects in `obj` (also the clang
    variant's, tests/test_port_clang.py)."""
    allowed = functions([obj / f"pc_{Path(n).stem}.o" for n in toolchain.SIMD_FILES])
    test.assertIn("run_fast", allowed)
    host = toolchain.host_float_objects(obj)
    for o in host:
        test.assertTrue(o.exists(), o)
    overlay = functions(host)
    test.assertIn("Overlay_Render", overlay)
    test.assertIn("_ZN5ImGui8NewFrameEv", overlay)
    port = functions([o for o in obj.glob("pc_*.o") if o not in host], "tT")
    test.assertEqual(sorted(overlay & port)[:10], [], "a port function shares a name with an overlay one")
    out = subprocess.run(["objdump", "-d", "--no-show-raw-insn", str(exe)], capture_output=True, text=True,
                         check=True).stdout
    bad, fn, seen = [], None, 0
    for line in out.splitlines():
        m = FUNC.match(line)
        if m:
            fn = m.group(1).split(".")[0]  # run_fast, or run_fast.part.0 / .constprop.0 / .isra.0
            continue
        if fn in overlay:
            seen += bool(X87.search(line) or SSE.search(line))
            continue
        if X87.search(line) or (SSE.search(line) and fn not in allowed):
            bad.append(f"{fn}: {line.strip()}")
    test.assertEqual(bad[:10], [])
    test.assertGreater(seen, 0)  # the overlay is linked and does use host float



def check_overlay_links_no_host_maths_or_cxx_runtime(test, obj):
    """FloatSelfTest.test_overlay_links_no_host_maths_or_cxx_runtime on the objects in `obj`. A call renamed to its GOT
    thunk (toolchain.GOT_THUNK, the clang variant) counts as a call of the function."""
    libm = re.compile(r"^(sin|cos|tan|asin|acos|atan|atan2|sqrt|pow|exp|exp2|log|log2|log10|fmod|floor|ceil|"
                      r"round|trunc|fabs|ldexp|frexp|modf|atof|strtod|strtof)f?$")
    cxx = re.compile(r"^(_Zn|_Zd|_ZSt|_ZNSt|__cxa_|__gxx_|_Unwind_)")
    bad = []
    for o in toolchain.host_float_objects(obj):
        und = subprocess.run(["nm", "-u", str(o)], capture_output=True, text=True, check=True).stdout.split()
        und = [n[len(toolchain.GOT_THUNK):] if n.startswith(toolchain.GOT_THUNK) else n for n in und if n != "U"]
        bad += [f"{o.name}: {n}" for n in und if libm.match(n) or cxx.match(n)]
    test.assertEqual(bad, [])

class VuRenameTest(unittest.TestCase):
    def test_vu_files_get_the_vector_unit_arithmetic(self):
        args = toolchain.vu_redefine_args()
        self.assertIn("--redefine-sym=__addsf3=Port_VuAdd", args)
        self.assertIn("--redefine-sym=__subsf3=Port_VuSub", args)
        self.assertIn("--redefine-sym=__mulsf3=Port_VuMul", args)
        self.assertIn("--redefine-sym=__divsf3=Port_VuDiv", args)
        self.assertIn("plat_vu0.c", toolchain.VU_FILES)
        self.assertIn("vu0_pc.c", toolchain.VU_FILES)

    def test_simd_vu_files_hold_no_float_code(self):
        """A VU file built with SSE (vu0_pc.c: toolchain.SIMD_FILES) works on bit patterns only: a float or double type
        there would be computed on the host's SSE unit by clang (not the vector unit's model) and passed in its
        registers (not where the soft-float callers put it). Only the register file's declaration names float."""
        for name in set(toolchain.VU_FILES) & set(toolchain.SIMD_FILES):
            src = (ROOT / "port/src" / name).read_text()
            src = re.sub(r"/\*.*?\*/|//[^\n]*", "", src, flags=re.S)
            lines = [l.strip() for l in src.splitlines() if re.search(r"\b(float|double)\b", l)]
            self.assertEqual([l for l in lines if l != "extern float gPortVu0Vf[32][4];"], [], name)

    def test_simd_vu_files_hold_no_c_float(self):
        """A VU file built with SSE (vu0_pc.c: toolchain.SIMD_FILES) works on bit patterns only: clang with -msse2
        computes C float arithmetic on the host's SSE unit (IEEE rounding, not the EE model) and passes float parameters
        in its registers, so its code (comments and strings aside) names no float or double type, except the extern
        declaration of the VU0 register file."""
        both = sorted(set(toolchain.SIMD_FILES) & set(toolchain.VU_FILES))
        self.assertEqual(both, ["vu0_pc.c"])
        for name in both:
            src = (ROOT / "port/src" / name).read_text()
            code = re.sub(r'/\*.*?\*/|//[^\n]*|"(\\.|[^"\\])*"', "", src, flags=re.S)
            code = code.replace("extern float gPortVu0Vf[32][4];", "")
            self.assertEqual(re.findall(r"\b(?:float|double)\b[^;\n]*", code), [], name)


@unittest.skipUnless(EXE.exists(), "build/port/ttt not built (port/tools/build.py)")
class FloatSelfTest(unittest.TestCase):
    def test_game_rng_is_private_to_the_executable(self):
        """A driver's rand or srand must not read or advance the game's random stream."""
        with EXE.open("rb") as f:
            if f.read(4) != b"\x7fELF":
                self.skipTest("ELF dynamic symbols only")
        symbols = subprocess.run(["nm", "-D", str(EXE)], capture_output=True, text=True, check=True).stdout
        names = {line.split()[-1].split("@")[0] for line in symbols.splitlines() if line.strip()}
        self.assertEqual(names & {"rand", "srand"}, set())

    def test_float_self_test(self):
        """PCSX2 data for every FPU / VU operation class, EE rules, exact libm cases and wrapper error results, and
        newlib's rand stream on the game's state word."""
        r = subprocess.run([str(EXE)], env={"TTT_SELFTEST": "float"}, capture_output=True, text=True, timeout=120)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("ttt: float self-test OK", r.stdout)
        self.assertIn("pcsx2 (verified): 1500 cases", r.stdout)
        self.assertIn("ttt: float: libvu0:", r.stdout)

    def test_sse_fast_paths_agree_with_the_integer_model(self):
        """The SSE fast paths of softfloat_ps2.c (add / subtract / multiply / divide / square root / madd of the FPU,
        add / subtract / multiply / madd / square root of the vector unit) against the integer routines of softfloat_ps2_inl.h on
        millions of random and edge-class operands: not one result differs."""
        r = subprocess.run([str(EXE)], env={"TTT_SELFTEST": "float"}, capture_output=True, text=True, timeout=120)
        m = re.search(r"ttt: float: sse fast paths: (\d+) cases x (\d+) routines, (\d+) differ", r.stdout)
        self.assertIsNotNone(m, r.stdout)
        self.assertGreaterEqual(int(m.group(1)), 4000000)
        self.assertEqual(int(m.group(2)), 13)
        self.assertEqual(int(m.group(3)), 0, r.stdout)

    def test_vu0_four_lanes_agree_with_the_scalar_routines(self):
        """The VU0 macro-mode code on the SSE unit (vu0_pc.c: Port_Vu0Lanes and Port_Vu0Apply, which libvu0's vector
        and matrix helpers use, and its twelve macro steps) against the scalar Port_VuAdd / Port_VuMul... lane by lane on
        2^21 cases of four lanes of random and edge-class operands: not one result differs, and the host's MXCSR is the
        same after every call."""
        r = subprocess.run([str(EXE)], env={"TTT_SELFTEST": "float"}, capture_output=True, text=True, timeout=180)
        m = re.search(r"ttt: float: vu0 four lanes: (\d+) cases x (\d+) routines, (\d+) differ", r.stdout)
        self.assertIsNotNone(m, r.stdout)
        self.assertGreaterEqual(int(m.group(1)), 2097152)
        self.assertEqual(int(m.group(2)), 18)
        self.assertEqual(int(m.group(3)), 0, r.stdout)

    def test_no_host_float_code(self):
        """Every float operation of the game and the port goes through the EE model: the program's code has no x87
        float instruction and no SSE float instruction, with two exceptions. SSE in the functions of
        toolchain.SIMD_FILES (the predecoded VU interpreter, which runs the model on the SSE unit in round-toward-zero /
        flush-to-zero mode, and its test against the integer model). Host float, SSE and x87 (the 32-bit ABI returns
        floats on the x87 stack), in the settings overlay and Dear ImGui (toolchain.host_float_objects()), which run on
        the window thread only and whose results nothing of the simulation reads (docs/port/settings.md)."""
        check_no_host_float_code(self, EXE, OBJ)

    def test_overlay_links_no_host_maths_or_cxx_runtime(self):
        """The overlay's objects call no C library maths (the program's sinf / sqrtf... are the PS2's, in software
        float: a hard-float caller would read their results from the wrong register) and nothing of the C++ run time
        (no libstdc++ is linked)."""
        check_overlay_links_no_host_maths_or_cxx_runtime(self, OBJ)

    def test_no_temporary_host_float(self):
        self.assertFalse((ROOT / "port/src/plat_float_tmp.c").exists())


if __name__ == "__main__":
    unittest.main()
