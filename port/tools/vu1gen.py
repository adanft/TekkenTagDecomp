#!/usr/bin/env python3
"""The game's VU1 microprograms in C (old-hw-perf T5): reads src/vu1/vu1.vsm (the boot packet's listing, assembled by
scripts/vuasm.py exactly as the matching build makes build/vu/vu1.bin) and writes port/src/vu1_native_inl.h, one C
function per program (one per included listing), for Vu1_RunNative (vu_fast.c).

Usage: python3 port/tools/vu1gen.py            write the header when its text changed (port/tools/build.py runs it)
       python3 port/tools/vu1gen.py --check    exit 1 when the header is not what the listings give (the test)
       python3 port/tools/vu1gen.py --stdout   print it

Each instruction becomes the statements run_fast (port/src/vu_fast.c) runs for it, with its fields as constants and
in its order: the step, the I bit, the upper result (MAC or clipping flags queued), the lower half reading its
operands, the upper result written. What goes away is the fetch / compare / decode and the two dispatches per
instruction; and, none of it visible in the results, the registers live in locals while the program runs (written
back at its end and where it hands over), and the add / multiply's operand mapping (v4_op_in) is left out for an
operand that a dataflow analysis over the program shows is its own image on every path (translate(), clean()).
Control flow:
  - a branch's condition is taken from the vi registers before its delay slot, the delay slot runs, then the jump
    (branch targets are static: there is no jr / jalr in the VU1 listings; a program with one is not translated);
  - the E bit: its delay slot runs (a branch there, or with the E bit, does not jump, as in run_fast), the unit stops
    with pc after the delay slot (where MSCNT continues: each such slot is an entry of the program too);
  - a jump backward first checks the step count: near run_fast's cap (2^22 steps) the program hands over to the
    interpreter at that instruction (run_fast with the steps so far), which then stops where it would have;
  - flow that leaves the program's micro-memory range hands over to the interpreter the same way.
Constructs the interpreter runs differently from this flow (a branch or an E bit in a branch's delay slot, an E bit's
delay slot outside the program, jr / jalr) make the generator leave that program to the interpreter; it says so.
The output depends only on the listings (deterministic)."""
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
import vuasm  # noqa: E402

LISTING = ROOT / "src/vu1/vu1.vsm"
OUT = ROOT / "port/src/vu1_native_inl.h"
MM = 0x7FF            # VU1 micro memory: 2048 instructions
CAP_SLACK = 2 * 2048 + 8  # steps that can run between two step-count checks: every instruction once, with a delay
                          # slot copy each (vu_fast.c N1_CAPN)

# ------------------------------------------------------------------------------------------------ decoding
# vu_fast.c decode() / decode_upper() / decode_lower(), field for field.

K_OP = ["add"] * 4 + ["sub"] * 4 + ["madd"] * 4 + ["msub"] * 4 + ["max"] * 4 + ["min"] * 4 + \
    ["mul"] * 5 + ["max", "mul", "min", "add", "madd", "add", "madd", "sub", "msub", "sub", "msub", "add", "madd",
                   "mul", "max", "sub", "msub", "opmsub", "min"]
assert len(K_OP) == 0x30
BRANCHES = ("b", "bal", "jr", "jalr", "ibeq", "ibne", "ibltz", "ibgtz", "iblez", "ibgez")


def decode_upper(o, hi):
    op, sp = hi & 0x3F, ((hi >> 6) & 31) << 2 | (hi & 3)
    o["tgt"] = None
    if (hi & 0x07FFFFFF) == 0x2FF:
        o["up"] = "nop"
        return
    k = op if op < 0x3C else sp
    if (op < 0x3C and k >= 0x30) or (op >= 0x3C and (k >= 0x30 or k == 0x2B)):
        o["up"] = "unknown"
        o["bc"] = op if op < 0x3C else 64 + (sp & 63)
        return
    if op >= 0x3C and k == 0x2F:
        o["up"] = "nop"
        return
    o["bk"] = "bc"
    if k >= 0x28:
        o["bk"] = "vec"
    elif k >= 0x1C:
        o["bk"] = "q" if k == 0x1C or (k >= 0x20 and ((k - 0x20) & 2) == 0) else "i"
    o["up"] = K_OP[k]
    o["tgt"] = "fd" if op < 0x3C else "acc"
    if op >= 0x3C:
        if 0x10 <= k < 0x18:
            o["up"] = "itof" if k < 0x14 else "ftoi"
            o["bc"] = (0, 4, 12, 15)[k & 3]
            o["tgt"] = "ft"
        elif k == 0x1D:
            o["up"], o["tgt"] = "abs", "ft"
        elif k == 0x1F:
            o["up"], o["tgt"] = "clip", None
        elif k == 0x2E:
            o["up"] = "opmula"
    if o["up"] in ("opmula", "opmsub"):
        o["dest"], o["bk"] = 0xE, "vec"
    if (o["tgt"] == "fd" and o["fd"] == 0) or (o["tgt"] == "ft" and o["ft"] == 0):
        o["tgt"] = None  # vf0 is not written


