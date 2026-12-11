#!/usr/bin/env python3
"""The GS programs of the GPU back ends, from port/src/shaders/ into build/gen/gs_shaders_inl.h (written by the build,
not checked in: it needs glslangValidator, package glslang / glslang-tools).

One source of truth per program: its shaders and its parameters. For each program the header holds
  - the OpenGL 3.3 sources (parameters as plain uniforms, samplers bound to their slot by name),
  - the Vulkan SPIR-V (parameters as one std140 block at binding 0, samplers at binding 1 + slot),
  - the C struct of its parameters at the std140 offsets, and the members' table the GL device sets uniforms from.
Every source is compiled with glslangValidator for both APIs; a failure stops the build.

Usage: python3 port/tools/shaders.py           writes the header when a source changed
       python3 port/tools/shaders.py --check   exit 1 when the header is not current (tests)
"""

import hashlib
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "port/src/shaders"
OUT = ROOT / "build/gen/gs_shaders_inl.h"
OUT_DEFS = ROOT / "build/gen/gpu_programs.h"  # the ids and parameter structs alone (overlay.cpp, gs_hw.c)
GENERATOR = Path(__file__).resolve()

# Texture slots (gs_hw.c binds by these numbers; Vulkan binding = slot + 1, binding 0 is the parameters).
SLOTS = [
    "U_VRAM",
    "U_TAB",
    "U_INV",
    "U_PAL",
    "U_STATES",
    "U_SRC",
    "U_STAGE",
    "U_CLUT",
    "U_SNAP",
    "U_DSP0",
    "U_DSP1",
    "U_REPL",
    "U_TCACHE",
    "U_BITS",
    "U_UI",
    "U_PALBUF",
]
# What each slot holds: 0 a float sampler (sampler2D), 1 an integer one (usampler2D), 2 a texel buffer.
SLOT_KINDS = {
    "U_VRAM": 1,
    "U_TAB": 1,
    "U_INV": 1,
    "U_PAL": 1,
    "U_STATES": 2,
    "U_SRC": 0,
    "U_STAGE": 1,
    "U_CLUT": 1,
    "U_SNAP": 0,
    "U_DSP0": 0,
    "U_DSP1": 0,
    "U_REPL": 0,
    "U_TCACHE": 1,
    "U_BITS": 1,
    "U_UI": 0,
    "U_PALBUF": 2,
}
SLOT_NAMES = [
    "uVram",
    "uTab",
    "uInv",
    "uPal",
    "uStates",
    "uSrc",
    "uStage",
    "uClut",
    "uSnap",
    "uDsp0",
    "uDsp1",
    "uRepl",
    "uTCache",
    "uBits",
    "uUi",
    "uPalBuf",
]

# std140: (C member type, GLSL type, size, alignment, GpuParamType)
TYPES = {
    "int": ("int32_t", 4, 4, "GPU_P_INT"),
    "uint": ("uint32_t", 4, 4, "GPU_P_UINT"),
    "ivec2": ("int32_t", 8, 8, "GPU_P_IVEC2"),
    "ivec4": ("int32_t", 16, 16, "GPU_P_IVEC4"),
    "uvec4": ("uint32_t", 16, 16, "GPU_P_UVEC4"),
}

RECT = [
    ("ivec4", "uRect", 1, "the rectangle (x0, y0, x1, y1) in pixels"),
    ("ivec2", "uTarget", 1, "the target's size in pixels"),
]

