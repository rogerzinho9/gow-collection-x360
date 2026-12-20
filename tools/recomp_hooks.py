#!/usr/bin/env python3
"""Calls into the runtime added at the start of a few recompiled functions (the games' Bink 2 library, a matrix product).

The movies are played from MPEG-1 conversions (runtime/vita/movie.c): Bink still reads each movie, keeps its time and
plays its sound, but its video decoding (the slowest code of the game, about ten times too slow for real time on the
console's emulator) is skipped, and the frame is put in Bink's planes before it is drawn.

  BinkDoFrame (bink): the movie's HBINK, whose FrameNum is the frame about to be decoded
  the video decode under it: returns 1 (decoded) without decoding when a conversion is playing

The functions were found by the call chain from Bink's hot code up to the game's movie player; GoW II's are the same
code (same instructions) at other addresses.
usage: as a module (vfp_big_endian.py); or recomp_hooks.py <in.c> <out.c> for a test build
"""
import hashlib
import re
import sys

DO_FRAME = "gow_movie_do_frame(c);"
MATMUL = "gow_matmul4(c); return;"  # the 4x4 matrix product, native (runtime/vita/vita_runtime.c)
SKIP_DECODE = "if (gow_movie_skip_decode()) { c->r[0] = 1; return; }"
NULL_NAME = "if (gow_null_name(c)) return;"  # GoW II: object lookup by a null name (runtime/vita/vita_runtime.c)
# GoW II: the script evaluator asked for a string (r2 = 3) and giving none (0), which its callers use without a test:
# run it (the hook's thread-local flag lets the inner call through) and give an empty string instead
SCRIPT_STR = ("{ static __thread int in_hook; if (!in_hook && c->r[2] == 3u) { uint32_t lr = c->r[14]; in_hook = 1; "
              "gow2_81130522(c); in_hook = 0; if (c->r[0] == 0u) c->r[0] = gow_empty_string(lr); return; } }")
# and the entity code that crashed (gow2_810110bc, r0 = the entity): its kept string (+0xa4, when there is no expression
# for it: +0xa0 = -1) if null
ENTITY_STR = "gow_entity_string(c);"
NULL_STR = "if (gow_null_strcasecmp(c)) return;"  # libc strcasecmp given a null string (runtime/vita/vita_runtime.c)
# the triangle strip builder (both games, the same instructions): native, checked against this original first
def STRIP(name):
    return ("{ static __thread int in_hook; if (!in_hook) { int m = gow_strip_mode(); if (m == 0) { in_hook = 1; "
            "gow_strip_verify(c, %s); in_hook = 0; return; } if (m == 1) { gow_strip_build(c); return; } } }" % name)
# the skeleton's world matrices (both games, the same instructions): native (VMX), checked against this original first
def BONES(name, game, constraint):
    return ("{ static __thread int in_hook; if (!in_hook) { int m = gow_bones_mode(); if (m == 0) { in_hook = 1; "
            "gow_bones_verify(c, %d, %s, %s); in_hook = 0; return; } if (m == 1) { gow_bones(c, %d, %s); return; } } }"
            % (game, name, constraint, game, constraint))
# the skinned skeleton's world and skin matrices (both games, three copies): native (VMX), checked against the original
# first; where it can't (rows not aligned, no VMX) the original runs on
def SKIN(name, variant, constraint):
    return ("{ static __thread int in_hook; if (!in_hook) { int m = gow_skin_mode(%d); if (m == 0) { in_hook = 1; "
            "gow_skin_verify(c, %d, %s, %s); in_hook = 0; return; } if (m == 1 && gow_skin(c, %d, %s)) return; } }"
            % (variant, variant, name, constraint, variant, constraint))
# the float twin of the strip builder (both games): native (VMX), checked against the original first
def STRIP2(name, game):
    return ("{ static __thread int in_hook; if (!in_hook) { int m = gow_strip2_mode(); if (m == 0) { in_hook = 1; "
            "gow_strip2_verify(c, %d, %s); in_hook = 0; return; } if (m == 1 && gow_strip2(c, %d)) return; } }"
            % (game, name, game))
# one particle, whole (both games, the same instructions): native (runtime/vita/particles.c), checked against this
# original first; what it leaves goes on here, with the parts below (particle_hooks)
def PARTICLE(name, game):
    return "if (gow_particle(c, %d, %s)) return;" % (game, name)
# a draw's uniforms (the Render thread, both games, the same instructions): native (runtime/vita/hle_gxm.c), checked first
def UNIFORMS(name, game):
    return "if (gow_uniforms(c, %d, %s)) return;" % (game, name)