LOWER_MAIN = {0x00: "lq", 0x01: "sq", 0x04: "ilw", 0x05: "isw", 0x08: "iaddiu", 0x09: "isubiu", 0x10: "fceq",
              0x11: "fcset", 0x12: "fcand", 0x13: "fcor", 0x18: "fmeq", 0x1A: "fmand", 0x1B: "fmor", 0x1C: "fcget",
              0x20: "b", 0x21: "bal", 0x24: "jr", 0x25: "jalr", 0x28: "ibeq", 0x29: "ibne", 0x2C: "ibltz",
              0x2D: "ibgtz", 0x2E: "iblez", 0x2F: "ibgez"}
LOWER_INT = {0x30: "iadd", 0x31: "isub", 0x32: "iaddi", 0x34: "iand", 0x35: "ior"}
LOWER_SP = {0x30: "move", 0x31: "mr32", 0x34: "lqi", 0x35: "sqi", 0x36: "lqd", 0x37: "sqd", 0x38: "div",
            0x39: "sqrt", 0x3A: "rsqrt", 0x3B: "waitq", 0x3C: "mtir", 0x3D: "mfir", 0x3E: "ilwr", 0x3F: "iswr",
            0x64: "mfp", 0x68: "xtop", 0x69: "xitop", 0x6C: "xgkick", 0x70: "esadd", 0x71: "ersadd", 0x72: "eleng",
            0x73: "erleng", 0x74: "eatanxy", 0x75: "eatanxz", 0x76: "esum", 0x78: "esqrt", 0x79: "ersqrt",
            0x7A: "ercpr", 0x7B: "waitp", 0x7D: "eatan"}


def decode_lower(o, lo, pc):
    lop, f, sp = lo >> 25, lo & 0x3F, ((lo >> 6) & 31) << 2 | (lo & 3)
    imm11 = (lo & 0x7FF) - ((lo & 0x400) << 1)
    o.update(ld=(lo >> 21) & 15, is_=(lo >> 11) & 31, it=(lo >> 16) & 31, id=(lo >> 6) & 31, fsf=(lo >> 21) & 3,
             ftf=(lo >> 23) & 3, imm=imm11, aux=(pc + 1 + imm11) & MM)
    if lop in LOWER_MAIN:
        o["lw"] = LOWER_MAIN[lop]
        if lop in (0x08, 0x09):
            o["imm"] = ((lo >> 10) & 0x7800) | (lo & 0x7FF)
        elif 0x10 <= lop <= 0x13:
            o["imm"] = lo & 0xFFFFFF
        return
    if lop != 0x40:
        o["lw"], o["imm"] = "unknown", 128 + (lop & 63)
        return
    if f < 0x3C:
        o["lw"] = LOWER_INT.get(f, "unknown")
        if f == 0x32:
            o["imm"] = ((lo >> 6) & 31) - (((lo >> 6) & 16) << 1)
        elif o["lw"] == "unknown":
            o["imm"] = 128 + f
        return
    o["imm"] = 128 + 64 + (sp & 63)
    o["lw"] = LOWER_SP.get(sp, "unknown")


def decode(pc, lo, hi):
    o = dict(pc=pc, lo=lo, hi=hi, dest=(hi >> 21) & 15, ft=(hi >> 16) & 31, fs=(hi >> 11) & 31, fd=(hi >> 6) & 31,
             bc=hi & 3, bk="vec", ibit=bool(hi >> 31), ebit=bool(hi & 0x40000000))
    decode_upper(o, hi)
    if (hi & 0x80000000) or lo == 0x8000033C:
        o.update(lw="none", aux=0, imm=0, ld=0, is_=0, it=0, id=0, fsf=0, ftf=0)
    else:
        decode_lower(o, lo, pc)
    return o


