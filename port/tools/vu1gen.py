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
instruction; and, none of it visible in the results (old-hw-perf T5, T12):
  - the registers live in locals while the program runs (written back at its end and where it hands over);
  - the add / multiply takes its operands as they are, under the denormals-are-zero bit (exponent 0 is a zero of its
    sign, v4_op_in's mapping), instead of mapping each one: only values from outside can have exponent 255 (results
    never do), so a backward analysis (back()) finds the register lanes an add / multiply may use, through copies, and
    those are checked where such a value comes in (a load, MFIR, MFP, FTOI: N1_CHECK at the end of the instruction,
    which hands over to the interpreter at the next one; the registers, Q and I at the entry);
  - the MAC flags' entries are kept aside and only the last eight of a stretch of straight code are written into the
    queue, before a flag read, a jump, a label, a hand-over or the end (Mac).
Control flow:
  - a branch's condition is taken from the vi registers before its delay slot, the delay slot runs, then the jump
    (branch targets are static: there is no jr / jalr in the VU1 listings; a program with one is not translated);
  - the E bit: its delay slot runs (a branch there, or with the E bit, does not jump, as in run_fast), the unit stops
    with pc after the delay slot (where MSCNT continues: each such slot is an entry of the program too);
  - a jump backward first checks the step count: near run_fast's cap (2^22 steps) the program hands over to the
    interpreter at that instruction (run_fast with the steps so far), which then stops where it would have;
  - flow that leaves the program's micro-memory range hands over to the interpreter the same way.
Constructs the interpreter runs differently from this flow (a branch or an E bit in a branch's delay slot, an E bit's
delay slot outside the program, jr / jalr, a branch whose own upper half brings in a value to check) make the
generator leave that program to the interpreter; it says so.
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


def bad(w):
    """Exponent 255: the one operand value the host's add / multiply cannot take as it is (vu_simd_inl.h v4_op_in makes
    it the largest number; exponent 0, a zero of its sign, is what the denormals-are-zero bit gives)."""
    return (w >> 23 & 0xFF) == 255


FMAC = ("add", "sub", "mul", "madd", "msub", "opmula", "opmsub")  # the operations with MAC flags (and a mapping)
PRODUCERS = ("lq", "lqi", "lqd", "mfir", "mfp")  # lower halves that bring in a value nothing here proved
def bits(cs):
    """Lanes (x = 0) as a dest mask (x = bit 3)."""
    return sum(1 << (3 - c) for c in set(cs))


def lanes_of(d):
    return [c for c in range(4) if d >> (3 - c) & 1]


def operands(o, ibad, mapall):
    """The upper half's operands: [dict(code, kind (v, acc, q, i), reg, lanes, raw)], lanes the register lanes (dest
    mask notation) the operation's dest-mask lanes read: those lanes (OPMULA / OPMSUB: the ones the rotations bring
    there), the one lane of a broadcast. The host computes every lane, but only the dest lanes reach a register or
    the MAC queue (its entries keep the dest lanes, the others 0: vu_micro.h), so the other lanes may hold any value.
    raw: used as it is; otherwise mapped (N1_IN): an I that may hold an exponent-255 constant (ibad), or every
    operand of an E bit's delay slot (mapall: the program cannot hand over there, so nothing is checked for it)."""
    up, fs, ft, bk, d = o["up"], o["fs"], o["ft"], o["bk"], o["dest"]

    def x(code, kind, reg=None, ln=0):
        return dict(code=code, kind=kind, reg=reg, lanes=ln, raw=not mapall and not (kind == "i" and ibad))
    if up in ("opmula", "opmsub"):  # lane c of the result: fs lane YZX[c] times ft lane ZXY[c]
        out = [x(f"N1_YZX({fs})", "v", fs, bits((1, 2, 0, 3)[c] for c in lanes_of(d))),
               x(f"N1_ZXY({ft})", "v", ft, bits((2, 0, 1, 3)[c] for c in lanes_of(d)))]
    else:
        out = [x(f"v[{fs}]", "v", fs, d)]
        if up != "abs":
            out.append(x(f"v[{ft}]", "v", ft, d) if bk == "vec" else
                       x(f"N1_BC({ft}, {o['bc']})", "v", ft, bits([o["bc"]]) if d else 0) if bk == "bc" else
                       x("N1_Q", "q") if bk == "q" else x("N1_I", "i"))
    if up in ("madd", "msub", "opmsub"):
        out.insert(0, x("acc", "acc", None, d))
    return out