# the Render thread's work on a mesh starts here (r0: its lists of values and its program): their lines asked for at
# once, where each was waited for in turn
MATERIAL = "gow_prefetch_material(c->r[0]);"
MESH = "gow_prefetch_mesh(c->r[0]);"  # (and a mesh's command itself, with the next ones: they lie in a row)
HOOKS = {
    "gow1_810a1760": UNIFORMS("gow1_810a1760", 1), "gow2_810d10c0": UNIFORMS("gow2_810d10c0", 2),
    "gow1_810a28a0": MATERIAL, "gow2_810d2200": MATERIAL,
    "gow1_8109d0d6": MESH, "gow2_810cc716": MESH,
    "gow1_81118b58": PARTICLE("gow1_81118b58", 1), "gow2_8114ebb4": PARTICLE("gow2_8114ebb4", 2),
    "gow1_81141af4": DO_FRAME, "gow1_8114c1a8": SKIP_DECODE,
    "gow1_8110e65c": MATMUL, "gow2_8113d2b4": MATMUL,
    "gow2_8117a5b0": DO_FRAME, "gow2_81184c64": SKIP_DECODE,
    "gow2_811349f6": NULL_NAME, "gow2_81130522": SCRIPT_STR, "gow2_810110bc": ENTITY_STR,
    "gow1_810b31ce": STRIP("gow1_810b31ce"), "gow2_810e2eac": STRIP("gow2_810e2eac"),
    "gow1_810d69ee": BONES("gow1_810d69ee", 1, "gow1_810d5f3c"),
    "gow2_8110897c": BONES("gow2_8110897c", 2, "gow2_81107e8c"),
    "gow2_811095a8": SKIN("gow2_811095a8", 0, "gow2_81107e8c"),
    "gow1_810d761a": SKIN("gow1_810d761a", 1, "gow1_810d5f3c"),
    "gow1_810d80e2": SKIN("gow1_810d80e2", 2, "gow1_810d5f3c"),
    "gow2_811090a0": SKIN("gow2_811090a0", 3, "gow2_81107e8c"),
    "gow1_810d7112": SKIN("gow1_810d7112", 4, "gow1_810d5f3c"),
    "gow2_8110a070": SKIN("gow2_8110a070", 5, "gow2_81107e8c"),
    "gow1_810b354e": STRIP2("gow1_810b354e", 1), "gow2_810e329c": STRIP2("gow2_810e329c", 2),
    "fn_82025498": "if (gow_sin(c)) return;",  # (libc's sine and cosine, native: vita_runtime.c)
    "fn_820066cc": NULL_STR,  # (libc, both games)
    # the pad's output block (the DualShock's motors), which the Vita build fills and never sends: kept for the Xbox pad
    "gow1_81109230": "gow_pad_out(c->r[1], c->r[2]);",
    "gow2_8113b7a4": "gow_pad_out(c->r[1], c->r[2]);",
}
DECLS = "extern int gow_uniforms(Cpu *c, int game, void (*original)(Cpu *c));\nvoid gow1_810a1760(Cpu *c);\nvoid gow2_810d10c0(Cpu *c);\nextern void gow_prefetch_material(uint32_t material);\nextern void gow_prefetch_mesh(uint32_t command);\nextern int gow_particle(Cpu *c, int game, void (*original)(Cpu *c));\nvoid gow1_81118b58(Cpu *c);\nvoid gow2_8114ebb4(Cpu *c);\nextern int gow_sin(Cpu *c);\nextern void gow_pad_out(uint32_t channel, uint32_t value);\nextern void gow_matmul4(Cpu *c);\nextern void gow_movie_do_frame(Cpu *c);\nextern int gow_movie_skip_decode(void);\nextern int gow_null_name(Cpu *c);\nextern int gow_null_strcasecmp(Cpu *c);\nextern uint32_t gow_empty_string(uint32_t from);\nextern void gow_entity_string(Cpu *c);\nextern int gow_strip_mode(void);\nextern void gow_strip_build(Cpu *c);\nextern void gow_strip_verify(Cpu *c, void (*orig)(Cpu *c));\nvoid gow1_810b31ce(Cpu *c);\nvoid gow2_810e2eac(Cpu *c);\nextern int gow_bones_mode(void);\nextern void gow_bones(Cpu *c, int game, void (*constraint)(Cpu *c));\nextern void gow_bones_verify(Cpu *c, int game, void (*orig)(Cpu *c), void (*constraint)(Cpu *c));\nvoid gow1_810d69ee(Cpu *c);\nvoid gow1_810d5f3c(Cpu *c);\nvoid gow2_8110897c(Cpu *c);\nvoid gow2_81107e8c(Cpu *c);\nextern int gow_skin_mode(int v);\nextern int gow_skin(Cpu *c, int v, void (*constraint)(Cpu *c));\nextern void gow_skin_verify(Cpu *c, int v, void (*orig)(Cpu *c), void (*constraint)(Cpu *c));\nvoid gow2_811095a8(Cpu *c);\nvoid gow1_810d761a(Cpu *c);\nvoid gow1_810d80e2(Cpu *c);\nvoid gow2_811090a0(Cpu *c);\nvoid gow1_810d7112(Cpu *c);\nvoid gow2_8110a070(Cpu *c);\nextern int gow_strip2_mode(void);\nextern int gow_strip2(Cpu *c, int game);\nextern void gow_strip2_verify(Cpu *c, int game, void (*orig)(Cpu *c));\nvoid gow1_810b354e(Cpu *c);\nvoid gow2_810e329c(Cpu *c);\n"

