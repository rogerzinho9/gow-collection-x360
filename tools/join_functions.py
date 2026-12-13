#!/usr/bin/env python3
"""Join the functions the analysis cut in two, before recomp.py reads them.

A constant that looks like a code pointer (a colour such as 0x8101093e) made the analysis start a function in the middle
of another. The branches that cross the cut then became calls: they leave the loop, and older recompilers also wrote the
return address to lr, which the function was using as a plain variable. Both games have it in the code that reads the
properties of a level's objects, so the later properties of some objects were lost (God of War II's chests never came
out of their generators, its save altars did not work).

A function start is taken for a false one when no bl or blx goes to it, a conditional branch comes to it from a function
whose code goes on to both sides of it. (If a pointer to it exists after all, recomp.py gives it an entry again.) Its code goes back to that function.

usage: join_functions.py <in.data.json> <out.data.json>
"""
import json
import re
import sys

import capstone
from capstone.arm import ARM_OP_IMM

BRANCH = re.compile(r"(b(eq|ne|hs|lo|cs|cc|mi|pl|vs|vc|hi|ls|ge|lt|gt|le)?(\.w|\.n)?|cbn?z)$")


def main(argv):
    if len(argv) != 3:
        raise SystemExit(__doc__)
    with open(argv[1], encoding="utf-8") as f:
        data = json.load(f)
    blocks = [(b["start"], bytes.fromhex(b["bytes"])) for b in data["blocks"] if b.get("init")]
    md = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_THUMB)
    md.detail = True

    def decode(lo, hi):
        for start, code in blocks:
            if start <= lo and hi < start + len(code):
                at = lo
                while at <= hi:
                    for i in md.disasm(code[at - start:hi + 1 - start], at):
                        yield i
                        at = i.address + i.size
                    at += 2

    entries = {v & ~1 for v in data["functions"].values()}
    spans = {}
    for lo, hi, owner in data["bodies"]:
        spans.setdefault(owner, set()).add((lo, hi))
    called, tested, jumps, seen = set(), set(), {}, {}
    for lo, hi, owner in data["bodies"]:
        if (lo, hi) not in seen:
            seen[lo, hi] = [(i.mnemonic, i.operands[-1].imm & 0xffffffff) for i in decode(lo, hi)
                            if i.operands and i.operands[-1].type == ARM_OP_IMM and (i.mnemonic in ("bl", "blx") or BRANCH.match(i.mnemonic))]
        for name, to in seen[lo, hi]:
            if name in ("bl", "blx"):
                called.add(to)
            elif to in entries and to != owner:
                if name not in ("b", "b.w", "b.n"):
                    tested.add(to)
                jumps.setdefault(to, set()).add(owner)

    def inside(a, owner):
        return any(lo <= a <= hi for lo, hi in spans[owner])

    def around(a, owner):
        return min(lo for lo, _ in spans[owner]) < a <= max(hi for _, hi in spans[owner]) + 1

    cut = {a: {o for o in owners if around(a, o) and not inside(a, o)} for a, owners in jumps.items() if a in tested - called}
    false = {a for a, owners in cut.items() if owners}
    # (a piece's own pieces: what jumps back into a false start from its other half)
    more = True
    while more:
        more = False
        for a, owners in jumps.items():
            if a not in called and a not in false and owners and owners <= false:
                false.add(a)
                more = True
    joined = 0
    for owner in sorted(set(spans) - false):
        pieces = {a for a in false if any(owner == o for o in cut.get(a, ()))}
        if not pieces:
            continue
        grew = True
        while grew:  # all the code of the pieces, and of the pieces they lead to
            grew = {b for b in false - pieces if jumps.get(b, set()) & pieces}
            pieces |= grew
        for a in pieces:
            spans[owner] |= spans.get(a, set())
        ranges = []
        for lo, hi in sorted(spans[owner]):
            if ranges and lo <= ranges[-1][1] + 1:
                ranges[-1][1] = max(ranges[-1][1], hi)
            else:
                ranges.append([lo, hi])
        spans[owner] = {tuple(r) for r in ranges}
        joined += len(pieces)
        print("%08x takes in %s" % (owner, " ".join("%08x" % a for a in sorted(pieces))))
    for a in false:
        spans.pop(a, None)
    data["functions"] = {k: v for k, v in data["functions"].items() if v & ~1 not in false}
    data["bodies"] = sorted([lo, hi, owner] for owner, r in spans.items() for lo, hi in r)
    with open(argv[2], "w", encoding="utf-8") as f:
        json.dump(data, f)
    print("%d false starts" % len(false))


if __name__ == "__main__":
    main(sys.argv)