# ---------------------------------------------------------------------------------------------- the programs

def blocks_of(data):
    """(address, [(lo, hi), ...]) of the MPG codes of an assembled listing without DMA tags."""
    words = struct.unpack(f"<{len(data) // 4}I", data)
    out, i = [], 0
    while i < len(words):
        code = words[i]
        n = vuasm.vif_data_words(code)
        if code >> 24 & 0x7F == 0x4A:
            out.append((code & 0xFFFF, [(words[j], words[j + 1]) for j in range(i + 1, i + 1 + n, 2)]))
        i += 1 + n
    return out


def programs():
    """[(name, start slot, [(lo, hi), ...])]: one per listing vu1.vsm includes, in its order, checked against the
    whole packet's MPG blocks."""
    whole = [(a, code) for a, code in vuasm.mpg_blocks(vuasm.assemble(LISTING))]
    names = [line.split('"')[1] for line in LISTING.read_text().splitlines() if line.strip().startswith(".include")]
    progs, k, used = [], 0, {}
    for name in names:
        blocks = blocks_of(vuasm.assemble(LISTING.parent / name))
        words, start = [], blocks[0][0]
        for addr, ins in blocks:
            if addr != start + len(words):
                raise SystemExit(f"vu1gen: {name}: MPG blocks not contiguous")
            raw = b"".join(struct.pack("<II", lo, hi) for lo, hi in ins)
            if k >= len(whole) or whole[k] != (addr, raw):
                raise SystemExit(f"vu1gen: {name}: block {addr:#x} differs from vu1.vsm's")
            k += 1
            words += ins
        for s in range(start, start + len(words)):
            if s in used:
                raise SystemExit(f"vu1gen: {name}: slot {s:#x} also loaded by {used[s]}")
            used[s] = name
        progs.append((Path(name).stem, start, words))
    if k != len(whole):
        raise SystemExit("vu1gen: vu1.vsm has MPG blocks outside its included listings")
    return progs


def fnv(words):
    h = 0xCBF29CE484222325
    for b in b"".join(struct.pack("<II", lo, hi) for lo, hi in words):
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


class Refused(Exception):
    pass


# ------------------------------------------------------------------------------------------------- emitting

def vi(r):
    r &= 15
    return "0" if r == 0 else f"vi[{r}]"


def setvi(r, v):
    """SETVI: nothing (the value not even worked out) for vi0."""
    return "" if r & 15 == 0 else f"vi[{r & 15}] = (uint16_t)({v}); "


def lanes(ld):
    return [c for c in range(4) if ld >> (3 - c) & 1]


def mem(base, off=0):
    """MEMQ(base + off): a constant address when the base is vi0."""
    if base & 15 == 0:
        return f"u->data + {((off & 0xFFFFFFFF) & 0x3FF) * 16}"
    return f"N1_MEM((int32_t){vi(base)} + {off})" if off else f"N1_MEM({vi(base)})"


def clean(w):
    """Whether a word is its own image under the add / multiply's operand mapping (vu_simd_inl.h v4_op_in): exponent 255
    becomes the largest number, exponent 0 a zero of its sign; so not exponent 255, and exponent 0 only as a zero."""
    e = w >> 23 & 0xFF
    return e != 255 and not (e == 0 and w & 0x7FFFFF)


def operands(o, st):
    """(code, clean) of the upper half's two operands; clean: every lane (or the broadcast one) is known to be its own
    image under the mapping (st: the cleanliness analysis's state before the instruction, translate())."""
    fs, ft, v = o["fs"], o["ft"], st["v"]
    a = (f"v[{fs}]", v[fs] == 15)
    bk = o["bk"]
    if bk == "vec":
        b = (f"v[{ft}]", v[ft] == 15)
    elif bk == "bc":
        b = (f"N1_BC({ft}, {o['bc']})", bool(v[ft] >> (3 - o["bc"]) & 1))
    else:
        b = ("N1_Q", False) if bk == "q" else ("N1_I", st["i"])
    return a, b