# ---- loops inside functions, native ----
# The shadow volume builders (gow1_811b6ef4 / gow2_811e3a00 and gow1_811b7924 / gow2_811e4430, the same instructions in
# both games; one shadow a character, so more work with every enemy on screen) each transform two vertex arrays by a
# 4x4 matrix kept in NEON registers. The loop's every lane crossed between integer and float registers. At the loop's
# head, gow_xform_loop (runtime/vita/vita_runtime.c) runs all its remaining iterations in VMX and the code goes on
# after the loop, the registers and the stack word as the loop leaves them; it declines (0) and the loop runs as before
# when it can't. A loop is taken only when its instructions are exactly one of these two (and its registers are locals).
XFORM_A = """vldr s0, [r1]|vldr s1, [r1, #4]|vldr s2, [r1, #8]|vldr s3, [r1, #0xc]|vmul.f32 q1, q10, d0[0]|add r0, sp, #0x28|
vmla.f32 q1, q9, d0[1]|adds r7, #1|vmla.f32 q1, q8, d1[0]|adds r1, #0x10|vmla.f32 q1, q3, d1[1]|cmp r7, sb|
vstmia r0, {d2, d3}|vldr s0, [sp, #0x28]|vldr s1, [sp, #0x2c]|vstr s0, [lr]|vstr s1, [lr, #4]|vldr s0, [sp, #0x30]|
vldr s1, [sp, #0x34]|vstr s0, [lr, #8]|vstr s1, [lr, #0xc]|add.w lr, lr, #0x10""".replace("\n", "").split("|")
XFORM_B = [x.replace("q1, q10", "q9, q8").replace("q1, q9", "q9, q3").replace("q1, q8", "q9, q2")
           .replace("q1, q3", "q9, q1").replace("{d2, d3}", "{d18, d19}").replace("#0x28", "#0x18")
           .replace("#0x2c", "#0x1c").replace("#0x30", "#0x20").replace("#0x34", "#0x24") for x in XFORM_A]
# (columns multiplying x, y, z, w; the result's two d registers; its stack slot)
XFORM_REGS = {"A": ("VD20, VD21, VD18, VD19, VD16, VD17, VD6, VD7", "VD2", "VD3", "0x28u"),
              "B": ("VD16, VD17, VD6, VD7, VD4, VD5, VD2, VD3", "VD18", "VD19", "0x18u")}
XFORM_DECL = ("typedef struct { uint32_t r1, lr, r7; uint64_t d0, d1, a0, a1; } GowXform;\n"
              "extern int gow_xform_loop(GowXform *o, uint32_t r1, uint32_t lr, uint32_t r7, uint32_t n, uint32_t stk, "
              "uint64_t c0, uint64_t c1, uint64_t c2, uint64_t c3, uint64_t c4, uint64_t c5, uint64_t c6, uint64_t c7);\n")
LABEL = re.compile(r"^L_([0-9a-f]+): /\* (.*?) \*/\n", re.M)


def loop_hooks(text):
    labels = list(LABEL.finditer(text))
    edits = []
    for i, m in enumerate(labels):
        if m.group(2) != "vldr s0, [r1]" or i + 24 > len(labels):
            continue
        ops = [labels[i + k].group(2) for k in range(22)]
        kind = "A" if ops == XFORM_A else "B" if ops == XFORM_B else None
        if not kind or labels[i + 22].group(2) != "blt #0x%s" % m.group(1):
            continue
        body = text[m.end():labels[i + 23].start()]
        cols, a0, a1, stk = XFORM_REGS[kind]
        if "VS_PUT(VD0, 0, RD32N(gr1))" not in body or (a0 + " = VS_PUT") not in body:
            continue  # (registers not in locals here)
        code = ("\t{ GowXform xo; if (gow_xform_loop(&xo, gr1, gr14, gr7, gr9, gr13 + %s, %s)) { gr0 = gr13 + %s; "
                "gr1 = xo.r1; gr14 = xo.lr; gr7 = xo.r7; VD0 = xo.d0; VD1 = xo.d1; %s = xo.a0; %s = xo.a1; "
                "goto L_%s; } }\n" % (stk, cols, stk, a0, a1, labels[i + 23].group(1)))
        edits.append((m.end(), code))
    for at, code in reversed(edits):
        text = text[:at] + code + text[at:]
    if edits:  # (declared before the first function that uses it)
        head = [h.start() for h in HEAD.finditer(text) if h.start() < edits[0][0]][-1]
        head = before_macros(text, head)
        text = text[:head] + XFORM_DECL + text[head:]
    return text, len(edits)


