#!/usr/bin/env python3
"""The recompiled functions' calls through registers: the last pass over a module's C (tools/vfp_big_endian.py).

recomp.py gives every function the register file in memory (Cpu): a call stored each register the caller held, the called
function read them all back, pushed r4-r11 on the guest's stack, and the same again on the way out. On the in-order Xenon
each of those reads follows the write of the same word (a load-hit-store, about 35 clocks), tens of thousands of times a
frame. Here a whole module is read, what each function really takes and gives back is worked out (liveness across the
calls, to a fixed point), and a function becomes

    uint64_t NAME_q(Cpu *c, uint32_t gr0, uint32_t gr1, uint32_t gr2, uint32_t gr3, uint32_t gr13)   (returns r1:r0)

  - r0-r3 and sp go in as arguments, r0 and r1 come back as the result; r4-r11 are the C compiler's to keep
  - VFP registers still go through the Cpu, but only those the called function reads, and those its callers read after it
  - the pushes of r4-r11 and d8-d15 whose values are only put back by the pops are dropped
  - the test of c->stop after each call goes too: this runtime leaves by longjmp and never sets it

A function that takes anything else (a piece of another function, reached by a branch; one with a hook of
recomp_hooks.py) keeps its registers in the Cpu on entry and exit: NAME(Cpu *), and NAME_q is an adapter to it. A
NAME(Cpu *) adapter is made the other way round for the functions the runtime or a branch calls by name.

check=True (the PC test build): at every call the registers the analysis says nobody reads are filled with junk.
"""
import collections
import re

R_ARGS = 0b1111
SP = 1 << 13
R_KEPT = sum(1 << r for r in range(4, 12))
W = 16  # the first VFP word's bit: s0 is bit 16, d(k) is the two from 16 + 2k
W_ARGS = 0xFFFF << W
W_KEPT = 0xFFFF << (W + 16)
W_ALL = ((1 << 64) - 1) << W
R_ALL = 0xFFFF
CLOB = 0b1111 | 1 << 12 | 1 << 14 | (W_ALL & ~W_KEPT)
R01 = 0b11
STD = R_ARGS | SP
# what may go from one call's result into the next call's arguments unseen (the next one's are not known): r0, r1 and a
# float or a vector of four in s0-s3, as the calling convention returns them
PASSED = R01 | SP | 0xF << W

# imports that take or return no floating point values (varargs go in r0-r3); anything unknown counts as one that does
NO_FLOAT = re.compile(
    r"^(sce(?!GxmSetViewport$|GxmDepthStencilSurfaceSetBackgroundDepth$)\w*|mem\w+|malloc|free|realloc|calloc|mspace_\w+|str(?!tod|tof|told)\w+|\w*printf|"
    r"f(open|close|eof|gets|putc|puts|read|write|seek|tell)|rand|srand|qsort|bsearch|abort|exit|_Exit|__aeabi_atexit|__cxa_\w+|"
    r"__stack_chk_fail|__sce_aeabi_[il]div0|localtime|mktime|_Towctrans|_Stoul|_ZN\w+|_ZSt\w+)$")

NO_RETURN = ("__stack_chk_fail", "abort", "exit", "_Exit")

FUNC = re.compile(
    r"^((?:#(?:define|undef)[^\n]*\n)*)((?:__attribute__\(\([^\n]*?\)\) )?)void (\w+)\(Cpu \*c\) \{\n(.*?)^\}\n((?:#undef \w+\n)*)",
    re.S | re.M)
MACRO = re.compile(r"^#define (RSOC|RSIC|RSO|RSI)\b ?(.*)$", re.M)
LAB = re.compile(r"^(L_\w+):(?: /\* (\S+) ?(.*?) \*/)?")
TOK = re.compile(
    r"&(?:c->vfp|V)\.(?P<am>s|f|d|fd)\[(?P<ai>\d+)\]"
    r"|(?:\bgr(?P<r>\d+)\b|\bvf(?P<f>\d+)\b|\bVD(?P<D>\d+)\b|(?:\bc->vfp|\bV)\.(?P<m>s|f|d|fd)\[(?P<i>\d+)\])(?P<d>\s*=(?!=))?"
    r"|(?P<odd>\bc->vfp\b(?!\.(?:s|f|d|fd)\[\d)|\bV\b(?!\.(?:s|f|d|fd)\[\d))")
SITE = re.compile(r"^\t(?P<pre>.*?)\{ (?P<k>RSOC?) (?:(?P<x>recomp_call_external)\(c, (?P<xa>0x[0-9a-f]+u)\)|(?P<f>\w+)\(c\)); RSIC? \}"
                  r"(?: if \(__builtin_expect\(c->stop != 0, 0\)\) \{ RSOC return; \})?$")
IND = re.compile(r"^\t\{ uint32_t t = (?P<t>gr\d+|[^;]*); (?P<pre>gr14 = 0x[0-9a-f]+u; )?GuestFn f = recomp_lookup\(t & ~1u\); if \(f\) "
                 r"\{ (?P<k>RSOC?) f\(c\); RSIC? \} else \{ RSOC? recomp_call_external\(c, t\); RSIC? \} \}$")