def mapped(x):
    """An operand of the host's add / multiply: mapped (v4_op_in) unless known to be its own image already."""
    return x[0] if x[1] else f"N1_IN({x[0]})"


def upper(o, st):
    """(statements computing r and queueing flags, statement writing the result). v4_add / v4_sub / v4_mul are
    written out as the mapping of each operand (N1_IN) and the host's operation, the mapping left out for an operand
    the analysis knows is its own image (a result of an add or multiply: rounded toward zero and flushed to zero, it
    never has exponent 255 nor exponent 0 with a fraction)."""
    up, fs, ft = o["up"], o["fs"], o["ft"]
    if up == "nop":
        return "", ""
    if up == "unknown":
        return f"u->unknown[0][{o['bc']}]++; ", ""
    a, b = operands(o, st) if up in ("add", "sub", "mul", "madd", "msub", "max", "min") else \
        ((f"v[{fs}]", st["v"][fs] == 15), None)
    acc = ("acc", st["acc"] == 15)
    mac = f" N1_MAC({o['dest']});"
    if up in ("add", "sub", "mul"):
        s = f"r = N1_{up.upper()}({mapped(a)}, {mapped(b)});{mac}"
    elif up in ("madd", "msub"):
        s = f"r = N1_{'ADD' if up == 'madd' else 'SUB'}({mapped(acc)}, N1_MUL({mapped(a)}, {mapped(b)}));{mac}"
    elif up in ("opmula", "opmsub"):
        prod = f"N1_MUL({mapped((f'N1_YZX({fs})', a[1]))}, {mapped((f'N1_ZXY({ft})', st['v'][ft] == 15))})"
        s = f"r = {prod};{mac}" if up == "opmula" else f"r = N1_SUB({mapped(acc)}, {prod});{mac}"
    elif up in ("max", "min"):
        s = f"r = v4_{up}({a[0]}, {b[0]});"
    elif up == "abs":
        s = f"r = _mm_and_si128({a[0]}, V4_SET1(0x7FFFFFFF));"
    elif up in ("itof", "ftoi"):
        s = f"r = v4_{up}({a[0]}, {o['bc']});"
    elif up == "clip":
        return f"n1_clip(u, v[{fs}], v[{ft}], cycle); ", ""
    else:
        raise AssertionError(up)
    tgt = o["tgt"]
    if tgt is None:
        return s + " ", ""
    p = "acc" if tgt == "acc" else f"v[{o[tgt]}]"
    d = o["dest"]
    return s + " ", (f"{p} = r;" if d == 15 else f"{p} = N1_SEL({d}, r, {p});")


def transfer(o, st):
    """The cleanliness state after the instruction (per register, the lanes known to be their own image under the
    operand mapping, x = bit 3; acc; I): run_fast's order, the lower half's writes, then the upper result."""
    v, acc, i = list(st["v"]), st["acc"], st["i"]
    if o["ibit"]:
        i = clean(o["lo"])
    up, lw, it, is_, ld = o["up"], o["lw"], o["it"], o["is_"], o["ld"]
    res = 0
    if up in ("add", "sub", "mul", "madd", "msub", "opmula", "opmsub", "itof"):
        res = 15
    elif up in ("max", "min"):
        a, b = operands(o, dict(st, i=i))
        bl = {"vec": st["v"][o["ft"]], "bc": 15 if b[1] else 0, "q": 0, "i": 15 if b[1] else 0}[o["bk"]]
        res = st["v"][o["fs"]] & bl
    elif up == "abs":
        res = st["v"][o["fs"]]
    if lw in ("lq", "lqi", "lqd", "mfir", "mfp") and it:
        v[it] &= ~ld & 15
    elif lw == "move" and it:
        v[it] = (v[it] & ~ld & 15) | (st["v"][is_] & ld)
    elif lw == "mr32" and it:
        src = st["v"][is_]
        rot = sum(1 << (3 - c) for c in range(4) if src >> (3 - ((c + 1) & 3)) & 1)
        v[it] = (v[it] & ~ld & 15) | (rot & ld)
    tgt, d = o["tgt"], o["dest"]
    if tgt == "acc":
        acc = (acc & ~d & 15) | (res & d)
    elif tgt is not None:
        v[o[tgt]] = (v[o[tgt]] & ~d & 15) | (res & d)
    return {"v": tuple(v), "acc": acc, "i": i}


