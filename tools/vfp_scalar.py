#!/usr/bin/env python3
"""VFP registers of a function as separate float locals instead of the VfpRegs union V.

The recompiler keeps a function's VFP registers in a local union V (s[] and f[] over d[]) and copies d registers in and
out of c->vfp around calls. Accessed as 32-bit integers, floats and 64-bit pairs, V lives in 64-bit integer registers
at best: every float operation moves its operands from integer registers to float registers and back through the
stack, and on the in-order Xenon each such store and load stalls (load-hit-store, ~40 clocks). Here each single
register s[N] becomes a float local vfN: float arithmetic stays in float registers, and only the moves the ARM code
itself makes between integer and VFP registers or memory (vmov, vldr, vstr) cross.

  V.f[N]            -> vfN
  V.s[N] = X;       -> vfN = B2F(X);          V.s[N] (read) -> F2B(vfN)
  V.d[K] = X;       -> VSETD(hi, lo, X);      V.d[K] (read) -> VGETD(hi, lo)
  V.d[K] = c->vfp.d[J]; and back, V.d[K] = V.d[J];  -> float copies of the two halves

where (hi, lo) of d[K] are (vf2K, vf2K+1) on a big-endian host (after vfp_big_endian.py's index swap) and
(vf2K+1, vf2K) on a little-endian one. Functions with double-precision (V.fd), NEON lane moves (&V) or any other use of
V keep the union. Bit patterns pass unchanged through float locals (loads and stores of singles neither quiet NaNs nor
touch denormals), so integers kept in VFP registers survive.

usage: as a module (vfp_big_endian.py); or vfp_scalar.py [--le] <in.c> <out.c>
"""
import re
import sys

CHUNK_END = re.compile(r"^\}\n", re.M)
REF = re.compile(r"\bV\.(s|f|d)\[(\d+)\]")
CREF = re.compile(r"\bc->vfp\.(s|f|d)\[(\d+)\]")
LOCALS = re.compile(r"^\tuint32_t gr\d+ = c->r\[\d+\].*\n", re.M)
MACRO = re.compile(r"^(#define (RSO|RSOC|RSI|RSIC) .*?) *$", re.M)
OTHER_V = re.compile(r"\bV\b(?!\.(?:s|f|d)\[\d+\])")
D_FROM_C = re.compile(r"\bV\.d\[(\d+)\] = c->vfp\.d\[(\d+)\];")
C_FROM_D = re.compile(r"c->vfp\.d\[(\d+)\] = V\.d\[(\d+)\];")
D_FROM_D = re.compile(r"\bV\.d\[(\d+)\] = V\.d\[(\d+)\];")
DECL = "VfpRegs V;"


def halves(k, be):
    return ("vf%d" % (2 * k), "vf%d" % (2 * k + 1)) if be else ("vf%d" % (2 * k + 1), "vf%d" % (2 * k))


def expr_end(s, i):
    """index of the ';' ending the expression starting at s[i] (outside parentheses, brackets and braces)"""
    depth = 0
    while i < len(s):
        ch = s[i]
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            if depth == 0:
                return -1
            depth -= 1
        elif ch == ";" and depth == 0:
            return i
        i += 1
    return -1


def rewrite(s, be, ref=REF):
    out, i = [], 0
    while True:
        m = ref.search(s, i)
        if not m:
            out.append(s[i:])
            return "".join(out)
        out.append(s[i:m.start()])
        kind, n = m.group(1), int(m.group(2))
        j = m.end()
        if s.startswith(" = ", j) and not s.startswith(" == ", j):
            e = expr_end(s, j + 3)
            if e < 0:
                raise ValueError("unterminated assignment")
            x = rewrite(s[j + 3:e], be, ref)
            if kind == "f":
                out.append("vf%d = %s;" % (n, x))
            elif kind == "s":
                out.append("vf%d = B2F(%s);" % (n, x))
            else:
                out.append("VSETD(%s, %s, %s);" % (halves(n, be) + (x,)))
            i = e + 1
            continue
        if kind == "f":
            out.append("vf%d" % n)
        elif kind == "s":
            out.append("F2B(vf%d)" % n)
        else:
            out.append("VGETD(%s, %s)" % halves(n, be))
        i = j


