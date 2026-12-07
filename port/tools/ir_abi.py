#!/usr/bin/env python3
"""Checks every call between the game's functions in the 64-bit build's LLVM IR for an argument the caller passes
in another width than the definition takes: what differs between the Linux and the Windows program.

The game's 64-bit code is compiled through LLVM IR (build/port*/obj/*.ll, undefined.py). For each call of a function
defined in that IR, each argument's IR type at the call is compared with the definition's parameter. Reported:

    narrow  an 8- or 16-bit value for a 32-bit parameter: System V callers extend it, Windows callers leave the
            register's upper bits (func_00362E90's u8 count, a netplay desync);
    stack   a 4-byte value (an i32, a game pointer) for an 8-byte pointer from the 5th argument on (Windows passes
            4 arguments in registers, Linux 6): a register zero-extends a 4-byte value, a stack slot keeps its stale
            upper half (an unprototyped call of func_00350080 from func_00350C40, a fault on Windows);
    fewer   fewer arguments than the definition reads (it reads a register the caller did not set).

Other differences (an 8-byte pointer for a 4-byte parameter, a 32-bit value for a narrow parameter) read the same
value on both systems and are not reported. A declaration that disagrees with its definition is fixed where it is
(under PORT: the matching build keeps the original); port/tools/proto_audit.py checks the same at the source level.

    python3 port/tools/ir_abi.py [build/port-win64/obj]     exit status 1 when anything is reported
"""
import collections
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WIDTH = {"i8": 8, "i16": 16, "i32": 32, "i64": 64, "ptr": 64}
ATTRS = re.compile(r"\b(noundef|nonnull|signext|zeroext|nofree|readonly|writeonly|readnone|noalias|nocapture|returned"
                   r"|inreg|captures\([^)]*\)|align \d+|dereferenceable(?:_or_null)?\(\d+\)|byval\([^)]*\)"
                   r"|range\([^)]*\)|initializes\([^)]*\))")
TYPE = re.compile(r"(ptr addrspace\(\d+\)|ptr|i\d+|float|double|<[^>]*>|\{[^}]*\}|\[[^\]]*\]|%[\w.]+)")
DEFINE = re.compile(r"^define [^@\n]*@(\w+)\((.*)\)[^)\n]*\{$", re.M)
CALL = re.compile(r"call [^@\n]*?@(\w+)\(([^\n]*)\)(?: #\d+)?(?:, !dbg !\d+)?$", re.M)


def split(s):
    out, depth, cur = [], 0, ""
    for ch in s:
        if ch == "," and depth == 0:
            out.append(cur.strip())
            cur = ""
            continue
        depth += ch in "([{<"
        depth -= ch in ")]}>"
        cur += ch
    if cur.strip():
        out.append(cur.strip())
    return out


def ir_type(arg):
    m = TYPE.match(ATTRS.sub("", arg).strip())
    return m.group(1) if m else arg


def width(t):
    """(width in bits, is a pointer); a game pointer (an address space) is 4 bytes."""
    if t.startswith("ptr addrspace"):
        return 32, True
    return WIDTH.get(t), t == "ptr"


def check(obj):
    defs, calls = {}, collections.defaultdict(list)
    for f in sorted(Path(obj).glob("*.ll")):
        text = f.read_text(errors="replace")
        for m in DEFINE.finditer(text):
            defs[m.group(1)] = [ir_type(a) for a in split(m.group(2)) if a != "..."]
        for m in CALL.finditer(text):
            calls[m.group(1)].append((f.stem, [ir_type(a) for a in split(m.group(2))]))
    found = collections.Counter()
    for name, sites in calls.items():
        params = defs.get(name)
        if params is None:
            continue
        for where, args in sites:
            if len(args) < len(params):
                found[("fewer", name, where, f"{len(args)} arguments, the definition reads {len(params)}")] += 1
            for i, (a, p) in enumerate(zip(args, params)):
                (wa, _), (wp, pp) = width(a), width(p)
                if wa is None or wp is None or wa >= wp:
                    continue
                if wa < 32 and not pp:
                    found[("narrow", name, where, f"argument {i + 1}: {a} for {p}")] += 1
                elif pp and i >= 4:
                    found[("stack", name, where, f"argument {i + 1}: {a} for {p}")] += 1
    return defs, sum(len(s) for s in calls.values()), found


def main():
    obj = sys.argv[1] if len(sys.argv) > 1 else str(ROOT / "build/port-win64/obj")
    defs, ncalls, found = check(obj)
    if not defs:
        sys.exit(f"ir_abi: no definitions in {obj}/*.ll (build it first: port/tools/build.py)")
    for (kind, name, where, why), n in sorted(found.items()):
        print(f"{kind:6} {name} from {where}.c: {why}" + (f" ({n} calls)" if n > 1 else ""))
    print(f"ir_abi: {len(defs)} definitions, {ncalls} calls, {len(found)} reported")
    sys.exit(1 if found else 0)


if __name__ == "__main__":
    main()