def meet(a, b):
    if a is None:
        return b
    return {"v": tuple(x & y for x, y in zip(a["v"], b["v"])), "acc": a["acc"] & b["acc"], "i": a["i"] and b["i"]}


# where a run starts: nothing known but vf0 (Vu1_RunNative runs a program in C only with vf0 = 0, 0, 0, 1)
ENTRY = {"v": (15,) + (0,) * 31, "acc": 0, "i": False}


def lower(o, mode):
    """The lower half's statements. mode: "run" (a branch's condition into t), "link" (a branch that does not jump:
    only BAL's / JALR's link register)."""
    lw, it, is_, ld, imm = o["lw"], o["it"], o["is_"], o["ld"], o["imm"]
    fsf, ftf, pc = o["fsf"], o["ftf"], o["pc"]
    link = f"{(pc + 2) & MM}"
    if lw == "none":
        return ""
    if lw in BRANCHES:
        if lw in ("bal", "jalr"):
            if lw == "jalr" and mode == "run":
                raise Refused("jalr")
            return setvi(it, link)
        if mode == "link" or lw == "b":
            return ""
        if lw == "jr":
            raise Refused("jr")
        cond = {"ibeq": f"{vi(it)} == {vi(is_)}", "ibne": f"{vi(it)} != {vi(is_)}",
                "ibltz": f"(int16_t){vi(is_)} < 0", "ibgtz": f"(int16_t){vi(is_)} > 0",
                "iblez": f"(int16_t){vi(is_)} <= 0", "ibgez": f"(int16_t){vi(is_)} >= 0"}[lw]
        return f"t = {cond}; "
    if lw == "lq":
        return f"v[{it}] = N1_LQ({mem(is_, imm)}, v[{it}], {ld}); " if it else ""
    if lw == "sq":
        return f"N1_SQ({mem(it, imm)}, v[{is_}], {ld}); "
    if lw in ("ilw", "ilwr"):
        ls = lanes(ld)
        if not ls or it & 15 == 0:
            return ""
        return setvi(it, f"N1_W({mem(is_, imm if lw == 'ilw' else 0)}, {ls[-1]})")
    if lw in ("isw", "iswr"):
        return f"N1_ISW({mem(is_, imm if lw == 'isw' else 0)}, {vi(it)}, {ld}); " if lanes(ld) else ""
    if lw == "iaddiu":
        return setvi(it, f"{vi(is_)} + {imm}" if is_ & 15 else f"{imm}")
    if lw == "isubiu":
        return setvi(it, f"{vi(is_)} - {imm}")
    if lw == "fceq":
        return "clip_now(u, cycle); " + setvi(1, f"(u->clip & 0xFFFFFF) == {imm}u")
    if lw == "fcset":
        return f"u->clip = u->clipLatest = {imm}u; u->clipCount = 0; "
    if lw == "fcand":
        return "clip_now(u, cycle); " + setvi(1, f"(u->clip & {imm}u) != 0")
    if lw == "fcor":
        return "clip_now(u, cycle); " + setvi(1, f"((u->clip | {imm}u) & 0xFFFFFF) == 0xFFFFFF")
    if lw == "fcget":
        return "clip_now(u, cycle); " + setvi(it, "u->clip & 0xFFF")
    if lw == "fmeq":
        return "N1_MACSYNC(); " + setvi(it, f"(mac_now(u) & 0xFFFF) == ({vi(is_)} & 0xFFFF)")
    if lw == "fmand":
        return "N1_MACSYNC(); " + setvi(it, f"mac_now(u) & {vi(is_)}")
    if lw == "fmor":
        return "N1_MACSYNC(); " + setvi(it, f"mac_now(u) | {vi(is_)}")
    if lw in ("iadd", "isub", "iand", "ior"):
        opr = {"iadd": "+", "isub": "-", "iand": "&", "ior": "|"}[lw]
        return setvi(o["id"], f"{vi(is_)} {opr} {vi(o['it'])}")
    if lw == "iaddi":
        return setvi(it, f"{vi(is_)} + {imm}" if is_ & 15 else f"{imm}")
    if lw == "move":
        return f"v[{it}] = N1_SEL({ld}, v[{is_}], v[{it}]); " if it and lanes(ld) else ""
    if lw == "mr32":
        return f"v[{it}] = N1_SEL({ld}, N1_ROT(v[{is_}]), v[{it}]); " if it and lanes(ld) else ""
    if lw == "lqi":
        load = f"v[{it}] = N1_LQ(m, v[{it}], {ld}); " if it else ""
        return f"{{ const uint8_t *m = {mem(is_)}; {load}{setvi(is_, f'{vi(is_)} + 1')}}} "
    if lw == "sqi":
        return f"{{ uint8_t *m = {mem(it)}; N1_SQ(m, v[{is_}], {ld}); {setvi(it, f'{vi(it)} + 1')}}} "
    if lw == "lqd":
        load = f"v[{it}] = N1_LQ({mem(is_)}, v[{it}], {ld}); " if it else ""
        return setvi(is_, f"{vi(is_)} - 1") + load
    if lw == "sqd":
        return setvi(it, f"{vi(it)} - 1") + f"N1_SQ({mem(it)}, v[{is_}], {ld}); "
    if lw == "div":
        return f"QSETF(v1_div(N1_LANE({is_}, {fsf}), N1_LANE({it}, {ftf})), 7); "
    if lw == "sqrt":
        return f"QSETF(v1_sqrt(N1_LANE({it}, {ftf})), 7); "
    if lw == "rsqrt":
        return f"QSETF(v1_div(N1_LANE({is_}, {fsf}), v1_sqrt(N1_LANE({it}, {ftf}))), 13); "
    if lw == "waitq":
        return "N1_WAITQ(); "
    if lw == "mtir":
        return setvi(it, f"N1_LANE({is_}, {fsf})")
    if lw == "mfir":
        return (f"v[{it}] = N1_SEL({ld}, V4_SET1((uint32_t)(int32_t)(int16_t){vi(is_)}), v[{it}]); "
                if it and lanes(ld) else "")
    if lw == "mfp":
        return "p_now(u, cycle); " + (f"v[{it}] = N1_SEL({ld}, V4_SET1(u->p), v[{it}]); " if it and lanes(ld) else "")
    if lw == "xtop":
        return setvi(it, "u->top")
    if lw == "xitop":
        return setvi(it, "u->itop")
    if lw == "xgkick":
        return f"N1_KICK({vi(is_)}); "
    efu = {"esadd": (f"n1_esum2(v[{is_}])", 11), "ersadd": (f"v1_div(0x3F800000u, n1_esum2(v[{is_}]))", 18),
           "eleng": (f"v1_sqrt(n1_esum2(v[{is_}]))", 18),
           "erleng": (f"v1_div(0x3F800000u, v1_sqrt(n1_esum2(v[{is_}])))", 24),
           "eatanxy": (f"n1_eatanxy(v[{is_}], 1)", 54), "eatanxz": (f"n1_eatanxy(v[{is_}], 2)", 54),
           "esum": (f"n1_esum(v[{is_}])", 12), "esqrt": (f"v1_sqrt(N1_LANE({is_}, {fsf}))", 12),
           "ersqrt": (f"v1_div(0x3F800000u, v1_sqrt(N1_LANE({is_}, {fsf})))", 18),
           "ercpr": (f"v1_div(0x3F800000u, N1_LANE({is_}, {fsf}))", 12),
           "eatan": (f"n1_eatan(N1_LANE({is_}, {fsf}))", 54)}
    if lw in efu:
        return f"PSETF({efu[lw][0]}, {efu[lw][1]}); "
    if lw == "waitp":
        return "N1_WAITP(); "
    if lw == "unknown":
        return f"u->unknown[1][{imm - 128}]++; "
    raise AssertionError(lw)


