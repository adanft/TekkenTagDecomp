"""Paths and compiler settings of the PC build, shared by gen_data.py, undefined.py, link.py and build.py.

Everything the build writes goes under build/port*/ (ignored: it holds data generated from the user's own
executable). The game keeps addresses in 4-byte fields. Three variants, the same state hashes:
- TTT_CC=clang64, the default since T42 b5 (docs/port/README.md "64-bit"): an x86-64 Linux program made by clang,
  build/port/ttt. The game's pointers stay 4 bytes wide (ptr32.py rewrites its preprocessed text, irfix.py repairs
  the LLVM IR, llc makes the objects), the port's own code has ordinary 64-bit pointers, and the program is linked
  at 0x08000000 so that its code, the game's memory and the PS2's fixed addresses all lie below 4 GB.
- TTT_CC=gcc: the 32-bit x86 program with the host gcc (the default before T42 b5), build/port-gcc/ttt.
- TTT_CC=clang: the same 32-bit program through clang, build/port-clang/ttt. Every C file of the program is clang's
  (the game, port/src, newlib's libm, the MPEG-2 decoder, the generated tables and stubs), the C++ overlay clang++'s,
  and clang drives the link (docs/port/README.md gotcha 32).
- TTT_CC=win64 (T42 b7, docs/port/windows.md): the clang64 program for 64-bit Windows, cross-built with clang
  (--target=x86_64-w64-mingw32) and mingw-w64's binutils, C library headers and linker, build/port-win64/ttt.exe."""
import os
import pathlib

ROOT = pathlib.Path(__file__).resolve().parents[2]
VARIANTS = ("clang64", "gcc", "clang", "win64")
VARIANT = os.environ.get("TTT_CC") or "clang64"
if VARIANT not in VARIANTS:
    raise SystemExit(f"TTT_CC={VARIANT}: one of {', '.join(VARIANTS)} (default clang64)")
CLANG = VARIANT in ("clang", "clang64", "win64")  # every C file through clang, the C++ through clang++
BITS64 = VARIANT in ("clang64", "win64")  # an x86-64 program with 4-byte game pointers
WIN64 = VARIANT == "win64"                # ... for Windows (the Win64 calling convention, a PE image)
# The game's locals start at 0 (-ftrivial-auto-var-init): the original reads some it never set (stale stack words,
# docs/port/determinism.md), and what an earlier call left there follows the host's frame layout, which differs
# between the Linux and the Windows program (a netplay desync) and between compilers. TTT_AUTO_INIT=pattern (a build
# of its own, build/port-init-pattern) fills them with a pattern instead: a state that differs from the default
# build's on the same inputs finds a stale read that zeroing hides.
AUTO_INIT = os.environ.get("TTT_AUTO_INIT") or "zero"
if AUTO_INIT not in ("zero", "pattern"):
    raise SystemExit(f"TTT_AUTO_INIT={AUTO_INIT}: zero (the default) or pattern")
# TTT_SANITIZE=1 (x86-64 Linux; a build of its own, build/port-ubsan): the game's code reports a misaligned access or
# an index past a fixed-size array and goes on (clang's minimal run time: `ubsan: <check> by 0x<code address>` on
# stderr, once per place; port/tools/link.py links it): undefined behaviour the original
# got away with and clang may turn into anything once a frame moves (Mode_EnterTheater's t.id[40], func_00350C40's
# 4-byte aligned s32 tri[6][4] read as u128).
SANITIZE = os.environ.get("TTT_SANITIZE") == "1"
BUILD = ROOT / (("build/port" if VARIANT == "clang64" else "build/port-" + VARIANT)
                + ("" if AUTO_INIT == "zero" else "-init-" + AUTO_INIT) + ("-ubsan" if SANITIZE else ""))
GEN = BUILD / "gen"                       # generated sources: game C with the drafts switched on, data, stubs
OBJ = BUILD / "obj"
DATA_OBJ = BUILD / "obj_data"             # the game's data, assembled from GEN/data
EXE = BUILD / ("ttt.exe" if WIN64 else "ttt")
YAML = ROOT / "config/SLUS_200.01.yaml"
ASM = ROOT / "asm"                        # the matching build's split (configure.py), made from the user's executable