def opnd(x):
    return x["code"] if x["raw"] else f"N1_IN({x['code']})"


class Mac:
    """The MAC flags' entries of the straight code since the last flush (n0_mac / n0_flush of vu0_native_inl.h, done
    here): each result is kept aside in local m0..m7 (N1_MP, slot = its number & 7), and a flush writes only the last
    eight into the queue (N1_MS, the step it was queued at counted back from the flush's) then moves mt / mc on as the
    pushes one by one would (N1_MF): the earlier ones would have been overwritten there before anything could read
    them. Flushes: before a flag read (MACSYNC), before every jump, hand-over or end, and before a label (so nothing
    is kept aside where paths join)."""

    def __init__(self):
        self.pend, self.steps = [], 0

    def push(self, d):
        self.pend.append((self.steps, d))
        return f" N1_MP({(len(self.pend) - 1) & 7});"

    def flush(self, keep=False):
        n = len(self.pend)
        if n == 0:
            return ""
        out = "".join(f"N1_MS({i}, {i & 7}, {d}, {self.steps - sp}); " for i, (sp, d) in enumerate(self.pend)
                      if i >= n - 8) + f"N1_MF({n}); "
        if not keep:
            self.pend = []
        return out


def upper(o, ibad, mapall, mac):
    """(statements computing r and keeping its MAC flags' entry aside, statement writing the result). v4_add / v4_sub /
    v4_mul are the host's operation on the operands as they are (the denormals-are-zero bit maps exponent 0; an operand
    that may have exponent 255 was checked where it came in, or is mapped: operands())."""
    up, fs = o["up"], o["fs"]
    if up == "nop":
        return "", ""
    if up == "unknown":
        return f"u->unknown[0][{o['bc']}]++; ", ""
    if up in FMAC:
        ops = operands(o, ibad, mapall)
        a, b = ops[-2:]
        if up in ("add", "sub"):
            s = f"N1_{up.upper()}({opnd(a)}, {opnd(b)})"
        else:
            s = f"N1_MUL({opnd(a)}, {opnd(b)})"
            if up in ("madd", "msub", "opmsub"):
                s = f"N1_{'ADD' if up == 'madd' else 'SUB'}({opnd(ops[0])}, {s})"
        s = f"r = {s};{mac.push(o['dest'])}"
    elif up in ("max", "min"):
        a, b = operands(o, ibad, mapall)
        s = f"r = v4_{up}({a['code']}, {b['code']});"
    elif up == "abs":
        s = f"r = _mm_and_si128(v[{fs}], V4_SET1(0x7FFFFFFF));"
    elif up in ("itof", "ftoi"):
        s = f"r = v4_{up}(v[{fs}], {o['bc']});"
    elif up == "clip":
        return f"n1_clip(u, v[{fs}], v[{o['ft']}], cycle); ", ""
    else:
        raise AssertionError(up)
    tgt = o["tgt"]
    if tgt is None:
        return s + " ", ""
    p = "acc" if tgt == "acc" else f"v[{o[tgt]}]"
    d = o["dest"]
    return s + " ", (f"{p} = r;" if d == 15 else f"{p} = N1_SEL({d}, r, {p});")


