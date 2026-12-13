#!/usr/bin/env python3
"""ARM compares and the tests of their flags, as C compares (tools/vfp_big_endian.py).

recomp.py computes N, Z, C and V for every instruction that sets them, and a condition reads them back (rt.h's COND).
The compiler drops the flags nobody reads, but "blt" after "cmp" stays N != V: a subtraction, its overflow and a test,
about ten instructions where one compare would do; and a floating point compare went through three compares, four
branches and the Cpu's fpscr. Here the operands of the last instruction that set the flags are kept (fa and fb; da and db
for vcmp + vmrs) and a condition reached from it alone compares them.

A condition is left as it was when the flags may come from somewhere else: after a label something jumps to, after code
under another condition that sets them, after a call. The flags themselves are still computed for those.
"""
import re

FUNC = re.compile(r"^((?:__attribute__\(\([^\n]*?\)\) )?void \w+\(Cpu \*c\) \{\n)(.*?^\}\n)", re.S | re.M)
HEAD = " Cpu F;"
DECL = " Cpu F; uint32_t fa = 0, fb = 0; double da = 0, db = 0;"
COND = re.compile(r"COND\(&F, (\d+)\)")
CMP = re.compile(r"^\t(?:(gr\d+) = )?SUBC\(&F, (.*), 1, 1\);$")
ADD = re.compile(r"^\t(gr\d+) = ADDC\(&F, (.*), 0, 1\);$")
VCMP = re.compile(r"^\tVCMP\(c, (.*)\);$")
SETS = re.compile(r"\b(?:ADDC|SUBC|SHIFT)\(&F, (?:[^()]|\([^()]*\))*, 1\)|\bNZ\(&F|\bVMRS|\bF\.[nzcv] = |\bRSOC?\b|\bRSIC?\b|\(c\)")
LABEL = re.compile(r"^(L_\w+):")
NZ_T = "NZ(&F, t);"

INT = {1: "fa == fb", 2: "fa != fb", 3: "fa >= fb", 4: "fa < fb", 5: "(int32_t)(fa - fb) < 0", 6: "(int32_t)(fa - fb) >= 0",
       9: "fa > fb", 10: "fa <= fb", 11: "(int32_t)fa >= (int32_t)fb", 12: "(int32_t)fa < (int32_t)fb",
       13: "(int32_t)fa > (int32_t)fb", 14: "(int32_t)fa <= (int32_t)fb"}
# adds rd, rn, #0 (a move that sets the flags): V and C clear
MOV = {1: "fa == 0", 2: "fa != 0", 3: "0", 4: "1", 5: "(int32_t)fa < 0", 6: "(int32_t)fa >= 0", 9: "0", 10: "1",
       11: "(int32_t)fa >= 0", 12: "(int32_t)fa < 0", 13: "(int32_t)fa > 0", 14: "(int32_t)fa <= 0"}
# a result's N and Z only
NZ = {k: MOV[k] for k in (1, 2, 5, 6)}
# vcmp: less 1000, equal 0110, greater 0010, unordered 0011 (N Z C V)
FLT = {1: "da == db", 2: "!(da == db)", 3: "!(da < db)", 4: "da < db", 5: "da < db", 6: "!(da < db)", 9: "!(da <= db)",
       10: "da <= db", 11: "da >= db", 12: "!(da >= db)", 13: "da > db", 14: "!(da > db)"}


def split_args(text):
    """two arguments separated by the one comma outside parentheses"""
    depth, at = 0, []
    for i, ch in enumerate(text):
        depth += (ch in "([") - (ch in ")]")
        if ch == "," and not depth:
            at.append(i)
    return (text[:at[0]], text[at[0] + 2:]) if len(at) == 1 else None