# Parameter blocks: (type, name, count, comment). Rectangle passes start with RECT (gs_hw.c rect_pass sets it).
PARAMS = {
    "Draw": [
        ("ivec2", "uSize", 1, "the target in GS pixels, margins included"),
        ("int", "uScale", 1, "pixels per GS pixel (internal resolution)"),
        ("int", "uMarg", 1, "the target's left margin in GS pixels (widescreen)"),
        ("int", "uZBits", 1, "the depth target's bits (0: none)"),
        ("uint", "uZMax", 1, "the largest Z it holds"),
        ("int", "uPass", 1, "0 no alpha test, 1 passing pixels, 2 failing ones, 3 the texture cache's check"),
    ],
    "Resolve": RECT
    + [
        ("uvec4", "uBuf", 1, "bp (blocks, page aligned), bw, psm, 1 = depth"),
        ("ivec2", "uSM", 1, "the target's scale and margin: a GS pixel is its first pixel"),
    ],
    "Load": RECT
    + [
        ("uvec4", "uBuf", 1, "bp, bw, psm, depth bits (0: colour)"),
        ("ivec2", "uSM", 1, "scale, margin: the margins load black (depth 0)"),
    ],
    "Stage": RECT,
    "Bits": RECT + [("int", "uPass", 1, "0: AND clears the bits, 1: OR sets the CPU copy's")],
    "TexDecode": RECT
    + [
        ("uvec4", "uTd", 1, "tbp | tbw << 14 | tpsm << 20, CLUT row, ta0 | ta1 << 8 | aem << 16, texel u | v << 16"),
        ("ivec2", "uTo", 1, "where that texel goes in the cache"),
    ],
    "Display": RECT
    + [
        ("uvec4", "uCa", 2, "per circuit: fbp, fbw, psm, dbx | dby << 16"),
        ("ivec4", "uCb", 2, "per circuit: x0, y0, width, lines"),
        ("uvec4", "uMode", 1, "PMODE, BGCOLOR, lines per buffer line, 0"),
        ("ivec4", "uMain", 1, "the main circuit's x0, y0, width"),
        ("ivec4", "uTex", 2, "per circuit: 1 = from uDsp0 / uDsp1, its margin, margins drawn, lines per buffer line"),
        ("ivec2", "uOut", 1, "scale, the picture's margin"),
    ],
    "ClutLoad": RECT
    + [
        ("uvec4", "uCpu", 64, "the CPU copy of the CLUT buffer: two halves per word"),
        ("uvec4", "uUnk", 4, "bit h: half h only on the GPU"),
        ("uvec4", "uLd", 1, "cbp, cpsm, entries | csa << 16 | csm << 31, TEXCLUT: cbw | cou << 6 | cov << 12"),
        ("int", "uRow", 1, "the GPU row with the halves the CPU copy lacks (-1: none)"),
    ],
    "ClutExpand": RECT
    + [
        ("uvec4", "uCpu", 64, "the CPU copy of the CLUT buffer: two halves per word"),
        ("uvec4", "uUnk", 4, "bit h: half h only on the GPU"),
        ("uvec4", "uEx", 1, "cpsm, csa, entries, TEXA: ta0 | ta1 << 8 | aem << 16"),
        ("int", "uRow", 1, "the GPU row with the halves the CPU copy lacks (-1: none)"),
    ],
    "Ui": [
        ("ivec2", "uScreen", 1, "the window in pixels"),
        ("int", "uFlip", 1, "1: the window's rows count from the bottom (GL)"),
    ],
}

# Programs: (id, params, vertex shader, fragment parts, defines, vertex layout GPU_LAYOUT_*, dual-source output)
DRAW_KIND = {0: "", 1: "CACHED", 2: "SNAP"}
PROGRAMS = []
for k in range(8):
    if k & 3 == 3:
        continue
    defs = [d for d in (DRAW_KIND[k & 3], "SINGLE" if k & 4 else "") if d]
    PROGRAMS.append((f"HWP_DRAW{k}", "Draw", "draw.vert", ["lib.glsl", "pal.glsl", "draw.frag"], defs, 1, not k & 4))
PROGRAMS += [
    ("HWP_RESOLVE", "Resolve", "rect.vert", ["resolve.frag"], [], 0, False),
    ("HWP_LOAD", "Load", "rect.vert", ["lib.glsl", "load.frag"], [], 0, False),
    ("HWP_STAGE", "Stage", "rect.vert", ["stage.frag"], [], 0, False),
    ("HWP_DISPLAY", "Display", "rect.vert", ["lib.glsl", "display.frag"], [], 0, False),
    ("HWP_TEXDECODE", "TexDecode", "rect.vert", ["lib.glsl", "pal.glsl", "texdecode.frag"], [], 0, False),
    ("HWP_BITS", "Bits", "rect.vert", ["bits.frag"], [], 0, False),
    ("HWP_CLUTLOAD", "ClutLoad", "rect.vert", ["lib.glsl", "clut.glsl", "clutload.frag"], [], 0, False),
    ("HWP_CLUTEXPAND", "ClutExpand", "rect.vert", ["lib.glsl", "clut.glsl", "clutexpand.frag"], [], 0, False),
    ("HWP_UI", "Ui", "ui.vert", ["ui.frag"], [], 2, False),  # the settings overlay on a GPU device (overlay.cpp)
]