STOP = "\tif (__builtin_expect(c->stop != 0, 0)) { RSOC return; }"
IFB = re.compile(r"^\tif \((.*)\) \{$")
IFG = re.compile(r"^\tif \((.*)\) goto (\w+);$")
GOTO = re.compile(r"^\tgoto (\w+);")
RET = re.compile(r"^\t(?P<pre>.*?)(?:\{ RSOC return; \}|\breturn;)(?P<post>[ }]*)$")
UNIMPL = re.compile(r"^\t\{ RSO UNIMPL\(c, (\w+)\); \}$")
PUSH_R = re.compile(r"WR32N?\(ea(?: \+ \d+)?, gr(\d+)\); ?")
VREG = r"(?:F2B\(vf(?P<f>\d+)\)|(?:c->vfp|V)\.(?P<m>s|d)\[(?P<i>\d+)\]|VD(?P<D>\d+))"
PUSH_V = re.compile(r"WR(?:32|64)N?\(ea(?: \+ \d+)?, " + VREG + r"\); ?")
POP_V = re.compile(r"(?:vf(?P<f>\d+) = B2F\(RD32N?\(ea(?: \+ \d+)?\)\)|(?:V\.(?P<m>s|d)\[(?P<i>\d+)\]|VD(?P<D>\d+)) = RD(?:32|64)N?\(ea(?: \+ \d+)?\)); ?")


def words(m, kind="m", index="i"):
    i = int(m.group(index))
    return (1 << (W + i)) if m.group(kind) in ("s", "f") else (3 << (W + 2 * i))


def reg_bits(m):
    """the bits of PUSH_V's / POP_V's register"""
    if m.group("f"):
        return 1 << (W + int(m.group("f")))
    if m.group("D"):
        return 3 << (W + 2 * int(m.group("D")))
    return words(m)


# one half of a d register kept in a local (tools/neon_locals.py): a single register's read and write. The words here are
# as the text numbers them: the big-endian one (tools/vfp_big_endian.py) has s(n) at word n ^ 1, the PC test's at n
SWAP = 1
HALF_PUT = re.compile(r"\bVD(\d+) = V[SF]_PUT\(VD\1, ([01]), ")
HALF_OF = re.compile(r"\bV[SF]_OF\(VD(\d+), ([01])\)")


# whole d registers copied from and to arrays
D = r"&(?:c->vfp|V)\.d\[(\d+)\]"
COPY_OUT = re.compile(r"(?:VFP_GETV|memcpy)\(\w+(?: \+ \d+)?, " + D + r", (8|16|24|32)\)")
COPY_IN = re.compile(r"(?:VFP_SETV|memcpy)\(" + D + r", \w+(?: \+ \d+)?, (8|16|24|32)\)")
COPY_LOCAL = re.compile(r"uint64_t _vt\[(\d)\] = \{[^}]*\}; VFP_SETV\(_vt, (\w+(?: \+ \d+)?), (\d+)\);")


SETD = re.compile(r"\bVSETD\((vf\d+), (vf\d+), ")  # (a d register as two floats, tools/vfp_scalar.py)