def back(o, need, ibad, mapall):
    """The operand-check analysis, backward over one instruction (run_fast's order: the upper half reads, the lower half
    reads and writes, the upper result is written). need: (32 lane masks, acc's, I) after it, the lanes whose value
    an add / multiply may still use as it is (through MOVE / MR32 / ABS / MAX / MIN copies). Returns (need before it,
    {register or "acc": lanes} to check at its end: the needed lanes of a value it brings in that may have exponent
    255 (a load, MFIR, MFP, FTOI, MAX / MIN with such an I), whether Q is used as it is)."""
    v, acc, i = list(need[0]), need[1], need[2]
    chk, q, prop = {}, False, 0
    up, tgt, d, bk = o["up"], o["tgt"], o["dest"], o["bk"]
    if tgt is not None:
        t = "acc" if tgt == "acc" else o[tgt]
        cur = acc if t == "acc" else v[t]
        if t == "acc":
            acc &= ~d & 15
        else:
            v[t] &= ~d & 15
        if cur & d:
            if up == "ftoi" or (up in ("max", "min") and bk == "i" and ibad):
                chk[t] = cur & d
            elif up in ("abs", "max", "min"):
                prop = cur & d
    lw, it, is_, ld = o["lw"], o["it"], o["is_"], o["ld"]
    if it and lw in PRODUCERS:
        if v[it] & ld:
            chk[it] = chk.get(it, 0) | (v[it] & ld)
        v[it] &= ~ld & 15
    elif it and lw in ("move", "mr32"):
        moved = v[it] & ld
        v[it] &= ~ld & 15
        v[is_] |= moved if lw == "move" else bits((c + 1) & 3 for c in lanes_of(moved))
    if prop:
        v[o["fs"]] |= prop
        if up != "abs":
            if bk == "vec":
                v[o["ft"]] |= prop
            elif bk == "bc":
                v[o["ft"]] |= bits([o["bc"]])
            elif bk == "q":
                q = True
            else:
                i = True
    if up in FMAC:
        for x in operands(o, ibad, mapall):
            if x["raw"]:
                if x["kind"] == "v":
                    v[x["reg"]] |= x["lanes"]
                elif x["kind"] == "acc":
                    acc |= x["lanes"]
                elif x["kind"] == "q":
                    q = True
                else:
                    i = True
    if o["ibit"]:
        i = False  # (written before the upper half reads it)
    v[0] = 0  # vf0 is 0, 0, 0, 1 throughout (Vu1_RunNative)
    return (tuple(v), acc, i), chk, q


NONE = ((0,) * 32, 0, False)


def union(a, b):
    return tuple(x | y for x, y in zip(a[0], b[0])), a[1] | b[1], a[2] or b[2]


def check(chk):
    """N1_CHECK's operand: the lanes of chk with exponent 255, as all-ones lanes."""
    terms = [f"N1_BADL({'acc' if r == 'acc' else f'v[{r}]'}, {m})" for r, m in
             sorted(chk.items(), key=lambda kv: -1 if kv[0] == "acc" else kv[0])]
    e = terms[0]
    for t in terms[1:]:
        e = f"_mm_or_si128({e}, {t})"
    return e


def lower(o, mode, mac):
    """The lower half's statements. mode: "run" (a branch's condition into t), "link" (a branch that does not jump:
    only BAL's / JALR's link register). mac: the MAC entries kept aside, written before a flag read."""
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
        return mac.flush() + "N1_MACSYNC(); " + setvi(it, f"(mac_now(u) & 0xFFFF) == ({vi(is_)} & 0xFFFF)")
    if lw == "fmand":
        return mac.flush() + "N1_MACSYNC(); " + setvi(it, f"mac_now(u) & {vi(is_)}")
    if lw == "fmor":
        return mac.flush() + "N1_MACSYNC(); " + setvi(it, f"mac_now(u) | {vi(is_)}")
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


