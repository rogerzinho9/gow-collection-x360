#!/usr/bin/env python3
"""The VFP/NEON registers of a recompiled function as 32 uint64_t locals instead of the VfpRegs union.

The generated code keeps its copy of the registers in `VfpRegs V` (s[64] and f[64] over d[32] and fd[32]). A union read
through several views stays in memory: every NEON instruction stored its lanes to the stack and the next one loaded
them back. On the in-order Xenon each such load stalls (load-hit-store). As 32 plain uint64_t the compiler keeps them in
the 64-bit registers: a single register is a half of one (the low one for even indexes on the Vita; vfp_big_endian.py's
index swap is undone here, so this runs on the original text), lane copies go through a temporary array the compiler
removes.

A function using V in any other way (a variable index, its address) is left as it is.
usage: as a module (vfp_big_endian.py); or neon_locals.py <in.c> <out.c> to transform a whole file for a test build
"""
import re
import sys

# a function and the macros the generator defines just before it (RSO / RSI: the registers written back before a call
# and read again after it, V among them)
FUNC = re.compile(r"^((?:#(?:define|undef)[^\n]*\n)*)(void \w+\(Cpu \*c\) \{\n)(.*?^\}\n)", re.S | re.M)
DECL = "VfpRegs V;"
# a register view by a constant index
VIEW = re.compile(r"\bV\.(d|s|f|fd)\[(\d+)\]")
# whole-statement writes of a single register (s, f) or a double (fd): the rest of the d register is kept
WRITE = re.compile(r"\bV\.(s|f|fd)\[(\d+)\] = ([^;{}]*);")
# lane copies between d registers and arrays (memcpy, as the generator writes them, or rt.h's VFP_GETV / VFP_SETV):
# always VFP_GETV / VFP_SETV after, which keep the lanes' order on the big-endian host (and are memcpy on the other)
GET = re.compile(r"\b(memcpy|VFP_GETV)\(([\w]+(?: \+ \d+)?), &V\.d\[(\d+)\], (\d+)\)")
SET = re.compile(r"\b(memcpy|VFP_SETV)\(&V\.d\[(\d+)\], ([\w]+(?: \+ \d+)?), (\d+)\)")
# lane loads and stores: bytes k.. of one register to or from memory (vst1 / vld1 of a lane); only within the register
MEM = r"(G\([^()]*\)|\w+(?: \+ \d+)?)"
STB = re.compile(r"\bmemcpy\(" + MEM + r", \(\(uint8_t \*\)&V\.d\[(\d+)\]\) \+ (\w+), (\d+)\)")
LDB = re.compile(r"\bmemcpy\(\(\(uint8_t \*\)&V\.d\[(\d+)\]\) \+ (\w+), " + MEM + r", (\d+)\)")
OTHER = re.compile(r"\bV\b")


def transform_function(body):
    """the function's text with V as locals, or None when it uses V in a way this doesn't handle"""
    if body.count(DECL) != 1:
        return None

    def regs(first, n):
        k = (n + 7) // 8
        if first + k > 32:
            return None
        return ["VD%d" % (first + i) for i in range(k)]

    bad = []

    def get(m):
        fn, arr, first, n = m.group(1), m.group(2), int(m.group(3)), int(m.group(4))
        r = regs(first, n)
        if r is None:
            bad.append(m.group(0))
            return m.group(0)
        return "do { uint64_t _vt[%d] = {%s}; VFP_GETV(%s, _vt, %d); } while (0)" % (len(r), ", ".join(r), arr, n)

    def set_(m):
        fn, first, arr, n = m.group(1), int(m.group(2)), m.group(3), int(m.group(4))
        r = regs(first, n)
        if r is None:
            bad.append(m.group(0))
            return m.group(0)
        back = " ".join("%s = _vt[%d];" % (x, i) for i, x in enumerate(r))
        return "do { uint64_t _vt[%d] = {%s}; VFP_SETV(_vt, %s, %d); %s } while (0)" % (len(r), ", ".join(r), arr, n, back)

    def within(k, n, before):
        """bytes k..k+n of a register stay in it: a constant k, or the generator's loop over a d register (j < 8)"""
        if k.isdigit():
            return int(k) + n <= 8
        return k == "j" and before.endswith("j < 8; j += %d) " % n)

    def stb(m):
        dst, reg, k, n = m.group(1), int(m.group(2)), m.group(3), int(m.group(4))
        if not within(k, n, m.string[max(0, m.start() - 40):m.start()]):
            bad.append(m.group(0))
            return m.group(0)
        return "do { uint64_t _vt[1] = {VD%d}; VFP_STB(%s, _vt, %s, %d); } while (0)" % (reg, dst, k, n)

    def ldb(m):
        reg, k, src, n = int(m.group(1)), m.group(2), m.group(3), int(m.group(4))
        if not within(k, n, m.string[max(0, m.start() - 40):m.start()]):
            bad.append(m.group(0))
            return m.group(0)
        return "do { uint64_t _vt[1] = {VD%d}; VFP_LDB(_vt, %s, %s, %d); VD%d = _vt[0]; } while (0)" % (reg, k, src, n, reg)

    body = GET.sub(get, body)
    body = SET.sub(set_, body)
    body = STB.sub(stb, body)
    body = LDB.sub(ldb, body)
    if "&V." in body or "V.d + " in body:  # a register's address any other way: its bytes, past one local
        return None

    def write(m):
        view, n, expr = m.group(1), int(m.group(2)), m.group(3)
        if view == "fd":
            return "VD%d = VFD_BITS(%s);" % (n, expr)
        reg, half = n >> 1, n & 1
        put = "VS_PUT" if view == "s" else "VF_PUT"
        return "VD%d = %s(VD%d, %d, %s);" % (reg, put, reg, half, expr)

    # writes first (their right-hand sides are read views, rewritten next)
    body = WRITE.sub(write, body)

    def view(m):
        v, n = m.group(1), int(m.group(2))
        if v == "d":
            return "VD%d" % n
        if v == "fd":
            return "VFD_OF(VD%d)" % n
        return "%s(VD%d, %d)" % ("VS_OF" if v == "s" else "VF_OF", n >> 1, n & 1)

    body = VIEW.sub(view, body)
    if bad:
        return None
    decl = "uint64_t " + ", ".join("VD%d" % i for i in range(32)) + ";"
    body = body.replace(DECL, decl)
    if OTHER.search(body):
        return None
    return body


def transform(text, only=None):
    """every function (or those `only` accepts, given the body) with V as locals where it can; (text, done, skipped)"""
    done, skipped = [0], [0]

    def one(m):
        macros, head, body = m.group(1), m.group(2), m.group(3)
        if DECL not in body or (only and not only(body)):
            return m.group(0)
        new = transform_function(body)
        if new is not None:
            macros = VIEW.sub(lambda v: "VD%s" % v.group(2) if v.group(1) == "d" else v.group(0), macros)
            if OTHER.search(macros):
                new = None
        if new is None:
            skipped[0] += 1
            return m.group(0)
        done[0] += 1
        return macros + head + new

    return FUNC.sub(one, text), done[0], skipped[0]


if __name__ == "__main__":
    src, out = sys.argv[1], sys.argv[2]
    heavy = lambda b: b.count("memcpy(") >= 20  # the original text: lane copies are still memcpy
    with open(src, encoding="utf-8") as f:
        text, done, skipped = transform(f.read(), heavy)
    with open(out, "w", encoding="utf-8") as f:
        f.write(text)
    print("%s: %d functions with locals, %d left as they were" % (out, done, skipped))