def halves(text):
    text = SETD.sub(r"\1 = \2 = (", text)
    if ".d[" in text:
        text = COPY_OUT.sub(lambda m: "(" + " + ".join("VD%d" % (int(m.group(1)) + k) for k in range(int(m.group(2)) // 8)) + ")", text)
        text = COPY_IN.sub(lambda m: "; ".join("VD%d = 0" % (int(m.group(1)) + k) for k in range(int(m.group(2)) // 8)), text)
    text = COPY_LOCAL.sub(lambda m: "" if 8 * int(m.group(1)) == int(m.group(3)) else m.group(0), text)
    text = HALF_PUT.sub(lambda m: "vf%d = (" % (2 * int(m.group(1)) + (int(m.group(2)) ^ SWAP)), text)
    return HALF_OF.sub(lambda m: "vf%d" % (2 * int(m.group(1)) + (int(m.group(2)) ^ SWAP)), text)


_effects = {}


def effect(text):
    """(used before set, set) of straight-line code; code under a condition or in a loop uses and never sets"""
    got = _effects.get(text)
    if got:
        return got
    key = text
    if "VD" in text or "&" in text or "VSETD" in text:
        text = halves(text)
    weak = bool(re.search(r"\b(?:if|while \((?!0\))|for)\b|\?", text))
    use = dfn = 0
    for st in re.split(r"[;{}]", text):
        u = d = 0
        for m in TOK.finditer(st):
            if m.group("odd"):
                u |= W_ALL
            elif m.group("am"):  # an address: the registers from it on, up to four d
                i = int(m.group("ai"))
                first = W + (i if m.group("am") in ("s", "f") else 2 * i)
                u |= (0xFF << first) & W_ALL
            else:
                b = (1 << int(m.group("r")) if m.group("r") else 1 << (W + int(m.group("f"))) if m.group("f")
                     else 3 << (W + 2 * int(m.group("D"))) if m.group("D") else words(m))
                if m.group("d"):
                    d |= b
                else:
                    u |= b
        use |= u & ~dfn
        if not weak:
            dfn |= d
        # (a weak write is also a read: the old value may go on)
    if weak:
        for m in TOK.finditer(text):
            if m.group("d"):
                use |= (1 << int(m.group("r")) if m.group("r") else 1 << (W + int(m.group("f"))) if m.group("f")
                        else 3 << (W + 2 * int(m.group("D"))) if m.group("D") else words(m)) & ~dfn
    if len(_effects) < 400000:
        _effects[key] = (use, dfn)
    return use, dfn


TABLE = re.compile(r"^\t\{ uint32_t t = (0x[0-9a-f]+)u \+ 2 \* RD(8|16)\((0x[0-9a-f]+)u \+ (?:2 \* )?gr(\d+)\); JUMP\(t\); \}$", re.M)


def tables(body, memory):
    """a table jump (tbb, tbh: the table lies in the code, up to the next instruction) as a switch over its index, when
    the program's image is at hand: the entries are read here. The compiler saw every instruction as a possible target
    before"""
    if memory is None:
        return body
    labels = {int(a, 16) for a in re.findall(r"^L_([0-9a-f]+):", body, re.M)}

    def one(m):
        base, size = int(m.group(1), 16), int(m.group(2)) // 8
        if int(m.group(3), 16) != base:
            return m.group(0)
        # the entries: as many as the test before the jump allows (cmp index, #n; bhi), where it is plain to see, and
        # none past the first instruction they lead to
        before = body[max(0, m.start() - 900):m.start()]
        test = re.findall(r"/\* cmp (r\d+|sb|sl|fp|ip), #(0x[0-9a-f]+|\d+) \*/\n[^L]*L_\w+: /\* (bhi|bhs)", before)
        most = 4096
        if test and {"sb": "9", "sl": "10", "fp": "11", "ip": "12"}.get(test[-1][0], test[-1][0][1:]) == m.group(4):
            most = int(test[-1][1], 0) + (test[-1][2] == "bhi")
        targets, end = [], 1 << 32
        while len(targets) < most and base + (len(targets) + 1) * size <= end:
            v = memory(base + len(targets) * size, size)
            if v is None:
                return m.group(0)
            if most == 4096 and (base + 2 * v not in labels or not v):  # (no test in sight: until what can't be an entry)
                break
            targets.append(base + 2 * v)
            end = min([end] + [t for t in targets[-1:] if t > base])
        if not targets or most != 4096 and len(targets) != most or any(t not in labels for t in targets):
            return m.group(0)
        return "\tswitch (gr%s) { %s default: recomp_unimplemented(c, 0x%xu); }" % (
            m.group(4), " ".join("case %d: goto L_%08x;" % (i, t) for i, t in enumerate(targets)), base)
    return TABLE.sub(one, body)


class Function:
    __slots__ = ("name", "attr", "macros", "head", "lines", "blocks", "succ", "pred", "sites", "odd", "hook", "branches", "li",
                 "rn", "defs", "taken", "through", "old", "labels", "jumps", "after", "keep_push", "unit", "declared", "unimpl", "direct")


def parse(m, unit, memory=None):
    """one function's lines, its blocks (events, backwards-walkable) and calls"""
    f = Function()
    f.unit, f.name, f.attr = unit, m.group(3), m.group(2)
    f.macros = dict(MACRO.findall(m.group(1)))
    if "RSOC" not in f.macros and re.search(r"\bRSOC?\b", m.group(4)):  # (its registers would never be written back)
        raise SystemExit("%s: its macros are not just above it" % f.name)
    body = tables(m.group(4), memory)
    cut = body.find("\njump:\n")
    if cut >= 0 and "JUMP(" not in body:
        body = body[:cut + 1]
    f.lines = body.split("\n")[:-1]
    f.odd, f.hook, f.branches, f.li, f.rn, f.after, f.sites = "", False, False, 0, 0, {}, {}
    f.through = {}
    f.old = f.keep_push = f.unimpl = False
    f.head = -1
    f.declared = 0
    # a block: [events], an event: (0, use, def) | (1, line, kind, callee) call | (2,) return | (3, mask) pop
    blocks, succ, lab = [[]], [set()], {}
    cur, falls, mn = 0, True, ""
    opens = []

    def new(edge_from):
        blocks.append([])
        succ.append(set())
        for e in edge_from:
            succ[e].add(len(blocks) - 1)
        return len(blocks) - 1

    f.jumps = "JUMP(" in body
    if "setjmp" in body or (f.macros and "RSOC" not in f.macros):
        f.odd = "setjmp"
    for n, ln in enumerate(f.lines):
        if not ln or ln.startswith(("\tTR(", "\tENTER(", "\tGOW_PROF(")):
            continue
        lm = LAB.match(ln)
        if lm:
            b = new([cur] if falls else [])
            cur, falls, mn = b, True, lm.group(2) or ""
            lab[lm.group(1)] = b
            if ln[lm.end():].strip():
                f.odd = "label line: " + ln
            continue
        if "uint32_t gr" in ln and "c->r[" in ln and f.head < 0:
            f.head = n
            for r in re.findall(r"\bgr(\d+) = c->r\[", ln):
                f.declared |= 1 << int(r)
            continue
        if ln == "\t}":
            if not opens:
                f.odd = "unbalanced"
                break
            b = new([opens.pop()] + ([cur] if falls else []))
            cur, falls = b, True
            continue
        if ln == STOP or ln == "\t(void)0;":
            continue
        x = SITE.match(ln)
        if x:
            u, d = effect(x.group("pre"))
            blocks[cur].append((0, u, d))
            kind = "x" if x.group("x") else "d"
            f.sites[n] = (kind, x.group("xa") or x.group("f"), x.group("k") == "RSO")
            blocks[cur].append((1, n, kind, x.group("xa") or x.group("f")))
            continue
        x = IND.match(ln)
        if x:
            u, d = effect(x.group("t") + ";" + (x.group("pre") or ""))
            blocks[cur].append((0, u, d))
            f.sites[n] = ("i", None, x.group("k") == "RSO")
            blocks[cur].append((1, n, "i", None))
            continue
        x = IFB.match(ln)
        if x:
            blocks[cur].append((0,) + (effect(x.group(1))[0], 0))
            opens.append(cur)
            cur, falls = new([cur]), True
            continue
        x = IFG.match(ln)
        if x:
            blocks[cur].append((0, effect(x.group(1))[0], 0))
            succ[cur].add(x.group(2))
            cur = new([cur])
            continue
        x = GOTO.match(ln)
        if x:
            succ[cur].add(x.group(1))
            falls = False
            cur = new([])
            continue
        x = UNIMPL.match(ln)
        if x:
            f.unimpl = True
            falls = False
            cur = new([])
            continue
        if "JUMP(" in ln:
            blocks[cur].append((0, effect(re.sub(r"\bif\b|\(c\)", "", ln))[0] | STD | W_ARGS if "(c)" in ln else effect(ln)[0], 0))
            succ[cur].add("*")
            falls = False
            cur = new([])
            continue
        if ln.startswith("\tswitch (gr"):
            blocks[cur].append((0, effect(ln[:ln.index(")")])[0], 0))
            succ[cur] |= set(re.findall(r"goto (\w+);", ln))
            falls = False
            cur = new([])
            continue
        if "gow_xform_loop(" in ln:
            x = re.search(r"goto (\w+);", ln)
            use = 0
            for t in TOK.finditer(ln):
                use |= 1 << int(t.group("r")) if t.group("r") else 3 << (W + 2 * int(t.group("D"))) if t.group("D") else 0
            blocks[cur].append((0, use, 0))
            succ[cur].add(x.group(1))
            cur = new([cur])
            continue
        if n <= 3 and ("gow_" in ln or "in_hook" in ln):
            f.hook = True
            continue
        x = RET.match(ln)
        if x and "return" not in x.group("pre") and x.group("post").count("}") <= 1:
            pre = x.group("pre")
            if pre.strip():
                if mn.startswith(("pop", "ldm")):
                    blocks[cur].append((3, n, effect(pre)[1] & R_KEPT))
                blocks[cur].append((0,) + effect(pre))
            blocks[cur].append((2,))
            falls = False
            if "}" in x.group("post"):  # ("if (..) {" closed on the same line as its return)
                if not opens:
                    f.odd = "unbalanced return"
                    break
                cur, falls = new([opens.pop()]), True
            else:
                cur = new([])
            continue
        if re.search(r"\b(?:return|goto|switch|RSOC?|RSIC?|JUMP|case|default|c->r)\b|\(c\)", ln):
            f.odd = "line: " + ln[:160]
            break
        if mn.startswith("push"):
            kept = 0
            for p in PUSH_R.finditer(ln):
                kept |= 1 << int(p.group(1)) if int(p.group(1)) in (4, 5, 6, 7, 8, 9, 10, 11, 14) else 0
            rest = PUSH_R.sub(lambda p: "" if int(p.group(1)) in (4, 5, 6, 7, 8, 9, 10, 11, 14) else p.group(0), ln)
            blocks[cur].append((0,) + effect(rest))
            continue
        if mn.startswith("vpush"):
            rest = PUSH_V.sub(lambda p: "" if reg_bits(p) & W_KEPT else p.group(0), ln)
            blocks[cur].append((0,) + effect(rest))
            continue
        if mn.startswith(("pop", "vpop", "ldm")) or (mn.startswith("vldm") and "gr13" in ln):
            blocks[cur].append((3, n, effect(ln)[1] & (R_KEPT | W_KEPT)))
        blocks[cur].append((0,) + effect(ln))
    f.direct = f.head < 0 and bool(f.sites)
    if f.direct:
        f.odd = f.odd or "calls without locals"
    if opens and not f.odd:
        f.odd = "open block"
    # straight-line events joined
    f.blocks = []
    for evs in blocks:
        out = []
        for e in evs:
            if e[0] == 0 and out and out[-1][0] == 0:
                _, u, d = out[-1]
                out[-1] = (0, u | e[1] & ~d, d | e[2])
            elif e[0] != 0 or e[1] or e[2]:
                out.append(e)
        f.blocks.append(out[::-1])
    f.labels = lab
    f.succ = []
    for s in succ:
        t = []
        for e in s:
            if e == "*":
                t += lab.values()
                continue
            if isinstance(e, str):
                if e not in lab:
                    f.odd = f.odd or "no label " + e
                    continue
                e = lab[e]
            t.append(e)
        f.succ.append(t)
    f.pred = [[] for _ in f.succ]
    for i, s in enumerate(f.succ):
        for e in s:
            f.pred[e].append(i)
    f.taken = True
    f.defs = W_ALL if f.odd or f.jumps or f.hook else 0
    for evs in f.blocks:
        for e in evs:
            f.defs |= e[2] & W_ALL if e[0] == 0 else 0
    if f.odd:
        f.sites = {}
    return f


class Module:
    def __init__(self, texts, imports, exported, memory=None):
        """texts: {file name: C}, imports: {stub address: name}, exported: every function may be called with the whole
        result registers read (a library)"""
        self.imports = imports
        self.pointers = None if memory is None else memory.words
        if self.pointers is not None:  # (and the addresses built in the code: movw, movt)
            self.pointers = set(self.pointers)
            for text in texts.values():
                for m in FUNC.finditer(text):
                    low = {int(x, 16) for x in re.findall(r" = 0x([0-9a-f]{1,4})u;", m.group(4))}
                    for hi in set(re.findall(r"\(0x([0-9a-f]+)u << 16\)", m.group(4))):
                        self.pointers.update(int(hi, 16) << 16 | x for x in low)
        self.f = {}
        self.texts = texts
        for unit, text in texts.items():
            for m in FUNC.finditer(text):
                f = parse(m, unit, memory)
                assert f.name not in self.f, f.name
                self.f[f.name] = f
        self.roots = R01 | (0xF << W if exported else 0)
        self.indirect = 0  # what is read after the calls through pointers: every function gives it back
        for f in self.f.values():
            f.taken = f.odd or f.jumps or f.name not in self.f or self.is_taken(f.name)
            f.rn = self.roots if f.taken else R01
            if f.odd:
                f.li = R_ALL & ~(1 << 15) | W_ARGS | W_KEPT
        self.external_li = {}
        self.results = True
        # what a call can give back: r0, r1 and s0-s7 (the games' code read nothing else on purpose); libc has helpers
        # that keep r2 and r3 for their callers
        self.returned = (R_ARGS if exported else R01) | 0xFF << W

    def is_taken(self, name):
        """may the function be called through a pointer (its address is somewhere in the program or its exports)?"""
        a = int(name[-8:], 16)
        return self.pointers is None or a in self.pointers or a | 1 in self.pointers

    def callee_li(self, kind, to):
        """what a call reads. In the first pass (results) only what the called function is seen to read, or PASSED; in the
        second (arguments) everything it might"""
        if kind == "d":
            g = self.f.get(to)
            return g.li | SP
        if kind == "x":
            got = self.external_li.get(to)
            if got is None:
                name = self.imports.get(int(to[:-1], 16))
                got = STD if name and NO_FLOAT.match(name) else STD | W_ARGS
                self.external_li[to] = got
            return got & PASSED if self.results else got
        return PASSED if self.results else STD | W_ARGS

    def written(self, kind, to):
        """the VFP registers a call may write"""
        if kind == "d":
            return self.f[to].defs
        if kind == "x" and NO_FLOAT.match(self.imports.get(int(to[:-1], 16)) or "?"):
            return 0
        return W_ALL

    def flow(self, f, i, live, record=None):
        out = 0
        for j in f.succ[i]:
            out |= live[j]
        for e in f.blocks[i]:
            k = e[0]
            if k == 0:
                out = out & ~e[2] | e[1]
            elif k == 1:
                # what is read after the call is its result; but the VFP registers the called function never writes are as
                # they were (a float given back untouched)
                wrote = self.written(e[2], e[3]) | R_ALL
                if self.results:
                    if record:
                        record(e, out)
                    through = out & ~wrote & PASSED
                else:
                    through = f.through.get(e[1], 0)
                out = out & ~CLOB | through | self.callee_li(e[2], e[3])
                if e[2] == "x" and self.imports.get(int(e[3][:-1], 16)) in NO_RETURN:
                    out = SP
            elif k == 2:
                out = f.rn & (f.defs | R_ALL)
            elif record and not self.results:
                record(e, out)
        return out

    def analyse(self, f):
        n = len(f.blocks)
        live = [0] * n
        work = list(range(n))
        queued = [True] * n
        while work:
            i = work.pop()
            queued[i] = False
            v = self.flow(f, i, live)
            if v != live[i]:
                live[i] = v
                for p in f.pred[i]:
                    if not queued[p]:
                        queued[p] = True
                        work.append(p)
        f.keep_push = False

        def record(e, out):
            if e[0] == 1:
                wrote = self.written(e[2], e[3]) | R_ALL
                f.after[e[1]] = out & self.returned & wrote
                f.through[e[1]] = out & ~wrote & PASSED
            elif e[2] & out:  # a register the pop gives back is used after it: what the push saved matters
                f.keep_push = True
        for i in range(n):
            self.flow(f, i, live, record)
        li = live[0]
        if f.keep_push:
            li |= R_KEPT & f.declared
        return li

    def settle(self, callers):
        work = collections.deque(n for n, f in self.f.items() if not f.odd)
        queued = set(work)

        def push(name):
            if name not in queued and not self.f[name].odd:
                queued.add(name)
                work.append(name)
        for f in self.f.values():
            if not f.odd:
                f.li = 0
        while work:
            name = work.popleft()
            queued.discard(name)
            f = self.f[name]
            self.steps += 1
            li = self.analyse(f)
            if li != f.li:
                f.li = li
                for g in callers[name]:
                    push(g)
            if not self.results:  # (what is read after each call: as the first pass found it)
                continue
            for n, (kind, to, full) in f.sites.items():
                a = f.after.get(n, 0)
                if kind == "d":
                    g = self.f[to]
                    if a & ~g.rn:
                        g.rn |= a
                        push(to)
                elif kind == "i" and a & PASSED & ~self.indirect:  # (more than the convention returns: no value)
                    self.indirect |= a & PASSED
                    for g in self.f.values():
                        if g.taken and self.indirect & ~g.rn:
                            g.rn |= self.indirect
                            push(g.name)

    def solve(self):
        callers = collections.defaultdict(set)
        for f in self.f.values():
            if f.odd or f.jumps:
                for g in re.findall(r"\b(\w+)\(c\)", "\n".join(f.lines)):
                    if g in self.f:
                        self.f[g].rn |= R_ARGS | W_ARGS
                if f.odd:
                    continue
            for kind, to, full in f.sites.values():
                if kind == "d":
                    callers[to].add(f.name)
        # what each function may write, the functions it calls included
        again = True
        while again:
            again = False
            for f in self.f.values():
                d = f.defs
                for kind, to, full in f.sites.values():
                    d |= self.written(kind, to)
                if d != f.defs:
                    f.defs = d
                    again = True
        self.steps = 0
        for self.results in (True, False):
            self.settle(callers)
            if self.results:
                self.hard = {f.name: f.li for f in self.f.values()}
        branched = {to for f in self.f.values() for kind, to, full in f.sites.values() if full and kind == "d"}
        for f in self.f.values():
            f.branches = any(full for _, _, full in f.sites.values())
            f.old = bool(f.odd or f.jumps or f.hook or f.li & R_ALL & ~STD & ~(1 << 14))
        return branched


STMT_OUT = re.compile(r"c->(?:r\[(\d+)\]|vfp\.(s|f|d|fd)\[(\d+)\]|([nzcv])) = [^;]*;")
STMT_IN = re.compile(r"(?<![\w.>])(?:gr|vf|VD|V\.|F\.)[\w\[\]]* = c->(?:r\[(\d+)\]|vfp\.(s|f|d|fd)\[(\d+)\]|([nzcv]));")


def statements(text, pattern):
    """a sync macro's statements: [(bits, text)] (flags: 0)"""
    out = []
    for m in pattern.finditer(text):
        if m.group(1):
            b = 1 << int(m.group(1))
        elif m.group(2):
            i = int(m.group(3))
            b = (1 << (W + i)) if m.group(2) in ("s", "f") else (3 << (W + 2 * i))
        else:
            b = 0
        out.append((b, m.group(0)))
    return out


def pick(sts, mask):
    return " ".join(t for b, t in sts if b & mask)


# built for size: with -O2 a conditional branch in it doesn't reach (the assembler macros that stand for rldic and mcrf,
# rt.h, are longer than the compiler counts); in none of the console's profiles
LONG = {"gow1_81047aac"}
ARGS = "(Cpu *c, uint32_t gr0, uint32_t gr1, uint32_t gr2, uint32_t gr3, uint32_t gr13)"


def emit(mod, f, named, check):
    """the function's C, in its new form"""
    name = f.name
    if f.odd or f.jumps:
        macros = "".join("#define %s %s\n" % kv for kv in f.macros.items())
        body = re.sub(r"(?<!\w)f\(c\);", "gow_call_kept(c, f);", "\n".join(f.lines).replace("GuestFn f = ", "GuestFnQ f = "))
        body = body.replace("recomp_call_external(c, ", "recomp_call_external_kept(c, ")
        undef = "".join("#undef %s\n" % k for k in f.macros)
        return (macros + f.attr + "void %s(Cpu *c) {\n" % name + body + "\n}\n" + undef +
                "uint64_t %s_q%s { return gow_call_full(c, %s, gr0, gr1, gr2, gr3, gr13); }\n" % (name, ARGS, name))
    out_st = statements(f.macros.get("RSO", ""), STMT_OUT)
    in_st = statements(f.macros.get("RSI", ""), STMT_IN)
    prof = re.search(r"GOW_PROF\(\w+\);", f.macros.get("RSIC", ""))
    prof = prof.group(0) if prof else ""
    out_w = [s for s in out_st if s[0] >> W]
    in_w = [s for s in in_st if s[0] >> W]
    out_r = [s for s in out_st if s[0] & R_ALL]
    in_r = [s for s in in_st if s[0] & R_ALL]
    fast = not f.old
    if fast:
        # (a register the body never names, only passed on to a call or back from one: an argument here, so it goes
        # through the Cpu like the named ones)
        for k in (0, 1, 2, 3, 13):
            if not f.declared >> k & 1:
                out_r.append((1 << k, "c->r[%d] = gr%d;" % (k, k)))
                if k != 13:
                    in_r.append((1 << k, "gr%d = c->r[%d];" % (k, k)))
    drop = fast and not f.branches and not f.keep_push
    # what a return leaves in the Cpu
    if fast:
        back = pick(out_r, f.rn & 0b1100) + " " + pick(out_w, f.rn & ~W_KEPT)
        ret = "{ " + back.strip() + " return GOW_RET(gr0, gr1); }"
    else:
        ret = "{ " + pick(out_st, R_ALL | W_ALL) + " return; }"
    if check and fast:
        ret = ret.replace(" return ", " gow_check_junk(c, 0x%xull, 0x%xu); return " % (
            (f.defs & ~f.rn & ~W_KEPT) >> W, 0x500C & ~f.rn))
    lines = []
    mn = ""
    for n, ln in enumerate(f.lines):
        if ln.startswith("\tTR(") or ln == STOP:
            continue
        lm = LAB.match(ln)
        if lm:
            mn = lm.group(2) or ""
            lines.append(ln)
            continue
        if n == f.head:
            if fast:
                regs = ["gr%d = 0" % r for r in range(16) if f.declared >> r & 1 and r not in (0, 1, 2, 3, 13)]
                rest = ln[ln.index(" Cpu F;"):] if " Cpu F;" in ln else ""
                if not rest and "; " in ln:
                    rest = ln[ln.index("; ") + 1:]
                if name not in mod.branched:  # (the flags are read on entry only by a piece of a function)
                    rest = re.sub(r"F\.([nzcv]) = c->\1;", r"F.\1 = 0;", rest)
                need = f.li | (0 if drop else W_KEPT)

                def entry(m):
                    i = int(m.group(3))
                    b = (1 << (W + i)) if m.group(2) in ("s", "f") else (3 << (W + 2 * i))
                    if b & need:
                        return m.group(0)
                    dst = m.group(1)
                    return "" if dst.startswith("V.") else dst + " = 0;"
                rest = re.sub(r"((?:vf|VD|V\.)[\w\[\]]*) = c->vfp\.(s|f|d|fd)\[(\d+)\];", entry, rest)
                ln = ("\tuint32_t " + ", ".join(regs) + ";" if regs else "\t") + rest
            lines.append(ln)
            continue
        if n in f.sites:
            kind, to, full = f.sites[n]
            after = f.after.get(n, 0)
            x = SITE.match(ln) or IND.match(ln)
            pre = x.group("pre") or ""
            if full:  # (a branch to another function's code: everything, as it was)
                call = ("%s(c);" % to if kind == "d" else "recomp_call_external_kept(c, %s);" % to if kind == "x" else
                        "recomp_call_any(c, t);")
                text = "%s %s %s %s" % (pick(out_st, R_ALL | W_ALL), " ".join(t for b, t in out_st if not b), call,
                                        " ".join(t for _, t in in_st))
                lines.append("\t{ " + ("uint32_t t = %s; " % x.group("t") if kind == "i" else "") + pre + text + " " + prof + " }")
                continue
            li = mod.callee_li(kind, to)
            load = pick(in_r, after & 0b1100) + " " + pick(in_w, after & ~W_KEPT)
            poison = ("gow_check_junk(c, 0x%xull, 0u); " % ((W_ALL & ~W_KEPT & ~li) >> W)) if check else ""
            if kind == "d" and to not in mod.f:
                raise SystemExit("%s calls %s, which is not here" % (name, to))
            if kind == "d" and mod.f[to].old or kind == "x":
                # through the Cpu
                regs = R_ARGS | SP | 1 << 14 | (li & R_ALL)
                store = pick(out_r, regs) + " " + pick(out_w, li)
                call = "%s(c);" % to if kind == "d" else "recomp_call_external(c, %s);" % to
                got = pick(in_r, after & R01)
                text = " ".join((store, poison, call, got, load)).split()
                lines.append("\t" + pre + "{ " + " ".join(text) + " " + prof + " }")
                continue
            # (a register an old form's body never names is in the Cpu)
            at = {r: "gr%d" % r if fast or f.declared >> r & 1 else "c->r[%d]" % r for r in (0, 1, 2, 3, 13)}
            arg = [at[r] if li >> r & 1 else ("0xBAD0BAD0u" if check else "0") for r in range(4)]
            sp = at[13]
            store = pick(out_w, li)
            got = ((at[0] + " = (uint32_t)q_; " if after & 1 else "") +
                   (at[1] + " = (uint32_t)(q_ >> 32); " if after & 2 else ""))
            if kind == "d":
                lines.append("\t" + "{ " + " ".join(("%s %suint64_t q_ = %s_q(c, %s, %s); %s%s %s" % (
                    store, poison, to, ", ".join(arg), sp, got, load, prof)).split()) + " }")
            else:
                # (a pointer that isn't recompiled code here: an import; recomp_call_external finds it)
                lines.append("\t" + "{ " + " ".join(("uint32_t t = %s; %s %s %suint64_t q_ = gow_call_pointer(c, t, %s, %s); %s%s %s" % (
                    x.group("t"), pre, store, poison, ", ".join(arg), sp, got, load, prof)).split()) + " }")
            continue
        x = UNIMPL.match(ln)
        if x:
            lines.append("\t{ %s recomp_unimplemented(c, %s); return%s; }" % (pick(out_st, R_ALL), x.group(1), " 0" if fast else ""))
            continue
        if fast and ln.startswith("\tUNIMPL(c, "):  # (a function without locals)
            lines.append(ln.replace("\tUNIMPL(", "\t{ recomp_unimplemented(") + " return 0; }")
            continue
        if fast or "RSOC return;" in ln:
            ln = ln.replace("{ RSOC return; }", ret)
            if fast:
                ln = re.sub(r"\breturn;", lambda m: ret, ln)
        if drop:
            if mn.startswith("push"):
                ln = PUSH_R.sub(lambda p: "" if int(p.group(1)) in (4, 5, 6, 7, 8, 9, 10, 11, 14) else p.group(0), ln)
            elif mn.startswith("vpush") and "c->vfp" not in ln:
                ln = PUSH_V.sub(lambda p: "" if reg_bits(p) & W_KEPT and not reg_bits(p) & ~W_KEPT else p.group(0), ln)
            elif (mn.startswith("vpop") or mn.startswith("vldm") and "gr13" in ln) and "c->vfp" not in ln and not f.keep_push:
                ln = POP_V.sub(lambda p: "" if reg_bits(p) & W_KEPT and not reg_bits(p) & ~W_KEPT else p.group(0), ln)
        lines.append(ln)
    body = "\n".join(lines) + "\n"
    if fast:
        # (a function the compiler sees fall off its end: after the last return)
        attr = f.attr + ("__attribute__((cold)) " if name in LONG else "")
        text = attr + "uint64_t %s_q%s {\n%s}\n" % (name, ARGS, body)
        if name in named:
            text += "void %s(Cpu *c) { gow_call_kept(c, %s_q); }\n" % (name, name)
        return text
    # (a function the runtime does natively, its own code run only to check that: for size, or the largest outgrow the
    # reach of a conditional branch)
    attr = f.attr + ("__attribute__((cold)) " if re.search(r"_verify\(c, ", body[:2000]) else "")
    return (attr + "void %s(Cpu *c) {\n%s}\n" % (name, body) +
            "uint64_t %s_q%s { return gow_call_full(c, %s, gr0, gr1, gr2, gr3, gr13); }\n" % (name, ARGS, name))


def image(path):
    """a program image (VRIM, vita_runtime.c): reads little-endian values by address"""
    with open(path, "rb") as f:
        data = f.read()
    count, at, parts = int.from_bytes(data[4:8], "little"), 8, []
    for _ in range(count):
        address, size, has = (int.from_bytes(data[at + 4 * k:at + 4 * k + 4], "little") for k in range(3))
        at += 12
        if has:
            parts.append((address, at, size))
            at += size

    def read(a, n):
        for address, start, size in parts:
            if address <= a and a + n <= address + size:
                return int.from_bytes(data[start + a - address:start + a - address + n], "little")
        return None
    # every 32-bit value in the file, the exports' table included (functions' addresses: pointers to them)
    read.words = set(memoryview(data[:len(data) & ~3]).cast("I")) | set(memoryview(data[2:2 + ((len(data) - 2) & ~3)]).cast("I"))
    return read


IMPORT = re.compile(r'^\t\{(0x[0-9a-f]+)u, "([^"]+)"\},$', re.M)


def transform(texts, exported=False, named=(), check=False, log=None, memory=None, big_endian=True):
    """one module's files ({name: C}, the header and the tables among them) in the new form. named: functions the runtime
    calls as NAME(Cpu *)"""
    global SWAP
    SWAP = int(big_endian)
    _effects.clear()
    imports = {int(a, 16): n for t in texts.values() for a, n in IMPORT.findall(t)}
    mod = Module(texts, imports, exported, memory)
    mod.branched = mod.solve()
    named = set(named) | mod.branched
    for f in mod.f.values():  # (called in the old way from code left as it is)
        if f.odd or f.jumps:
            named |= set(re.findall(r"\b(\w+)\(c\)", "\n".join(f.lines)))
    if log:
        fs = mod.f.values()
        old = [f for f in fs if f.old]
        log("%d functions, %d analysed steps; %d keep the Cpu on entry (%d not understood, %d hooks); pushes kept in %d; "
            "read after calls through pointers: %x" % (len(mod.f), mod.steps, len(old), sum(bool(f.odd) for f in fs),
            sum(f.hook for f in fs), sum(f.keep_push for f in fs), mod.indirect))
        for why, n in collections.Counter(re.sub(r"\d+|0x\w+", "N", f.odd)[:100] if f.odd else "hook" if f.hook else "takes r%s" % [
                r for r in range(4, 16) if r != 13 and f.li >> r & 1] for f in old).most_common(40):
            log("  %d: %s" % (n, why))
        log("  jumps left: %s" % [f.name for f in fs if f.jumps])
        log("  results besides r0, r1 (in s0..): %s" % collections.Counter(hex(f.rn >> 2) for f in fs).most_common(12))
    out = {}
    for unit, text in texts.items():
        text = FUNC.sub(lambda m: emit(mod, mod.f[m.group(3)], named, check), text)
        text = re.sub(r"^void (\w+)\(Cpu \*c\);$", lambda m: "void %s(Cpu *c); uint64_t %s_q%s;" % (m.group(1), m.group(1), ARGS)
                      if m.group(1) in mod.f else m.group(0), text, flags=re.M)
        text = re.sub(r"\(const void \*\)(\w+)\}", r"(const void *)\1_q}", text)
        text = text.replace("GuestFn recomp_lookup_", "GuestFnQ recomp_lookup_").replace("return (GuestFn)", "return (GuestFnQ)")
        text = text.replace("GuestFn (*lookup)", "GuestFnQ (*lookup)")
        text = re.sub(r"^#define RECOMP_TR_SYNC.*\n|^#undef RECOMP_TR_SYNC\n", "", text, flags=re.M)
        out[unit] = text
    return out, mod