def step(o, ibad, mapall, mac, mode="run"):
    """One instruction, run_fast's order: the step, I, the upper result, the lower half, the upper result written.
    ibad: whether I may hold an exponent-255 constant before it."""
    if o["ibit"]:
        ibad = bad(o["lo"])
    mac.steps += 1
    up, write = upper(o, ibad, mapall, mac)
    s = "N1_T; " + (f"u->i = 0x{o['lo']:08X}u; " if o["ibit"] else "") + up + lower(o, mode, mac) + write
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
    stream, todo = set(), list(entries)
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
            todo.append(o["aux"])
            if o["lw"] not in ("b", "bal"):
                todo.append(p + 2)
        else:
            todo.append(p + 1)
    order = sorted(stream)

    def body_of(p):
        """The instructions run at stream position p: [(op, mapall)], with its delay slot after a branch or E bit."""
        o = ops[p]
        return [(o, False)] + ([(ops[p + 1], o["ebit"])] if o["ebit"] or is_branch(p) else [])

    def succ(p):
        o = ops[p]
        if o["ebit"]:
            return []
        if is_branch(p):
            return [o["aux"]] + ([p + 2] if o["lw"] not in ("b", "bal") else [])
        return [p + 1]

    # forward: whether I may hold an exponent-255 constant (its value at an entry is checked there), the union over
    # the paths reaching each position
    ibad = {p: (False if p in entries else None) for p in stream}
    work = sorted(stream)
    while work:
        p = work.pop()
        if ibad[p] is None:
            continue
        x = ibad[p]
        for o, _ in body_of(p):
            x = bad(o["lo"]) if o["ibit"] else x
        for q in succ(p):
            if q in stream and (ibad[q] is None or (x and not ibad[q])):
                ibad[q] = bool(ibad[q]) or x
                work.append(q)
    for p in stream:
        ibad[p] = bool(ibad[p])

    # backward: the lanes an add / multiply may use as they are (back()), the union over the paths leaving each
    # position (nothing after the end or a hand-over: the interpreter maps its operands itself)
    need = {p: NONE for p in stream}
    rawq = False
    changed = True
    while changed:
        changed = False
        for p in reversed(order):
            n = NONE
            for q in succ(p):
                if q in stream and inside(q):
                    n = union(n, need[q])
            ib = [ibad[p]]
            for o, _ in body_of(p):
                ib.append(bad(o["lo"]) if o["ibit"] else ib[-1])
            for k, (o, mapall) in reversed(list(enumerate(body_of(p)))):
                n, _, q_used = back(o, n, ib[k + 1], mapall)
                rawq |= q_used
            if n != need[p]:
                need[p], changed = n, True

    def checks_of(p):
        """The checks at the end of each instruction of position p: [{register: lanes}]."""
        n = NONE
        for q in succ(p):
            if q in stream and inside(q):
                n = union(n, need[q])
        ib = [ibad[p]]
        for o, _ in body_of(p):
            ib.append(bad(o["lo"]) if o["ibit"] else ib[-1])
        out = []
        for k, (o, mapall) in reversed(list(enumerate(body_of(p)))):
            n, chk, _ = back(o, n, ib[k + 1], mapall)
            out.insert(0, chk)
        return out

    labels = set(entries)
    for k, p in enumerate(order):
        o, nxt = ops[p], (order[k + 1] if k + 1 < len(order) else None)
        if o["ebit"]:
            continue
        nx = [o["aux"]] + ([p + 2] if o["lw"] not in ("b", "bal") and nxt != p + 2 else []) if is_branch(p) else \
            ([p + 1] if nxt != p + 1 else [])
        labels |= {t for t in nx if inside(t) and t in stream}
    bails = []
    body = []
    mac = Mac()

    def go(t, backward, keep=False):
        f = mac.flush(keep)
        if inside(t) and t in stream:
            if backward:
                bails.append(t)  # (N1_CAP hands over through the same exit)
            return f + (f"N1_CAP(0x{t:03X}); " if backward else "") + f"goto L_{t:03X};"
        bails.append(t)
        return f + f"N1_BAIL(0x{t:03X});"

    def guard(chk, target):
        """Hand over at the instruction boundary `target` when a value just brought in has exponent 255 in a lane an
        add / multiply would use as it is: the interpreter maps it."""
        bails.append(target)
        return f"if (N1_CHECK({check(chk)})) {{ {mac.flush(keep=True)}N1_BAIL({target}); }}"

    for k, p in enumerate(order):
        o = ops[p]
        nxt = order[k + 1] if k + 1 < len(order) else None
        lines, pre = [], mac.flush() if p in labels else ""  # falling into a label: nothing kept aside where paths join
        chk = checks_of(p)
        ib = ibad[p]
        ib1 = bad(o["lo"]) if o["ibit"] else ib
        if o["ebit"]:
            if any(chk):
                raise AssertionError(f"{name}: a check at the E bit at {p:#05x}")
            lines.append(step(o, ib, False, mac, "link"))
            lines.append(step(ops[p + 1], ib1, True, mac, "link") + "  /* delay slot */")
            lines.append(f"{mac.flush()}u->pc = 0x{(p + 2) & MM:03X}; goto end;")
        elif is_branch(p):
            if chk[0]:
                raise Refused(f"a value to check brought in by the branch at {p:#05x} itself")
            lines.append(step(o, ib, False, mac, "run"))
            lines.append(step(ops[p + 1], ib1, False, mac, "run") + "  /* delay slot */")
            t = o["aux"]
            if o["lw"] in ("b", "bal"):
                if chk[1]:
                    lines.append(guard(chk[1], f"0x{t:03X}"))
                lines.append(go(t, t <= p + 1))
            else:
                if chk[1]:
                    lines.append(guard(chk[1], f"t ? 0x{t:03X} : 0x{(p + 2) & MM:03X}"))
                lines.append(f"if (t) {{ {go(t, t <= p + 1, keep=True)} }}")
                if nxt != p + 2:
                    lines.append(go(p + 2, False))
        else:
            lines.append(step(o, ib, False, mac, "run"))
            if chk[0]:
                lines.append(guard(chk[0], f"0x{(p + 1) & MM:03X}"))
            if nxt != p + 1:
                lines.append(go(p + 1, False))
        body.append((p, pre, lines))
    if mac.pend:
        raise AssertionError(f"{name}: falls off its last instruction")
    out = [f"/* {name}.vsm: slots 0x{start:03X}-0x{end - 1:03X} */",
           f"static __attribute__((noinline)) int n1_{name}(VuCore *u, int entry, uint32_t cap) {{", "    N1_ENTER;",
           "    switch (entry) {"]
    for k, p in enumerate(entries):
        n = need[p]
        terms = [f"N1_ANY({check({r: m for r, m in enumerate(n[0]) if m} | ({'acc': n[1]} if n[1] else {}))})"] \
            if any(n[0]) or n[1] else []
        terms += ["N1_QBAD"] if rawq else []
        terms += ["N1_IBAD"] if n[2] else []
        lab = "default" if k == 0 else f"case {k}"
        if terms:
            bails.append(p)
            bad_in = " | ".join(terms)
            out.append(f"    {lab}: if (__builtin_expect({bad_in}, 0)) {{ N1_BAIL(0x{p:03X}); }} goto L_{p:03X};")
        else:
            out.append(f"    {lab}: goto L_{p:03X};")
    out.append("    }")
    for p, pre, lines in body:
        if pre:
            out.append(f"              {pre.rstrip()}")
        if p in labels:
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
 * (MSCAL at the program's first slot, MSCNT after one of its E bits). No word of the game is in this file or the
 * program: gs_vu1.c keeps the entries' instructions as it found them in micro memory, and the self-test takes the
 * words from the game's boot packet in the game data.
 */
"""


def generate():
    progs = programs()
    funcs, table, entry_rows, notes = [], [], [], []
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
    out = [HEAD]
    if notes:
        out.append("/* " + "\n   ".join(notes) + " */\n")
    out += funcs
    out.append(f"const int gVu1NativeProgs = {len(table)};")
    out.append("const Vu1NativeProg gVu1NativeProg[] = {")
    for start, n, h, name in table:
        out.append(f"    {{0x{start:03X}, {n}, 0x{h:016X}ull, \"{name}\"}},")
    out.append("};")
    out.append(f"const int gVu1NativeEntries = {len(entry_rows)};")
    out.append("const Vu1NativeEntry gVu1NativeEntry[] = {")
    for p, k, e in sorted(entry_rows):
        out.append(f"    {{0x{p:03X}, {k}, {e}}}, /* {table[k][3]} */")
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