# The game's C flags, as for the reference port: gnu89 like the original code, no strict aliasing (the game reads
# 16-bit vectors through 32-bit stores), no fused multiply-add, software float (the EE float model replaces the
# host's in T23), no SSE/MMX so no float work goes to vector registers, 8-byte alignment of 64-bit members as on the
# PS2. -fpermissive: the game's local prototypes disagree with definitions in places (an error since gcc 14).
GAME_CFLAGS = ["-m32", "-std=gnu89", "-O2", "-g", "-fno-strict-aliasing", "-ffp-contract=off", "-fcommon", "-w",
               "-fno-pic", "-fno-stack-protector", "-fno-builtin", "-msoft-float", "-mno-sse", "-mno-mmx",
               "-malign-double", "-fpermissive", "-Iinclude", "-Iport/include", "-include", "port_compat.h"]
# The port's own C (port/src) that the game calls: 32-bit, and software float like the game code, or float arguments
# and results would travel in other registers (x87 st0 against eax) between the two. No stack protector: a state
# (plat_state.c) keeps the port's frames on the EE stack, and a fresh process has another canary.
PORT_CFLAGS = ["-m32", "-std=gnu99", "-O2", "-g", "-fno-pic", "-fno-strict-aliasing", "-ffp-contract=off", "-w",
               "-Werror=implicit-function-declaration",  # (else a missing declaration links to a run-time stub)
               "-fno-stack-protector", "-fno-builtin", "-msoft-float", "-mno-sse", "-mno-mmx", "-malign-double", "-Iinclude", "-Iport/include",
               "-Iport/src", "-Ibuild/gen", "-Ithird_party/vulkan-headers/include"]  # build/gen: shaders.py

# The port's hot paths (the VU interpreter, the GS rasteriser) at -O3: integer code, the same results (T30).
HOT_FILES = ("vu_micro.c", "vu_fast.c", "gs_core.c")
HOT_CFLAGS = ["-O3"]
# The predecoded vector-unit interpreter and its test use SSE2 (vu_simd_inl.h: four lanes at once; the vector unit's
# add, multiply, divide and square root on the SSE unit in round-toward-zero / flush-to-zero mode, which computes the
# EE float model exactly). x86-64 CPUs all have SSE2. No float value crosses a function boundary (-msoft-float stays),
# and these are the only files with SSE float instructions (tests/test_port_float.py). softfloat_ps2.c too: its hot
# routines (__addsf3, __mulsf3, ...) compute the model on the SSE2 double unit, exactly and whatever the MXCSR's
# rounding mode (softfloat_sse_inl.h). vu0_pc.c too: the VU0 macro-mode code on four lanes (vu_simd_inl.h), which
# libvu0's helpers (plat_vu0.c) call; it holds no C float arithmetic and no float parameter (clang with -msse2 would
# compute those on the host's SSE unit and pass them in its registers: tests/test_port_float.py checks the file).
SIMD_FILES = ("vu_fast.c", "vu_fasttest.c", "softfloat_ps2.c", "vu0_pc.c")
SIMD_CFLAGS = ["-msse2"]

# newlib's float maths library (the PS2's own libm, third_party/newlib_libm): built like the port's code, in software
# float on the EE model, with its shim header in front.
NEWLIB = ROOT / "third_party/newlib_libm"
NEWLIB_CFLAGS = ["-m32", "-std=gnu89", "-O2", "-g", "-fno-pic", "-fno-strict-aliasing", "-ffp-contract=off", "-w",
                 "-fno-builtin", "-fno-stack-protector", "-Werror=implicit-function-declaration", "-msoft-float", "-mno-sse", "-mno-mmx", "-malign-double",
                 f"-I{NEWLIB}", "-include", "newlib_shim.h"]

# The MPEG-2 video decoder of the movies (third_party/pl_mpeg2, MIT, derived from PL_MPEG): integer only, built with
# the port's flags (T33).
MPEG2 = ROOT / "third_party/pl_mpeg2"