def function(body, count):
    if HEAD not in body or "COND(&F" not in body:
        return body
    cut = body.find("\njump:\n")
    tail = ""
    if cut >= 0:
        body, tail = body[:cut + 1], body[cut + 1:]
    if "JUMP(" in body:
        wanted = None  # (any label may be jumped to)
    else:
        wanted = set(re.findall(r"\bgoto (\w+);", body))
    # vcmp's result lives in the function's own copy of the flags, unless something else looks at fpscr
    local = "fpscr" not in re.sub(r"/\*.*?\*/", "", body)
    out, state, fstate, stack = [], None, False, []
    for ln in body.split("\n"):
        m = LABEL.match(ln)
        if m:
            if wanted is None or m.group(1) in wanted:
                state, fstate = None, False
            out.append(ln)
            continue
        if ln.startswith("\tTR(") or not ln.startswith("\t"):
            out.append(ln)
            continue
        if "COND(&F" in ln and state and not (SETS.search(ln) and SETS.search(ln).start() < ln.index("COND(&F")):
            def one(m):
                e = state.get(int(m.group(1)))
                count[0 if e else 1] += 1
                return "(" + e + ")" if e else m.group(0)
            ln = COND.sub(one, ln)
        elif "COND(&F" in ln:
            count[1] += 1
        if ln == "\t}":
            if not stack:
                return None
            before, fbefore, state_id = stack.pop()
            if sets[0] != state_id:
                state, fstate = None, False
            else:
                state, fstate = before, fbefore
            out.append(ln)
            continue
        if ln.endswith(") {") and ln.startswith("\tif ("):
            stack.append((state, fstate, sets[0]))
            out.append(ln)
            continue
        m = CMP.match(ln)
        a = m and split_args(m.group(2))
        if a:
            sets[0] += 1
            state = INT
            out.append("\tfa = %s; fb = %s; %sSUBC(&F, fa, fb, 1, 1);" % (a[0], a[1], m.group(1) + " = " if m.group(1) else ""))
            continue
        m = ADD.match(ln)
        a = m and split_args(m.group(2))
        if a:
            sets[0] += 1
            if a[1] in ("0x0u", "0"):
                state = MOV
                out.append("\tfa = %s; %s = ADDC(&F, fa, 0x0u, 0, 1);" % (a[0], m.group(1)))
            else:
                state = NZ
                out.append(ln + " fa = %s;" % m.group(1))
            continue
        m = VCMP.match(ln)
        a = m and split_args(m.group(1))
        if a:
            sets[0] += 1  # (da and db change)
            fstate = True
            if state is FLT:
                state = None
            out.append("\tda = %s; db = %s; VCMP(%s, da, db);" % (a[0], a[1], "&F" if local else "c"))
            continue
        if ln == "\tVMRS_APSR2(&F, c);":
            sets[0] += 1
            state = FLT if fstate else None
            out.append("\tVMRS_APSR2(&F, %s);" % ("&F" if local else "c"))
            continue
        if ln.count(NZ_T) == 1 and not re.search(r"\b(?:ADDC|SUBC)\(&F, (?:[^()]|\([^()]*\))*, 1\)|\bF\.[nz] = |\bVMRS", ln):
            sets[0] += 1
            state = NZ
            out.append(ln.replace(NZ_T, NZ_T + " fa = t;"))
            continue
        if SETS.search(ln):
            sets[0] += 1
            state = None
        if "VCMP(" in ln or "VMRS" in ln:
            sets[0] += 1
            state, fstate = None, False
            if local:
                return None
        if re.match(r"^\t(?:goto |return|\{ RSOC return; \})", ln):
            if not stack:
                state, fstate = None, False
        out.append(ln)
    if stack:
        return None
    return "\n".join(out).replace(HEAD, DECL, 1) + tail


sets = [0]


def transform(text, count=None):
    count = count if count is not None else [0, 0, 0]

    def one(m):
        new = function(m.group(2), count)
        if new is None:
            count[2] += 1
            return m.group(0)
        return m.group(1) + new
    return FUNC.sub(one, text)
