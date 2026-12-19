#!/usr/bin/env python3
"""Float loads and stores in groups: the last pass over a module's C (tools/vfp_big_endian.py).

The guest's memory is little-endian and the Xenon's float registers have no byte-reversed load or store, so each float
goes through a general register and the stack: lwbrx, stw, lfs. The lfs waits for the stw just before it to leave the
store queue, some 35 clocks (51 more a store, the other way round), and GCC gives every one the same stack slot, one
after another, so each waits by itself. Here the loads of a straight run of code are done together, each in a slot of its
own: all the words are stored, then all are loaded, and the wait is paid once a group. The stores likewise.

A load moves up to an earlier one past statements that neither store nor touch its registers; a store moves down to a
later one past statements that neither read nor write memory nor change its registers. Calls, branches, labels that are
jumped to and anything not recognised are never crossed.

usage: as a module (vfp_big_endian.py); or float_groups.py <in.c> <out.c>
"""
import re
import sys

MOST = 8       # words a group (gow_fg_t in rt.h)
FAR = 48       # statements a load or store may cross

LABEL = re.compile(r"^(L_\w+):[^\n]*$")
TARGET = re.compile(r"\bL_\w+\b")
NAME = re.compile(r"\b(?:vf\d+|gr\d+|fa|fb|da|db|F)\b")
CALL = re.compile(r"\b([A-Za-z_]\w*)\s*\(")
# what a crossed statement may call: all of them work on their arguments alone (and on F, given by address)
PURE = {"DNS", "DND", "B2F", "F2B", "FZR", "FZF", "ADDC", "SUBC", "SHIFT", "NZ", "VCMP", "VMRS_APSR2", "sqrtf", "fabsf",
        "__builtin_fabsf", "__builtin_sqrtf", "VSETD", "VGETD", "uint32_t", "int32_t", "RD8", "RD16", "RD32", "RD32N",
        "RD64", "RD64N", "WR8", "WR16", "WR32", "WR32N", "WR64", "WR64N"}
SET = re.compile(r"\b(vf\d+|gr\d+|fa|fb|da|db|F)(?:\.\w+)? (?:[-+*/|&^]|<<|>>)?= ")
PAIR = re.compile(r"\bVSETD\((vf\d+), (vf\d+), ")
ADDR = r"((?:[^()]|\((?:[^()]|\([^()]*\))*\))*)"
LOAD = re.compile(r"(vf\d+) = B2F\((RD32N?)\(" + ADDR + r"\)\);")
LOAD2 = re.compile(r"VSETD\((vf\d+), (vf\d+), RD64(N?)\(" + ADDR + r"\)\);")
STORE = re.compile(r"(WR32N?)\(" + ADDR + r", F2B\((vf\d+)\)\);")
STORE2 = re.compile(r"WR64(N?)\(" + ADDR + r", VGETD\((vf\d+), (vf\d+)\)\);")
BLOCK = re.compile(r"^\{ uint32_t ea = (gr\d+(?: - \d+)?); (.*?)((?:gr\d+ [-+]?= [^;{}()]*; )?)\}$")


class Statement:
    """text; the names it reads (all it mentions) and writes; whether it reads or stores memory; words: a float load's
    [(register, RD, address)] or a float store's [(register, WR, address)]"""
    __slots__ = ("text", "reads", "writes", "load", "store", "kind", "words")

    def __init__(self, text, reads, writes, load, store, kind=None, words=None):
        self.text, self.reads, self.writes, self.load, self.store = text, reads, writes, load, store
        self.kind, self.words = kind, words


def plain(text):
    """a statement that may be crossed, or None"""
    if not text.endswith((";", "}")) or text.count("{") != text.count("}") or text.startswith(("if", "else", "}")):
        return None
    if any(w in text for w in ("c->", "goto", "return", "if (", "for (", "while", "asm", "switch", "volatile", "V.",
                               "case ", "&gr", "&vf", "&fa", "&da", "*(", "[", "?  ", "#")):
        return None
    if not all(n in PURE for n in CALL.findall(text)):
        return None
    names = set(NAME.findall(text))
    writes = set(SET.findall(text))
    if "&F" in text:
        writes.add("F")
    for pair in PAIR.findall(text):
        writes.update(pair)
    return Statement(text, names, writes, "RD" in text, "WR" in text)


def words_of(text):
    """(kind, words) of a text that is nothing but float loads, or float stores"""
    kind, words, at = None, [], 0
    while at < len(text):
        if text[at] == " ":
            at += 1
            continue
        m = LOAD.match(text, at)
        if m:
            this, new = "load", [(m.group(1), m.group(2), m.group(3))]
        else:
            m = LOAD2.match(text, at)
            if m:
                this, new = "load", [(m.group(2), "RD32" + m.group(3), m.group(4)),
                                     (m.group(1), "RD32" + m.group(3), "(%s) + 4" % m.group(4))]
            else:
                m = STORE.match(text, at)
                if m:
                    this, new = "store", [(m.group(3), m.group(1), m.group(2))]
                else:
                    m = STORE2.match(text, at)
                    if not m:
                        return None
                    this, new = "store", [(m.group(4), "WR32" + m.group(1), m.group(2)),
                                          (m.group(3), "WR32" + m.group(1), "(%s) + 4" % m.group(2))]
        if kind not in (None, this):
            return None
        kind = this
        words += new
        at = m.end()
    return (kind, words) if words else None