# The settings overlay (T36, docs/port/settings.md): Dear ImGui (third_party/imgui, MIT, v1.92.9) and
# port/src/overlay.cpp, C++ that runs on the window thread only and computes in host float (SSE, and x87 where the
# 32-bit ABI returns a float); nothing of the simulation reads it. No C++ run time: no exceptions, no RTTI, no guarded
# statics, so nothing of libstdc++ is linked. -fno-plt: the C library calls go through the GOT, so the program's PLT,
# and the addresses of the game's functions after it, do not change (port_host.h). Maths through imconfig_ttt.h (the
# host libm is not linked; the game's sinf / sqrtf are the PS2's, in software float). tests/test_port_float.py lets host
# float instructions into the functions these objects define, and nowhere else.
IMGUI = ROOT / "third_party/imgui"
IMGUI_SOURCES = ("imgui.cpp", "imgui_draw.cpp", "imgui_tables.cpp", "imgui_widgets.cpp", "imgui_demo.cpp",
                 "backends/imgui_impl_opengl3.cpp")
OVERLAY_CXXFLAGS = ["-m32", "-std=c++17", "-O2", "-g", "-fno-pic", "-fno-plt", "-fno-exceptions", "-fno-rtti",
                    "-fno-threadsafe-statics", "-fno-stack-protector", "-fno-strict-aliasing", "-msse2", "-mfpmath=sse",
                    "-fno-math-errno", "-w", '-DIMGUI_USER_CONFIG="imconfig_ttt.h"', "-Iport/src", "-Ibuild/gen", f"-I{IMGUI}",
                    f"-fmacro-prefix-map={ROOT}/="]  # IM_ASSERT's __FILE__ without the checkout's path (T44)
# ImGui's libGL loader registers a handler with atexit (a new PLT entry through libc_nonshared); the port loads GL
# through SDL instead, so after compiling, that call is sent to a no-op in overlay.cpp (objcopy arguments).
IMGUI_OBJCOPY = {"backends/imgui_impl_opengl3.cpp": ["--redefine-sym=atexit=ttt_imgl3w_atexit"]}
# glibc 2.38's headers send sscanf / strtol / strtoul... to __isoc23_* names (C23's 0b prefix for binary numbers)
# under _GNU_SOURCE (every C++ file, plat_os_posix.c): GLIBC_2.38 symbols, so the program would not start on an older
# system. The x86-64 Linux program's objects call the plain names instead, the same functions for everything the port
# reads (no 0b input), present since glibc 2.2.5 (T44, docs/port/release.md "Portability"). The 32-bit variants keep
# theirs: their PLT is fixed (48 entries, tests/test_port_clang.py).
def isoc23_redefine_args(undefined):
    """objcopy arguments renaming the __isoc23_* names among `undefined` to the plain C library names."""
    return [f"--redefine-sym={n}={n[len('__isoc23_'):]}" for n in sorted(set(undefined)) if n.startswith("__isoc23_")]


# Port C files whose new C library calls must not add PLT entries: all their external calls through the GOT.
NOPLT_FILES = ("plat_settings.c", "gs_texpack.c", "plat_crash.c", "plat_gpu.c", "plat_guard.c")


def host_float_objects(obj=None):
    """The objects (in `obj`, default OBJ) whose functions may hold host float instructions: the overlay and Dear
    ImGui."""
    obj = OBJ if obj is None else obj
    return [obj / f"pc_{p.stem}.o" for p in sorted((ROOT / "port/src").glob("*.cpp"))] + \
           [obj / f"im_{pathlib.Path(n).stem}.o" for n in IMGUI_SOURCES]


# Port files that are VU0 macro code on the PS2: their float operations are the vector unit's, not the FPU's
# (port/src/softfloat_ps2.c). After compiling, their calls to the software-float helpers are renamed.
VU_FILES = ("plat_vu0.c", "vu0_pc.c")
VU_RENAMES = {"__addsf3": "Port_VuAdd", "__subsf3": "Port_VuSub", "__mulsf3": "Port_VuMul", "__divsf3": "Port_VuDiv",
              "sqrtf": "Port_VuSqrt"}