def step(o, st, mode="run"):
    """One instruction, run_fast's order: the step, I, the upper result, the lower half, the upper result written.
    st: the cleanliness state before it."""
    up, write = upper(o, dict(st, i=clean(o["lo"])) if o["ibit"] else st)
    s = "N1_T; " + (f"u->i = 0x{o['lo']:08X}u; " if o["ibit"] else "") + up + lower(o, mode) + write
    return s.rstrip()


def translate(name, start, words):
    """(C text of the program's function, its entries) or raises Refused."""
    end = start + len(words)
    if 2 * len(words) + 8 > CAP_SLACK:
        raise Refused("longer than the step-count check allows for")
    ops = {start + k: decode(start + k, lo, hi) for k, (lo, hi) in enumerate(words)}
    inside = lambda p: start <= p < end  # noqa: E731
    is_branch = lambda p: ops[p]["lw"] in BRANCHES  # noqa: E731
    entries = [start] + [p + 2 for p in ops if ops[p]["ebit"] and inside(p + 2)]
    entries = sorted(set(entries), key=lambda p: (p != start, p))
    # the instructions reached from the entries other than as a delay slot ("stream" positions)
    stream, todo, targets = set(), list(entries), set()
    while todo:
        p = todo.pop()
        if p in stream or not inside(p):
            continue
        stream.add(p)
        o = ops[p]
        if o["ebit"] or is_branch(p):
            d = p + 1
            if not inside(d):
                raise Refused(f"the delay slot of {p:#05x} is outside the program")
            if ops[d]["ebit"] and not o["ebit"]:
                raise Refused(f"E bit in the delay slot of the branch at {p:#05x}")
            if is_branch(d) and not o["ebit"]:
                raise Refused(f"branch in the delay slot of the branch at {p:#05x}")
        if o["ebit"]:
            continue
        if is_branch(p):
            if o["lw"] in ("jr", "jalr"):
                raise Refused(f"{o['lw']} at {p:#05x}")
            targets.add(o["aux"])
            todo.append(o["aux"])
            if o["lw"] not in ("b", "bal"):
                todo.append(p + 2)
        else:
            todo.append(p + 1)
    order = sorted(stream)
    # the cleanliness analysis: the state at each stream position, the meet over the paths reaching it (iterated until
    # nothing changes; the states only lose lanes, so it ends)
    state = {p: (ENTRY if p in entries else None) for p in stream}
    work = sorted(stream)
    while work:
        p = work.pop()
        o, st = ops[p], state[p]
        if st is None:
            continue
        out = transfer(o, st)
        if o["ebit"]:
            continue
        succ = [p + 1]
        if is_branch(p):
            out = transfer(ops[p + 1], out)
            succ = [o["aux"]] + ([p + 2] if o["lw"] not in ("b", "bal") else [])
        for q in succ:
            if q in stream:
                new = meet(state[q], out)
                if new != state[q]:
                    state[q] = new
                    work.append(q)
    used = set(entries[1:]) | {entries[0]}
    bails = []
    body = []

    def go(t, backward):
        if inside(t) and t in stream:
            used.add(t)
            if backward:
                bails.append(t)  # (N1_CAP hands over through the same exit)
            return (f"N1_CAP(0x{t:03X}); " if backward else "") + f"goto L_{t:03X};"
        bails.append(t)
        return f"N1_BAIL(0x{t:03X});"

    for i, p in enumerate(order):
        o = ops[p]
        nxt = order[i + 1] if i + 1 < len(order) else None
        lines = []
        if o["ebit"]:
            lines.append(step(o, state[p], "link"))
            lines.append(step(ops[p + 1], transfer(o, state[p]), "link") + "  /* delay slot */")
            lines.append(f"u->pc = 0x{(p + 2) & MM:03X}; goto end;")
        elif is_branch(p):
            lines.append(step(o, state[p], "run"))
            lines.append(step(ops[p + 1], transfer(o, state[p]), "run") + "  /* delay slot */")
            t = o["aux"]
            if o["lw"] in ("b", "bal"):
                lines.append(go(t, t <= p + 1))
            else:
                lines.append(f"if (t) {{ {go(t, t <= p + 1)} }}")
                if nxt != p + 2:
                    lines.append(go(p + 2, False))
        else:
            lines.append(step(o, state[p], "run"))
            if nxt != p + 1:
                lines.append(go(p + 1, False))
        body.append((p, lines))
    out = [f"/* {name}.vsm: slots 0x{start:03X}-0x{end - 1:03X} */",
           f"static __attribute__((noinline)) int n1_{name}(VuCore *u, int entry, uint32_t cap) {{", "    N1_ENTER;", "    switch (entry) {"]
    for k, p in enumerate(entries):
        out.append(f"    {'default' if k == 0 else f'case {k}'}: goto L_{p:03X};")
    out.append("    }")
    for p, lines in body:
        if p in used:
            out.append(f"L_{p:03X}:")
        out.append(f"    /* {p:03X} */ {lines[0]}")
        out += [f"              {ln}" for ln in lines[1:]]
    out += ["    N1_END;"] + (["    N1_BAILOUT;"] if bails else []) + ["}", ""]
    return "\n".join(out), entries


