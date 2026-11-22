#!/usr/bin/env python3
"""Copy chosen functions out of Nativ/VitaRecompiler output (recomp.py --split) into one C file for a test build.

The generated C is the user's own game, translated: it stays in their local recompilation folder and is never part of
this repository. This script runs at build time and writes its output into the build directory.

Each generated function is preceded by its own #undef/#define block (RSO/RSI/RECOMP_TR_SYNC: the registers it keeps in
locals); that block is copied with it. Only call-free functions are accepted, so the result needs nothing but rt.h.

usage: extract_recomp_functions.py [--big-endian] <recomp dir> <module> <out.c> fn_XXXXXXXX [fn_YYYYYYYY ...]
--big-endian: swap the VFP single-register indices for a big-endian host (tools/vfp_big_endian.py)
"""
import glob
import os
import re
import sys


def find_function(sources, name):
    head = f"void {name}(Cpu *c) {{\n"
    for path in sources:
        text = open(path, encoding="utf-8").read()
        start = text.find(head)
        if start < 0:
            continue
        end = text.find("\n}\n", start)
        if end < 0:
            raise SystemExit(f"{name}: no end in {path}")
        body = text[start:end + 3]
        # the #-lines right before it: its register-sync macros
        pre = text[:start].split("\n")
        if pre and pre[-1] == "":
            pre.pop()
        block = []
        while pre and pre[-1].startswith("#"):
            block.insert(0, pre.pop())
        return path, "\n".join(block) + "\n" + body
    raise SystemExit(f"{name}: not found in the generated sources")


def main(argv):
    big_endian = "--big-endian" in argv
    argv = [a for a in argv if a != "--big-endian"]
    if len(argv) < 5:
        raise SystemExit(__doc__)
    recomp_dir, module, out_path, names = argv[1], argv[2], argv[3], argv[4:]
    sources = sorted(glob.glob(os.path.join(recomp_dir, f"{module}_part*.c")))
    if not sources:
        raise SystemExit(f"no {module}_part*.c in {recomp_dir}")
    out = [
        "/* Generated at build time by tools/extract_recomp_functions.py from the local recompilation. Do not commit. */",
        "#define RECOMP_GENERATED 1",
        '#include "rt.h"',
        '#include "gow_extracted.h"',
        "#define JUMP(t) do { c->r[15] = (t); goto jump; } while (0)",
        "",
    ]
    for name in names:
        path, code = find_function(sources, name)
        if re.search(r"\bfn_[0-9a-f]+\(c\)|recomp_call_external|recomp_lookup", code.split("{", 1)[1]):
            raise SystemExit(f"{name} calls other code; pick a call-free function")
        out.append(f"/* {name} from {os.path.basename(path)} */")
        # static: a build that links the whole game has the same function names
        out.append(code.replace(f"void {name}(Cpu *c) {{", f"static void {name}(Cpu *c) {{", 1))
    out.append("const GowExtractedFunction gow_extracted_functions[] = {")
    for name in names:
        out.append(f"\t{{0x{name[3:]}u, {name}, \"{name}\"}},")
    out.append("};")
    out.append(f"const unsigned gow_extracted_function_count = {len(names)};")
    text = "\n".join(out) + "\n"
    if big_endian:
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        from vfp_big_endian import convert
        text = convert(text)
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "w", encoding="utf-8") as f:
        f.write(text)


if __name__ == "__main__":
    main(sys.argv)