def vu_redefine_args():
    """objcopy arguments that send a VU file's float operations to the vector unit's arithmetic."""
    return [f"--redefine-sym={a}={b}" for a, b in sorted(VU_RENAMES.items())]


# clang has no -fpermissive for C: the same diagnostics are turned back into warnings one by one. -mno-x87: on x86
# clang's -msoft-float alone still computes on the x87 unit; without it every float operation is a call of the
# software-float helpers (the EE float model), as with gcc -msoft-float, and floats travel in integer registers.
CLANG_CFLAGS = ["-mno-x87", "-Wno-error=int-conversion", "-Wno-error=incompatible-pointer-types",
                "-Wno-error=return-mismatch", "-Wno-error=implicit-function-declaration",
                "-Wno-error=incompatible-function-pointer-types", "-Wno-error=implicit-int"]


# The 64-bit variant: -m64 for -m32, and no -malign-double (x86-64 aligns 64-bit members to 8 already, as the PS2
# does). The game's code gets -fms-extensions for `__ptr32 __uptr` (ptr32.py). The program image starts at 0x08000000:
# the state hash's window for host code addresses (plat_state.c HOST_LO) and below the EE views (0x20000000), above
# EE RAM (x86-64's default, 0x400000, lies inside it). The port's code gets it too, for the game structures it
# declares with 4-byte pointer fields (port_addr.h PORT_GPTR).
GAME64_CFLAGS = ["-fms-extensions"]
TEXT64 = 0x08000000

# Windows (TTT_CC=win64): clang and clang++ for mingw-w64's target (its headers and libraries under
# /usr/x86_64-w64-mingw32, found through x86_64-w64-mingw32-gcc on PATH); mingw-w64's nm / objcopy for the COFF
# objects, its gcc as the link driver (ld for PE: the image at TEXT64, no relocations, link.py). -D__CRT__NO_INLINE:
# the C library headers' inline maths uses long double, which software float forbids (as in the reference port).
# -D_FILE_OFFSET_BITS=64: a 64-bit off_t for fseeko / ftello (plat_file.c reads disc images larger than 2 GB;
# mingw-w64's off_t is 32 bits otherwise, Windows' long being 32 bits). -fno-auto-import: a variable another object defines is
# reached directly (RIP-relative; the game's data names are absolute addresses), not through a `.refptr` pointer kept
# for a variable that might live in a DLL (the C library's are declared dllimport by its headers).
MINGW = "x86_64-w64-mingw32"
WIN64_TARGET = [f"--target={MINGW}"]
WIN64_CFLAGS = ["-D__CRT__NO_INLINE", "-D_FILE_OFFSET_BITS=64", "-fno-auto-import"]


def bits(flags):
    """`flags` for this variant's word size: unchanged for 32-bit, -m64 and no -malign-double for clang64 (and the
    Windows target in front for win64)."""
    if not BITS64:
        return list(flags)
    return target() + ["-m64" if a == "-m32" else a for a in flags if a != "-malign-double"]


def target():
    """The compiler's target flags: the Windows one for win64, none otherwise (the host's)."""
    return list(WIN64_TARGET) if WIN64 else []


def tool(name):
    """A binutils program (nm, objcopy, objdump) for this variant's objects: mingw-w64's for win64."""
    return f"{MINGW}-{name}" if WIN64 else name


def march():
    """The word-size flag of this variant (-m32 or -m64)."""
    return "-m64" if BITS64 else "-m32"


def cc():
    """The C compiler of this variant: every C file of the program (game, port, newlib, MPEG-2, tables, stubs)."""
    return "clang" if CLANG else "gcc"


def cxx():
    """The C++ compiler of the settings overlay and Dear ImGui for this variant."""
    return "clang++" if CLANG else "g++"