# ---- one particle's making (gow1_81118b58 / gow2_8114ebb4, the same instructions), in part native ----
# (runtime/vita/vita_runtime.c) At the head of its random values' two loops, gow_particle_random does both and the code
# goes on after them; at the head of the loop over the values at the particle's age, gow_particle_eval does the slots
# it knows and the loop goes on from there (with the next, or after the loop). Only for exactly these instructions.
PARTICLE_OPS = "4db879219f00d3c25f911483f3b8f0bd0c8d2ac3"
PART_DECL = ("extern int gow_particle_random(uint32_t regs, uint32_t params, uint32_t state, uint32_t desc);\n"
             "extern uint32_t gow_particle_eval(uint32_t slots, uint32_t regs, uint32_t out, uint32_t i, float t0, "
             "float t1, float t2, float t3);\n")


def particle_hooks(text):
    labels = list(LABEL.finditer(text))
    for i, m in enumerate(labels):
        if m.group(2) != "movs r0, #0x4b" or i < 4 or labels[i - 1].group(2) != "str.w r3, [sp, #0x444]":
            continue
        part = labels[i:i + 188]
        ops = "|".join(re.sub(r"#0x8[0-9a-f]{7}", "", re.sub(r"(mov[wt] r0), #0x.*", r"\1", x.group(2))) for x in part)
        if hashlib.sha1(ops.encode()).hexdigest() != PARTICLE_OPS:
            continue
        base = int(m.group(1), 16)
        at = {int(x.group(1), 16) - base: k + i for k, x in enumerate(part)}
        names = []
        for off in (0x230, 0x24e, 0x23e, 0x252):  # s19, s22 (its half square), s21, s23 as last set before the loop
            k = at[off]
            got = re.match(r"\t(?:TR\(\w+\);\n\t)?(vf\d+|V\.f\[\d+\]) = ", text[labels[k].end():labels[k + 1].start()])
            if not got:
                return text, 0
            names.append(got.group(1))
        loop = labels[at[0x256]]
        code = ("\t{ uint32_t pe = gow_particle_eval(gr7, gr9, gr1, gr8, %s); uint32_t pn = (pe & 255u) - gr8; gr7 += 2u * pn; "
                "gr8 += pn; gr1 += 16u * (pe >> 8); if ((pe & 255u) == 8u) goto L_%08x; }\n" % (", ".join(names), base + 0x2a4))
        text = text[:loop.end()] + code + text[loop.end():]
        code = "\tif (gow_particle_random(gr9, gr11, gr2, gr3)) goto L_%08x;\n" % (base + 0x1f6)
        text = text[:m.end()] + code + text[m.end():]
        head = [h.start() for h in HEAD.finditer(text) if h.start() < m.start()][-1]
        head = before_macros(text, head)
        return text[:head] + PART_DECL + text[head:], 1
    return text, 0


HEAD = re.compile(r"^((?:__attribute__\(\(\w+\(\"\w+\"\)\)\) )?void (\w+)\(Cpu \*c\) \{\n)", re.M)


def before_macros(text, at):
    """where the declarations for the function at `at` go: before the macros just above it, which must stay next to it
    (tools/call_registers.py reads them there)"""
    while at and text.startswith("#", text.rfind("\n", 0, at - 1) + 1):
        at = text.rfind("\n", 0, at - 1) + 1
    return at


def apply(text):
    hooked = [(m, HOOKS[m.group(2)]) for m in HEAD.finditer(text) if m.group(2) in HOOKS]
    for m, code in reversed(hooked):
        at = before_macros(text, m.start())
        text = text[:at] + DECLS + text[at:m.end()] + "\t" + code + "\n" + text[m.end():]
    return particle_hooks(loop_hooks(text)[0])[0]


if __name__ == "__main__":
    with open(sys.argv[1], encoding="utf-8") as f:
        text = apply(f.read())
    with open(sys.argv[2], "w", encoding="utf-8") as f:
        f.write(text)
    print("%s: %d hooks" % (sys.argv[2], text.count("gow_movie_do_frame(c);") + text.count("gow_movie_skip_decode())")))
