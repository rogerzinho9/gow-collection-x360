#!/usr/bin/env python3
"""Copy recompiled C for a big-endian host (Xbox 360), fixing the VFP register view.

rt.h keeps the VFP/NEON registers as a union: s[64] and f[64] (single precision) over d[32] and fd[32] (double). The
Vita and the generated code take S(2k) as the low half of D(k), which is where it lies on a little-endian host. On the
big-endian Xenon the low half of d[k] is s[2k + 1], so every constant single-register index is swapped with its
pair: ".s[N]" -> ".s[N^1]", ".f[N]" -> ".f[N^1]". The d[] and fd[] views are untouched. The memcpy that move NEON lanes
between d registers and arrays become VFP_GETV / VFP_SETV (rt.h). Last, each module's functions are given their registers
as arguments (tools/call_registers.py), with <in dir>/img/<module>.img at hand for its jump tables and pointers.

--host: the PC test's build, the same changes but for the byte order, the native functions and the profiler's marks;
--check: there, the registers nobody is said to read are filled with junk at every call.

usage: vfp_big_endian.py [--host [--check]] <in dir> <out dir> <file> [<file> ...]   (paths relative to <in dir>)
"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import call_protocol  # noqa: E402
import call_registers  # noqa: E402
import flags  # noqa: E402
import float_groups  # noqa: E402
import neon_locals  # noqa: E402
import recomp_hooks  # noqa: E402
import vfp_scalar  # noqa: E402
import prof_marks  # noqa: E402

FZ_FLOAT = re.compile(r"\bFZF\((?!VF_OF\()")

PATTERN = re.compile(r"\.(s|f)\[(\d+)\]")
# element copies between d registers and temporary arrays (vmovl, vshll, vext, vector arithmetic...) and lane loads and
# stores: memcpy takes the host's byte order, so on big-endian they go through rt.h's VFP_GETV / VFP_SETV (arrays) and
# VFP_STB / VFP_LDB (bytes k.. of a register's image), which move lanes by value. A register is c->vfp.d[N] or V.d[N]
# (the copy a function keeps in locals).
REG = r"&(?:c->vfp|V)\.d\[\d+\]"
ARR = r"\w+(?: \+ \d+)?"
GET = re.compile(r"memcpy\((" + ARR + r"), (" + REG + r"), (\d+)\)")
SET = re.compile(r"memcpy\((" + REG + r"), (" + ARR + r"), (\d+)\)")
STB = re.compile(r"memcpy\((G\([^()]*\)|" + ARR + r"), \(\(uint8_t \*\)(" + REG + r")\) \+ (\w+), (\d+)\)")
LDB = re.compile(r"memcpy\(\(\(uint8_t \*\)(" + REG + r")\) \+ (\w+), (G\([^()]*\)|" + ARR + r"), (\d+)\)")
# elements of a register's little-endian byte image (an array VFP_GETV filled byte by byte, e.g. vrhadd.s16's): read and
# written with memcpy they took the host's order, and each 16-bit lane came out byte-swapped on the Xenon
ELEM_GET = re.compile(r"memcpy\(&(\w+), (\w+) \+ k \* ([248]), \3\)")
ELEM_SET = re.compile(r"memcpy\((\w+) \+ k \* ([248]), &(\w+), \2\)")


# functions doing much NEON work (Bink's IDCT and motion compensation, the games' skinning and math): built at -O3,
# which keeps more of the temporary lane arrays in registers. On the in-order Xenon each of them stored and loaded back
# from the stack stalls (load-hit-store); -O3 for the whole game takes hours to build and does little for scalar code.
NEON_FUNC = re.compile(r"^(void \w+\(Cpu \*c\) \{\n)(.*?^\}\n)", re.S | re.M)
NEON_HEAVY = 20


def hot_neon(text):
    def mark(m):
        if m.group(2).count("VFP_GETV") + m.group(2).count("VFP_SETV") < NEON_HEAVY:
            return m.group(0)
        return '__attribute__((optimize("O3"))) ' + m.group(0)
    return NEON_FUNC.sub(mark, text)


# vext.32 / vext.64 (a rotation of 32-bit lanes: the games' matrix code turns vectors with it) went through a byte array
# (memcpy in and out), which kept the whole function's registers in the union V, in memory (vfp_scalar.py leaves
# functions with &V alone): among them the hottest of God of War's logic in the console's profile. Written as float
# copies of the lanes it moves (d[k]'s lanes are f[2k] and f[2k + 1] in the Vita's view, before the index swap), all
# read before any is written (the destination may be a source).
VEXT = re.compile(r"\{ uint8_t t\[\d+\]; memcpy\(t, &(V|c->vfp)\.d\[(\d+)\], (8|16)\); "
                  r"memcpy\(t \+ \3, &\1\.d\[(\d+)\], \3\); memcpy\(&\1\.d\[(\d+)\], t \+ (\d+), \3\); \}")


def _vext(m):
    reg, a, n, b, d, k = m.group(1), int(m.group(2)), int(m.group(3)), int(m.group(4)), int(m.group(5)), int(m.group(6))
    if k % 4:
        return m.group(0)
    lanes = [2 * a + i for i in range(n // 4)] + [2 * b + i for i in range(n // 4)]
    take = lanes[k // 4:k // 4 + n // 4]
    reads = ", ".join("x%d = %s.f[%d]" % (i, reg, src) for i, src in enumerate(take))
    writes = " ".join("%s.f[%d] = x%d;" % (reg, 2 * d + i, i) for i in range(len(take)))
    return "{ float %s; %s }" % (reads, writes)


# a NEON instruction's lanes, made as floats, were turned into their bits to be stored ({ uint32_t t0 = F2B(...); ...
# V.s[5] = t0; }) and read back as floats by the next instruction: on the Xenon a value goes between float and integer
# registers only through memory, a load-hit-store stall (~40 cycles) each way, two a lane, eight for a vmla.f32 of a q
# register (the games' matrix and skinning math). Kept as floats (V.f[5] = t0): the same bits, stored by stfs as F2B's
# memcpy did. Only lines whose temporaries go nowhere else; those of registers held as 64-bit locals (VS_PUT) stay.
LANE_LINE = re.compile(r"^(\t+)\{ (uint32_t t\d+ = F2B\(.*) \}$")
LANE_DECL = re.compile(r"^uint32_t (t\d+) = F2B\((.*)\)$")
LANE_STORE = re.compile(r"^((?:c->vfp|V)\.)s(\[\d+\]) = (t\d+)$")
LANE_LOCAL = re.compile(r"^(vf\d+) = B2F\((t\d+)\)$")


def _balanced(e):
    depth = 0
    for ch in e:
        depth += (ch == "(") - (ch == ")")
        if depth < 0:
            return False
    return depth == 0


def _lane_line(m):
    decls, out = set(), []
    for part in m.group(2).rstrip(";").split("; "):
        d = LANE_DECL.match(part)
        if d and _balanced(d.group(2)) and d.group(1) not in decls and len(out) == len(decls):
            decls.add(d.group(1))
            out.append("float %s = %s" % (d.group(1), d.group(2)))
            continue
        st = LANE_STORE.match(part)
        if st and st.group(3) in decls:
            out.append("%sf%s = %s" % (st.group(1), st.group(2), st.group(3)))
            continue
        lo = LANE_LOCAL.match(part)
        if lo and lo.group(2) in decls:
            out.append("%s = %s" % (lo.group(1), lo.group(2)))
            continue
        return m.group(0)
    return "%s{ %s; }" % (m.group(1), "; ".join(out))


def lane_floats(text):
    return LANE_LINE.sub(_lane_line, text)


# the stack guard's address, the code's only reference to the imported variables' slots: moved (memory/guest_memory.h)
GUARD = "(0xfff0u << 16)"


# newer recomp.py: a cache at each computed call, and a computed jump's unknown target looked up (both as before here)
NEW_HEADER = re.compile(r"^static inline GuestFn recomp_lookup_here\(.*\n#undef RECOMP_IC_MISS\n#define RECOMP_IC_MISS recomp_lookup_here\n", re.M)
NEW_JUMP = re.compile(r"^(\tdefault: )\{ GuestFn f = recomp_lookup_here\(c->r\[15\]\); if \(f\) .*(?:(\{ RSO return; \})|(?<=1\); )return;)$", re.M)


def old_calls(text):
    text = text.replace("GuestFn f = RECOMP_LOOKUP_IC(t & ~1u);", "GuestFn f = recomp_lookup(t & ~1u);")
    text = NEW_HEADER.sub("", text)
    return NEW_JUMP.sub(lambda m: m.group(1) + ("{ RSO recomp_unimplemented(c, c->r[15]); } { RSO return; }" if m.group(2)
                                                else "recomp_unimplemented(c, c->r[15]); return;"), text)


def convert(text, host=False, memory=None):
    text = old_calls(text)
    text = text.replace(GUARD, "(0x80f0u << 16)")
    text = call_protocol.transform(text, False)
    text = VEXT.sub(_vext, text)
    # first, on the Vita's view: NEON-heavy functions keep their registers in locals (tools/neon_locals.py)
    text = neon_locals.transform(text, lambda body: body.count("memcpy(") >= NEON_HEAVY)[0]
    if not host:
        text = PATTERN.sub(lambda m: ".%s[%d]" % (m.group(1), int(m.group(2)) ^ 1), text)
    # then the VFP registers of functions that only use them as numbers become float locals (tools/vfp_scalar.py)
    text = vfp_scalar.transform(text, not host)[0]
    text = GET.sub(r"VFP_GETV(\1, \2, \3)", text)
    text = SET.sub(r"VFP_SETV(\1, \2, \3)", text)
    text = STB.sub(r"VFP_STB(\1, \2, \3, \4)", text)
    text = LDB.sub(r"VFP_LDB(\1, \2, \3, \4)", text)
    text = ELEM_GET.sub(r"VFP_LE_GET(&\1, \2 + k * \3, \3)", text)
    text = ELEM_SET.sub(r"VFP_LE_SET(\1 + k * \2, &\3, \2)", text)
    if not host:  # (the native versions are the console's)
        text = recomp_hooks.apply(hot_neon(text))
    # NEON's flush of a float value: FZR (float compare, rt.h) except on values made from bits (VF_OF: FZF, in integers)
    text = FZ_FLOAT.sub("FZR(", text)
    text = re.sub(r"^\t+\{ uint32_t t\d+ = F2B\(.*\}$", lambda m: lane_floats(m.group(0)), text, flags=re.M)
    if memory is not None:  # (the jump tables first: until then every instruction may be jumped to)
        text = call_registers.FUNC.sub(lambda m: m.group(0) if "JUMP(" not in m.group(4) else
                                       m.group(0).replace(m.group(4), call_registers.tables(m.group(4), memory)), text)
    text = flags.transform(text)  # (compares and their conditions: tools/flags.py)
    return text if host else prof_marks.transform(text)


# the functions the runtime calls by name, or is given by a hook (tools/recomp_hooks.py)
NAMED = re.findall(r"void (gow\d_[0-9a-f]+)\(Cpu \*c\);", recomp_hooks.DECLS)


# NEON's flush of each operand and each result, left to the FPU itself (FZN in rt.h: nothing on the console, whose guest
# threads run with the FPSCR's NI bit, as the Vita's run with FZ): a vmul.f32 of a q register made sixteen float compares,
# each with a branch that waits for it, the most of the work in the games' vector math. The functions the runtime checks
# its native versions against (tools/recomp_hooks.py) keep the exact test.
FUNC_HEAD = re.compile(r"^(?:static )?(?:uint64_t|void|uint32_t) (\w+?)(?:_q)?\(Cpu \*c[^;\n]*\{", re.M)
DSB = re.compile(r"(/\* dsb sy \*/\n)\t__atomic_thread_fence\(__ATOMIC_SEQ_CST\);")


def light_floats(text, game):
    heads = list(FUNC_HEAD.finditer(text))
    out = [text[:heads[0].start()]] if heads else [text]
    for i, m in enumerate(heads):
        body = text[m.start():heads[i + 1].start() if i + 1 < len(heads) else len(text)]
        out.append(body if m.group(1) in recomp_hooks.HOOKS else body.replace("FZR(", "FZN("))
    text = "".join(out)
    # the games' dsb (both games' render command list: one before each command is linked in, and the reader's): GOW_DSB
    return DSB.sub(r"\1\tGOW_DSB();", text) if game else text


def module(src, names, host, check):
    """a module's files, converted, its calls last of all and as a whole (tools/call_registers.py)"""
    program = os.path.basename(os.path.dirname(names[0])).replace("_linked", "")
    path = os.path.join(src, "img", program + ".img")
    memory = call_registers.image(path) if os.path.exists(path) else None
    texts = {}
    for name in names:
        with open(os.path.join(src, name), encoding="utf-8") as f:
            texts[name] = convert(f.read(), host, memory)
    texts = call_registers.transform(texts, program.startswith("lib"), NAMED, check, None, memory, not host)[0]
    # (float loads and stores in groups: tools/float_groups.py)
    game = not program.startswith("lib") and program != "eboot"
    return {name: light_floats(float_groups.transform(text), game) if name.endswith(".c") else text
            for name, text in texts.items()}


def main(argv):
    host, check = "--host" in argv, "--check" in argv
    argv = [a for a in argv if not a.startswith("--")]
    if len(argv) < 4:
        raise SystemExit(__doc__)
    src, dst = argv[1], argv[2]
    modules = {}
    for name in argv[3:]:
        modules.setdefault(os.path.dirname(name), []).append(name)
    for names in modules.values():
        for name, new in module(src, names, host, check).items():
            out = os.path.join(dst, name)
            os.makedirs(os.path.dirname(out), exist_ok=True)
            # rewrite only when it changes, so the build doesn't redo untouched files
            if os.path.exists(out):
                with open(out, encoding="utf-8") as f:
                    if f.read() == new:
                        continue
            with open(out, "w", encoding="utf-8") as f:
                f.write(new)


if __name__ == "__main__":
    main(sys.argv)