def game_cflags():
    """GAME_CFLAGS for this variant."""
    init = ["-ftrivial-auto-var-init=" + AUTO_INIT]
    if SANITIZE and CLANG:
        init += ["-fsanitize=alignment,array-bounds", "-fsanitize-minimal-runtime", "-fsanitize-recover=all"]
    return (bits(GAME_CFLAGS + CLANG_CFLAGS + (GAME64_CFLAGS if BITS64 else []) + win_cflags()) if CLANG else GAME_CFLAGS) + init


def port_cflags():
    """PORT_CFLAGS for this variant (port/src and the MPEG-2 decoder)."""
    return bits(PORT_CFLAGS + CLANG_CFLAGS + (GAME64_CFLAGS if BITS64 else []) + win_cflags()) if CLANG else PORT_CFLAGS


def newlib_cflags():
    """NEWLIB_CFLAGS for this variant."""
    return bits(NEWLIB_CFLAGS + CLANG_CFLAGS + win_cflags()) if CLANG else NEWLIB_CFLAGS


def win_cflags():
    """Flags of the software-float C files on Windows (WIN64_CFLAGS); none elsewhere."""
    return list(WIN64_CFLAGS) if WIN64 else []


def overlay_cxxflags():
    """OVERLAY_CXXFLAGS for this variant."""
    return bits(OVERLAY_CXXFLAGS)


# No PLT entry for a C library call (gcc: `noplt`, -fno-plt). On 32-bit x86 clang has neither: it does not know the
# `noplt` attribute, and its -fno-plt changes nothing there (LLVM honours it on x86-64 only). Its variant reaches the
# same PLT another way: a call goes to a local thunk `__ttt_got_<f>` (`jmp *<f>@GOT`, link.py: the GOT entry -z now
# fills at start, as for gcc's `call *<f>@GOT`), so the C library function gets a GOT entry and no PLT entry. Names
# declared with port_host.h's PORT_NOPLT get the thunk's name by an asm label; in the objects of NOPLT_FILES and of the
# overlay, every call of a C library function is renamed after compiling (noplt_redefine_args).
GOT_THUNK = "__ttt_got_"


def clang_noplt_renames():
    """True when -fno-plt objects need their C library calls renamed to GOT thunks (clang on 32-bit x86)."""
    return VARIANT == "clang"  # (x86-64: clang's -fno-plt works, `call *f@GOTPCREL(%rip)`)


_HOST_FUNCTIONS = None


def host_functions():
    """Names of the functions the host C library (libc.so.6: libpthread and libdl are part of it) exports."""
    global _HOST_FUNCTIONS
    if _HOST_FUNCTIONS is None:
        import subprocess
        lib = subprocess.run([cc(), march(), "-print-file-name=libc.so.6"], capture_output=True, text=True,
                             check=True).stdout.strip()
        out = subprocess.run(["nm", "-D", "--defined-only", lib], capture_output=True, text=True, check=True).stdout
        _HOST_FUNCTIONS = frozenset(f[2].split("@")[0] for f in map(str.split, out.splitlines())
                                    if len(f) == 3 and f[1] in "TWi")
    return _HOST_FUNCTIONS


def noplt_redefine_args(undefined, keep=()):
    """objcopy arguments that send an object's calls of C library functions (`undefined`: its undefined names) to
    their GOT thunks; names in `keep` (renamed otherwise already) stay."""
    host = host_functions()
    return [f"--redefine-sym={n}={GOT_THUNK}{n}" for n in sorted(set(undefined) - set(keep)) if n in host]


def got_thunk_source(names):
    """Assembly of the GOT thunks: one `jmp *<f>@GOT` per name, after every object (link.py), so a new one never moves
    the game's code. Non-PIC: the operand is the GOT entry's absolute address (R_386_GOT32 with no base register)."""
    lines = ["/* Generated by port/tools/link.py: C library calls through the GOT, no PLT entry (toolchain.py). */",
             "\t.text"]
    for n in sorted(names):
        t = GOT_THUNK + n
        lines += [f"\t.globl {t}", f"\t.hidden {t}", f"\t.type {t},@function", "\t.p2align 3", f"{t}:",
                  f"\tjmp *{n}@GOT", f"\t.size {t}, .-{t}"]
    return "\n".join(lines) + "\n"
