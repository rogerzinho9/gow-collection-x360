#!/usr/bin/env python3
"""What a recompiled function keeps in step with the Cpu around its calls, cut down to what the ARM calling convention needs.

recomp.py holds the registers a function uses in locals and, at every call, writes all of them back (RSO) and reads all
of them again (RSI), the flags among them. A called function leaves r4-r11, sp and d8-d15 as it found them and nobody
reads the flags across a call or a return, so a call site becomes RSOC (no flags) and RSIC (only r0-r3, ip, lr, d0-d7 and
d16-d31 read again), and a return RSOC. On the in-order Xenon each of those reads followed the called function's write of
the same word (a load-hit-store), and the flags had to be computed for every return.

Also the accesses the ARM itself requires to be word-aligned (ldm, stm, push, pop, ldrd, strd, vldr, vstr, vldm, vstm, vpush,
vpop: they fault otherwise) and those through sp: RD32N / WR32N, without the alignment test.

check=True (host-side tests): the dropped registers are compared after each call instead of trusted, the flags spoiled
before it, and the accesses called aligned checked (gow_check_* of the test program).
"""
import re

FUNC = re.compile(r"^((?:#(?:define|undef)[^\n]*\n)*)(void (\w+)\(Cpu \*c\) \{\n)(.*?^\}\n)(#undef RSO\n#undef RSI\n)?", re.S | re.M)
KEPT_R = {4, 5, 6, 7, 8, 9, 10, 11, 13}
KEPT_D = set(range(8, 16))
STMT_R = re.compile(r"gr(\d+) = c->r\[\1\];")
STMT_D = re.compile(r"V\.d\[(\d+)\] = c->vfp\.d\[\1\];")
FLAG_OUT = re.compile(r"c->([nzcv]) = F\.\1;\s*")
FLAG_IN = re.compile(r"F\.([nzcv]) = c->\1;\s*")
CALL = re.compile(r"\{ RSO (\w+\(c\);|recomp_call_external\(c, \w+\);) RSI \}")
STOP = "if (c->stop) { RSO return; }"
ALIGNED = re.compile(r"(?:ldm|stm|push|pop|ldrd|strd|vldr|vstr|vldm|vstm|vpush|vpop)")
LABEL = re.compile(r"^L_([0-9a-f]+): /\* (\S+) (.*?) \*/")
ACCESS = re.compile(r"\b(RD32|WR32|RD64|WR64)\(")
SP = re.compile(r"\[sp(?:, #-?(?:0x[0-9a-f]+|\d+))?\]!?(?:, #-?(?:0x[0-9a-f]+|\d+))?$")


def aligned(body, check):
    out, on = [], False
    for line in body.split("\n"):
        m = LABEL.match(line)
        if m:
            mn = m.group(2)
            on = bool(ALIGNED.match(mn)) or (mn in ("ldr", "ldr.w", "str", "str.w") and bool(SP.search(m.group(3))))
        elif on:
            line = ACCESS.sub(r"\1N(", line)
        out.append(line)
    return "\n".join(out)


BL = re.compile(r"^blx?(?:\.w)?$")


def calls(body, check):
    """Only a real call (bl, blx) gets RSOC / RSIC: recomp.py also turns a branch into another function's code (b, bne,
    cbz, a jump through a register or a table) into a call and a return, and such a piece of a function changes r4-r11,
    sp and the flags for the code it goes on to (GoW II's script loops: the kept registers written back stale by the
    return, a null name read, the console's crash). Those keep RSO / RSI."""
    out, mn = [], ""
    for line in body.split("\n"):
        m = LABEL.match(line)
        if m:
            mn = m.group(2)
        elif BL.match(mn):
            if check:
                line = CALL.sub(lambda r: '{ RSOC gow_check_callee = "%s"; %s RSIC }' % (
                    r.group(1).split("(")[0] if "external" not in r.group(1) else r.group(1)[:-1].split(", ")[1], r.group(1)), line)
            else:
                line = CALL.sub(r"{ RSOC \1 RSIC }", line)
        out.append(line)
    return "\n".join(out)


def transform(text, check=False):
    def one(m):
        macros, head, name, body, undef = m.group(1), m.group(2), m.group(3), m.group(4), m.group(5) or ""
        body = aligned(body, check)
        if "#define RSI " not in macros or not undef or "setjmp" in body:
            return macros + head + body + undef
        so = re.search(r"^#define RSO (.*)$", macros, re.M).group(1)
        si = re.search(r"^#define RSI (.*)$", macros, re.M).group(1)
        flags = "F.n" in si
        soc = FLAG_OUT.sub("", so)
        sic = FLAG_IN.sub("", si)
        tests = []

        def keep_r(r):
            n = int(r.group(1))
            if n not in KEPT_R:
                return r.group(0)
            tests.append("gow_check_kept(gr%d == c->r[%d], \"%s\", %d);" % (n, n, name, n))
            return ""

        def keep_d(r):
            n = int(r.group(1))
            if n not in KEPT_D:
                return r.group(0)
            tests.append("gow_check_kept(V.d[%d] == c->vfp.d[%d], \"%s\", %d);" % (n, n, name, 100 + n))
            return ""

        sic = " ".join(STMT_D.sub(keep_d, STMT_R.sub(keep_r, sic)).split())
        if check:
            sic = " ".join(tests) + " " + sic
            if flags:
                soc += " c->n = !F.n; c->z = !F.z; c->c = !F.c; c->v = !F.v;"
        macros = re.sub(r"^(#define RSI .*\n)", lambda r: r.group(1) + "#define RSOC %s\n#define RSIC %s\n" % (soc, sic), macros, count=1, flags=re.M)
        body = calls(body, check)
        body = body.replace(STOP, "if (__builtin_expect(c->stop != 0, 0)) { RSOC return; }")
        body = body.replace("{ RSO return; }", "{ RSOC return; }")
        return macros + head + body + undef + "#undef RSOC\n#undef RSIC\n"

    return FUNC.sub(one, text)