HEAD = """/*
 * GENERATED by port/tools/vu1gen.py from src/vu1/vu1.vsm (port/tools/build.py writes it when the listings change;
 * tests/test_port_gs.py checks that it is current). Do not edit: change the generator.
 *
 * The game's VU1 microprograms in C (old-hw-perf T5), for Vu1_RunNative (vu_fast.c, which includes this file and
 * defines the N1_* notation): one function per program, one line per instruction with what run_fast does for it
 * (vu1gen.py's header says how). gVu1NativeProg: each program's micro-memory slots and the FNV-1a hash of their words
 * (gs_vu1.c runs a program in C only while micro memory holds these words); gVu1NativeEntry: where a run may start
 * (MSCAL at the program's first slot, MSCNT after one of its E bits); gVu1NativeWords: the words, slot by slot (lower
 * word first), for the self-test and gs_vu1.c's spot check.
 */
"""


def generate():
    progs = programs()
    funcs, table, entry_rows, word_rows, notes = [], [], [], [], []
    for name, start, words in progs:
        try:
            text, entries = translate(name, start, words)
        except Refused as e:
            notes.append(f"{name}.vsm (0x{start:03X}): left to the interpreter: {e}")
            continue
        funcs.append(text)
        k = len(table)
        table.append((start, len(words), fnv(words), name))
        for e, p in enumerate(entries):
            entry_rows.append((p, k, e))
        word_rows += words
    out = [HEAD]
    if notes:
        out.append("/* " + "\n   ".join(notes) + " */\n")
    out += funcs
    out.append(f"const int gVu1NativeProgs = {len(table)};")
    out.append("const Vu1NativeProg gVu1NativeProg[] = {")
    off = 0
    for start, n, h, name in table:
        out.append(f"    {{0x{start:03X}, {n}, {off}, 0x{h:016X}ull, \"{name}\"}},")
        off += n
    out.append("};")
    out.append(f"const int gVu1NativeEntries = {len(entry_rows)};")
    out.append("const Vu1NativeEntry gVu1NativeEntry[] = {")
    for p, k, e in sorted(entry_rows):
        out.append(f"    {{0x{p:03X}, {k}, {e}}}, /* {table[k][3]} */")
    out.append("};")
    out.append("const uint32_t gVu1NativeWords[] = {")
    flat = [w for pair in word_rows for w in pair]
    for i in range(0, len(flat), 8):
        out.append("    " + " ".join(f"0x{w:08X}u," for w in flat[i:i + 8]))
    out.append("};")
    out.append("")
    out.append("static int n1_run(VuCore *u, int prog, int entry, uint32_t cap) {")
    out.append("    switch (prog) {")
    for k, (_, _, _, name) in enumerate(table):
        out.append(f"    {'default' if k == len(table) - 1 else f'case {k}'}: return n1_{name}(u, entry, cap);")
    out.append("    }")
    out.append("}")
    return "\n".join(out) + "\n", notes


def main():
    a = sys.argv[1:]
    text, notes = generate()
    if a == ["--stdout"]:
        sys.stdout.write(text)
    elif a == ["--check"]:
        cur = OUT.read_text() if OUT.exists() else ""
        if cur != text:
            sys.exit(f"vu1gen: {OUT.relative_to(ROOT)} is not what {LISTING.relative_to(ROOT)} gives "
                     "(run python3 port/tools/vu1gen.py)")
        print("vu1gen: up to date")
    elif not a:
        if not OUT.exists() or OUT.read_text() != text:
            OUT.write_text(text)
            print(f"vu1gen: wrote {OUT.relative_to(ROOT)}")
        for n in notes:
            print(f"vu1gen: {n}")
    else:
        raise SystemExit(__doc__)


if __name__ == "__main__":
    main()
