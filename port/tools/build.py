#!/usr/bin/env python3
"""Build the PC port from a clean tree: every object (undefined.py), the link with stubs (link.py). Needs neither the
game's executable nor its split: the game's data is not linked in, the program reads it from your disc when it runs
(port/tools/data_layout.txt, port/src/plat_data.c, docs/port/data.md). Everything is written under build/port/
(build/port-<TTT_CC>/ for the 32-bit variants), except port/src/vu1_native_inl.h, the game's VU1 programs in C, which
vu1gen.py writes from src/vu1/*.vsm first when the listings changed (it is checked in; tests/test_port_gs.py).

Usage: python3 port/tools/build.py [-v]      -> build/port/ttt (x86-64 Linux through clang, docs/port/README.md 64-bit)
       TTT_CC=gcc python3 port/tools/build.py    (the 32-bit x86 program through gcc -> build/port-gcc/ttt)
       TTT_CC=clang python3 port/tools/build.py  (the 32-bit program through clang -> build/port-clang/ttt)"""
import pathlib
import subprocess
import sys

TOOLS = pathlib.Path(__file__).resolve().parent


def step(name, *args):
    r = subprocess.run([sys.executable, str(TOOLS / name), *args])
    return r.returncode == 0


def main():
    if not step("vu1gen.py"):  # the VU1 programs in C (port/src/vu1_native_inl.h), written when the listings change
        sys.exit("build: FAILED (vu1gen)")
    if not step("shaders.py"):  # the GS programs of the GPU back ends (build/gen/gs_shaders_inl.h), when a shader changed
        sys.exit("build: FAILED (shaders)")
    compiled = step("undefined.py", *sys.argv[1:])  # failures are listed; link what compiled, to see what is left
    linked = step("link.py")
    if not (compiled and linked):
        sys.exit("build: FAILED (" + ", ".join(n for n, s in (("compile", compiled), ("link", linked)) if not s) + ")")
    print("build: OK")


if __name__ == "__main__":
    main()