GL_PROLOGUE = """#version 330 core
#define SLOT(n)
#define LOC(n)
#define VERTEX_ID gl_VertexID
#define GPU_VERTEX_FIXUP()
"""
VK_PROLOGUE = (
    "#version 450\n#define GPU_VULKAN 1\n"
    "#define SLOT(n) layout(set = 0, binding = n)\n#define LOC(n) layout(location = n)\n"
    "#define VERTEX_ID gl_VertexIndex\n"
    "#define GPU_VERTEX_FIXUP() gl_Position.z = gl_Position.z * 0.5 + 0.5; gl_PointSize = 1.0\n"
    + "".join(f"#define {s} {i + 1}\n" for i, s in enumerate(SLOTS))
)


def layout(params):
    """std140 offsets of the members and the block's size (a multiple of 16)."""
    out, at = [], 0
    for t, name, count, comment in params:
        _, size, align, _ = TYPES[t]
        if count > 1:
            align = max(align, 16)
            size = 16 * count if size <= 16 else size * count
        at = (at + align - 1) // align * align
        out.append((t, name, count, comment, at, size))
        at += size
    return out, (at + 15) // 16 * 16


def glsl_params(params, vulkan):
    lines = []
    for t, name, count, comment in params:
        arr = f"[{count}]" if count > 1 else ""
        lines.append(f"    {t} {name}{arr}; // {comment}" if vulkan else f"uniform {t} {name}{arr}; // {comment}")
    if vulkan:
        return "layout(std140, set = 0, binding = 0) uniform P {\n" + "\n".join(lines) + "\n};\n"
    return "\n".join(lines) + "\n"


def source(prog, stage, vulkan):
    _, params, vs, fs, defs, _, _ = prog
    text = VK_PROLOGUE if vulkan else GL_PROLOGUE
    text += "".join(f"#define {d}\n" for d in defs)
    text += glsl_params(PARAMS[params], vulkan)
    parts = [vs] if stage == "vert" else fs
    for p in parts:
        text += (SRC / p).read_text()
    return text