def convert_direct(chunk, be):
    """a function using c->vfp itself (those with jumps inside, through 'jump:'): locals loaded on entry, stored before
    every call and exit (RSO, RSOC) and loaded again after every call (RSI, RSIC)"""
    head = chunk.find("\nvoid ")
    if head < 0 or "\njump:" not in chunk or "&c->vfp" in chunk or "c->vfp.fd[" in chunk:
        return chunk, False
    body = chunk[head:]
    if "c->vfp." not in body or len(MACRO.findall(chunk[:head])) != 4:
        return chunk, False
    try:
        body = rewrite(body, be, CREF)
    except ValueError:
        return chunk, False
    if "c->vfp" in body:
        return chunk, False
    used = sorted({int(x) for x in re.findall(r"\bvf(\d+)\b", body)})
    load = " ".join("vf%d = c->vfp.f[%d];" % (n, n) for n in used)
    store = " ".join("c->vfp.f[%d] = vf%d;" % (n, n) for n in used)
    m = LOCALS.search(body)
    if not m:
        return chunk, False
    body = body[:m.end()] + "\tfloat %s; %s\n" % (", ".join("vf%d" % n for n in used), load) + body[m.end():]
    macros = MACRO.sub(lambda m: "%s %s" % (m.group(1), store if m.group(2) in ("RSO", "RSOC") else load), chunk[:head])
    return macros + body, True


def convert_chunk(chunk, be):
    # (convert_direct is left out: in those functions, with many calls, syncing every local at each call cost more
    # than the float operations gained)
    if DECL not in chunk or "V.fd[" in chunk or "&V." in chunk:
        return chunk, False
    rest = chunk.replace(DECL, "")
    if OTHER_V.search(REF.sub("", rest)):
        return chunk, False
    # whole-register copies: the two singles, as floats
    chunk = D_FROM_C.sub(lambda m: "vf%d = c->vfp.f[%d]; vf%d = c->vfp.f[%d];" % (
        2 * int(m.group(1)), 2 * int(m.group(2)), 2 * int(m.group(1)) + 1, 2 * int(m.group(2)) + 1), chunk)
    chunk = C_FROM_D.sub(lambda m: "c->vfp.f[%d] = vf%d; c->vfp.f[%d] = vf%d;" % (
        2 * int(m.group(1)), 2 * int(m.group(2)), 2 * int(m.group(1)) + 1, 2 * int(m.group(2)) + 1), chunk)
    chunk = D_FROM_D.sub(lambda m: "vf%d = vf%d; vf%d = vf%d;" % (
        2 * int(m.group(1)), 2 * int(m.group(2)), 2 * int(m.group(1)) + 1, 2 * int(m.group(2)) + 1), chunk)
    try:
        chunk = rewrite(chunk, be)
    except ValueError:
        return chunk, False
    used = sorted({int(x) for x in re.findall(r"\bvf(\d+)\b", chunk)})
    decl = "float %s;" % ", ".join("vf%d" % n for n in used) if used else ""
    return chunk.replace(DECL, decl, 1), True


def transform(text, be=True):
    parts, start, done = [], 0, 0
    for m in CHUNK_END.finditer(text):
        chunk, ok = convert_chunk(text[start:m.end()], be)
        parts.append(chunk)
        done += ok
        start = m.end()
    parts.append(text[start:])
    return "".join(parts), done


if __name__ == "__main__":
    args = [a for a in sys.argv[1:] if a != "--le"]
    with open(args[0], encoding="utf-8") as f:
        new, n = transform(f.read(), "--le" not in sys.argv)
    with open(args[1], "w", encoding="utf-8") as f:
        f.write(new)
    print("%s: %d functions" % (args[1], n))