def access(text, words, kind):
    names = set()
    for _, _, address in words:
        names.update(NAME.findall(address))
    registers = {r for r, _, _ in words}
    if kind == "load":
        return Statement(text, names, registers, True, False, kind, words)
    return Statement(text, names | registers, set(), False, True, kind, words)


def parse(text):
    """a line as statements, or None when nothing may move past it"""
    found = words_of(text) if text.startswith(("vf", "VSETD", "WR")) else None
    if found:
        return [access(text, found[1], found[0])]
    m = BLOCK.match(text)
    if m:
        found = words_of(m.group(2))
        if found and "ea" not in m.group(3):
            base = m.group(1)
            if "ea" in NAME.findall(m.group(2)):
                return None
            words = [(r, op, re.sub(r"\bea\b", "(%s)" % base, a)) for r, op, a in found[1]]
            tail = m.group(3).strip()
            body = access("{ uint32_t ea = %s; %s}" % (base, m.group(2)), words, found[0])
            if not tail:
                return [body]
            after = plain(tail)
            return [body, after] if after else None
    one = plain(text)
    return [one] if one else None


def crosses(move, over):
    """a float load going up past `over`, or a float store going down past it, changes nothing"""
    if move.kind == "load":
        return not over.store and not (over.writes & move.reads) and not (move.writes & (over.reads | over.writes))
    return not over.store and not over.load and not (over.writes & move.reads)


def grouped(statements, kind):
    """the statements with the float accesses of one kind brought together"""
    up = kind == "load"
    order = statements if up else statements[::-1]
    out, group = [], None  # group: its place in out
    for s in order:
        if s.kind == kind:
            if group is not None and len(out) - group <= FAR:
                g = out[group]
                if len(g.words) + len(s.words) <= MOST and all(crosses(s, o) for o in out[group + 1:]):
                    if not (up and g.writes & s.writes):  # (no register twice in a group)
                        out[group] = access(None, g.words + s.words if up else s.words + g.words, kind)
                        continue
            group = len(out)
        out.append(s)
    return out if up else out[::-1]


def emit(s):
    if s.kind is None or len(s.words) < 2:
        return s.text
    out = []
    for at in range(0, len(s.words), MOST):  # (one instruction's own list may be longer than a group)
        words = s.words[at:at + MOST]
        n = range(len(words))
        if s.kind == "load":
            first = " ".join("fg.w[%d] = %s(%s);" % (i, words[i][1], words[i][2]) for i in n)
            then = " ".join("%s = fg.f[%d];" % (words[i][0], i) for i in n)
        else:
            first = " ".join("fg.f[%d] = %s;" % (i, words[i][0]) for i in n)
            then = " ".join("%s(%s, fg.w[%d]);" % (words[i][1], words[i][2], i) for i in n)
        out.append("{ gow_fg_t fg; %s GOW_FG(fg); %s }" % (first, then))
    return " ".join(out)


def function(body):
    lines = body.split("\n")
    targets = set()
    for line in lines:
        targets.update(TARGET.findall(line[line.index(":"):] if LABEL.match(line) else line))
    out, run, held = [], [], []

    def flush():
        if sum(s.kind is not None for s in run) > 1:
            new = grouped(grouped(run, "load"), "store")
            out.extend("\t" + emit(s) for s in new)
        else:
            out.extend(held)
        run.clear()
        held.clear()

    for line in lines:
        m = LABEL.match(line)
        if m and m.group(1) not in targets:
            held.append(line)  # (nothing jumps there: dropped where the statements around it move)
            continue
        some = parse(line.strip()) if not m and line.startswith("\t") else None
        if some is None:
            flush()
            out.append(line)
        else:
            run.extend(some)
            held.append(line)
    flush()
    return "\n".join(out)


FUNC = re.compile(r"^(?:__attribute__\(\([^\n]*?\)\) )?(?:static )?(?:void|uint64_t|uint32_t|float) \w+\([^\n]*\) \{\n.*?^\}$", re.S | re.M)


def transform(text):
    return FUNC.sub(lambda m: function(m.group(0)) if "B2F(RD" in m.group(0) or "F2B(vf" in m.group(0)
                    or "VSETD(" in m.group(0) or "VGETD(" in m.group(0) else m.group(0), text)


if __name__ == "__main__":
    with open(sys.argv[1], encoding="utf-8") as f:
        result = transform(f.read())
    with open(sys.argv[2], "w", encoding="utf-8") as f:
        f.write(result)