def compile_check(text, stage, vulkan, tmp):
    """Compiles with glslangValidator; returns the SPIR-V words (Vulkan) or None (GL, checked only)."""
    exe = shutil.which("glslangValidator")
    if exe is None:
        sys.exit("shaders: glslangValidator not found (package glslang)")
    src = Path(tmp) / f"s.{stage}"
    src.write_text(text)
    spv = Path(tmp) / "s.spv"
    cmd = [exe, "-S", stage, str(src)]
    if vulkan:
        cmd = [exe, "-V", "--target-env", "vulkan1.1", "-g0", "-S", stage, "-o", str(spv), str(src)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        numbered = "\n".join(f"{i + 1:4} {ln}" for i, ln in enumerate(text.splitlines()))
        sys.exit(f"shaders: {'Vulkan' if vulkan else 'GL'} {stage} failed:\n{r.stdout}{r.stderr}\n{numbered}")
    if not vulkan:
        return None
    data = spv.read_bytes()
    return [int.from_bytes(data[i : i + 4], "little") for i in range(0, len(data), 4)]


def c_string(text):
    out = []
    for ln in text.splitlines():
        esc = ln.replace("\\", "\\\\").replace('"', '\\"')
        out.append(f'    "{esc}\\n"')
    return "\n".join(out)


def c_words(words):
    rows = []
    for i in range(0, len(words), 8):
        rows.append("    " + ", ".join(f"0x{w:08X}u" for w in words[i : i + 8]) + ",")
    return "\n".join(rows)


def slot_mask(prog):
    """The slots a program's shaders read (their SLOT(U_X) samplers)."""
    _, _, vs, fs, _, _, _ = prog
    names = set()
    for part in [vs, *fs]:
        names |= set(re.findall(r"SLOT\((U_\w+)\)", (SRC / part).read_text()))
    return sum(1 << SLOTS.index(n) for n in names)


def inputs_hash():
    h = hashlib.sha256(GENERATOR.read_bytes())
    for p in sorted(SRC.iterdir()):
        h.update(p.name.encode())
        h.update(p.read_bytes())
    return h.hexdigest()[:16]


def generate():
    digest = inputs_hash()
    defs = [
        f"/* Generated by port/tools/shaders.py from port/src/shaders/ (inputs {digest}): do not edit. */",
        "#ifndef PORT_GPU_PROGRAMS_H",
        "#define PORT_GPU_PROGRAMS_H",
        "#include <stdint.h>",
        "#ifdef __cplusplus /* (overlay.cpp) */",
        "#define GPU_STATIC_ASSERT static_assert",
        "#else",
        "#define GPU_STATIC_ASSERT _Static_assert",
        "#endif",
        "",
        "enum { " + ", ".join(f"{s} = {i}" for i, s in enumerate(SLOTS)) + ", U_N };",
        "enum { " + ", ".join(p[0] for p in PROGRAMS) + ", HWP_N };",
        "",
    ]
    out = [
        f"/* Generated by port/tools/shaders.py from port/src/shaders/ (inputs {digest}): do not edit. */",
        "#ifndef PORT_GS_SHADERS_INL_H",
        "#define PORT_GS_SHADERS_INL_H",
        '#include "gpu.h"',
        '#include "gpu_programs.h"',
        "",
        "static const char *const kHwSlotNames[U_N] = {" + ", ".join(f'"{n}"' for n in SLOT_NAMES) + "};",
        "static const uint8_t kHwSlotKinds[U_N] = {" + ", ".join(str(SLOT_KINDS[s]) for s in SLOTS) + "};",
        "",
    ]
    for name, params in PARAMS.items():
        members, size = layout(params)
        defs.append(f"typedef struct Hw{name}P {{ /* std140 */")
        at, pad = 0, 0
        for t, mname, count, comment, off, msize in members:
            if off > at:
                defs.append(f"    uint8_t pad{pad}[{off - at}];")
                pad += 1
            ctype, tsize, _, _ = TYPES[t]
            n = (16 if count > 1 else tsize) // 4 * count
            arr = f"[{n}]" if n > 1 else ""
            defs.append(f"    {ctype} {mname[1].lower() + mname[2:]}{arr}; /* {mname}: {comment} */")
            at = off + msize
        if size > at:
            defs.append(f"    uint8_t pad{pad}[{size - at}];")
        defs.append(f"}} Hw{name}P;")
        defs.append(f'GPU_STATIC_ASSERT(sizeof(Hw{name}P) == {size}, "Hw{name}P: std140 size");')
        defs.append("")
        out.append(f"static const GpuParam kHw{name}Members[] = {{")
        for t, mname, count, _, off, _ in members:
            out.append(f'    {{"{mname}", {TYPES[t][3]}, {count}, {off}}},')
        out.append("};")
        out.append("")
    with tempfile.TemporaryDirectory() as tmp:
        for prog in PROGRAMS:
            pid = prog[0].lower()
            for stage in ("vert", "frag"):
                gl = source(prog, stage, False)
                compile_check(gl, stage, False, tmp)
                words = compile_check(source(prog, stage, True), stage, True, tmp)
                out.append(f"static const char k_{pid}_gl_{stage}[] =\n{c_string(gl)};")
                out.append(f"static const uint32_t k_{pid}_vk_{stage}[] = {{\n{c_words(words)}\n}};")
    out.append("")
    out.append("static const GpuProgram kHwPrograms[HWP_N] = {")
    for prog in PROGRAMS:
        pid, params, _, _, _, vertex, dual = prog
        p = pid.lower()
        out.append(
            f'    {{"{pid[4:].lower()}", k_{p}_gl_vert, k_{p}_gl_frag, k_{p}_vk_vert, '
            f"sizeof k_{p}_vk_vert / 4, k_{p}_vk_frag, sizeof k_{p}_vk_frag / 4, sizeof(Hw{params}P), "
            f"kHw{params}Members, sizeof kHw{params}Members / sizeof kHw{params}Members[0], {vertex}, {int(dual)}, "
            f"0x{slot_mask(prog):X}u}},"
        )
    out.append("};")
    out.append("")
    out.append("#endif")
    defs.append("#endif")
    return "\n".join(out) + "\n", "\n".join(defs) + "\n"


def current_digest():
    if not OUT.exists() or not OUT_DEFS.exists():
        return None
    first = OUT.read_text().split("\n", 1)[0]
    return first.split("(inputs ")[1].split(")")[0] if "(inputs " in first else None


def main():
    if "--check" in sys.argv[1:]:
        ok = current_digest() == inputs_hash()
        print("shaders: header current" if ok else "shaders: header stale (run port/tools/shaders.py)")
        sys.exit(0 if ok else 1)
    if current_digest() == inputs_hash() and "--force" not in sys.argv[1:]:
        return
    text, defs = generate()
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT_DEFS.write_text(defs)
    OUT.write_text(text)
    print(f"shaders: wrote {OUT.relative_to(ROOT)}")


if __name__ == "__main__":
    main()
