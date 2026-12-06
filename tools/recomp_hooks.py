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
HOOKS = {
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
    "fn_820066cc": NULL_STR,  # (libc, both games)
}
DECLS = "extern void gow_matmul4(Cpu *c);\nextern void gow_movie_do_frame(Cpu *c);\nextern int gow_movie_skip_decode(void);\nextern int gow_null_name(Cpu *c);\nextern int gow_null_strcasecmp(Cpu *c);\nextern uint32_t gow_empty_string(uint32_t from);\nextern void gow_entity_string(Cpu *c);\nextern int gow_strip_mode(void);\nextern void gow_strip_build(Cpu *c);\nextern void gow_strip_verify(Cpu *c, void (*orig)(Cpu *c));\nvoid gow1_810b31ce(Cpu *c);\nvoid gow2_810e2eac(Cpu *c);\nextern int gow_bones_mode(void);\nextern void gow_bones(Cpu *c, int game, void (*constraint)(Cpu *c));\nextern void gow_bones_verify(Cpu *c, int game, void (*orig)(Cpu *c), void (*constraint)(Cpu *c));\nvoid gow1_810d69ee(Cpu *c);\nvoid gow1_810d5f3c(Cpu *c);\nvoid gow2_8110897c(Cpu *c);\nvoid gow2_81107e8c(Cpu *c);\nextern int gow_skin_mode(int v);\nextern int gow_skin(Cpu *c, int v, void (*constraint)(Cpu *c));\nextern void gow_skin_verify(Cpu *c, int v, void (*orig)(Cpu *c), void (*constraint)(Cpu *c));\nvoid gow2_811095a8(Cpu *c);\nvoid gow1_810d761a(Cpu *c);\nvoid gow1_810d80e2(Cpu *c);\nvoid gow2_811090a0(Cpu *c);\nvoid gow1_810d7112(Cpu *c);\nvoid gow2_8110a070(Cpu *c);\nextern int gow_strip2_mode(void);\nextern int gow_strip2(Cpu *c, int game);\nextern void gow_strip2_verify(Cpu *c, int game, void (*orig)(Cpu *c));\nvoid gow1_810b354e(Cpu *c);\nvoid gow2_810e329c(Cpu *c);\n"
HEAD = re.compile(r"^((?:__attribute__\(\(\w+\(\"\w+\"\)\)\) )?void (\w+)\(Cpu \*c\) \{\n)", re.M)


def apply(text):
    def one(m):
        code = HOOKS.get(m.group(2))
        if not code:
            return m.group(0)
        return DECLS + m.group(1) + "\t" + code + "\n"
    return HEAD.sub(one, text)


if __name__ == "__main__":
    with open(sys.argv[1], encoding="utf-8") as f:
        text = apply(f.read())
    with open(sys.argv[2], "w", encoding="utf-8") as f:
        f.write(text)
    print("%s: %d hooks" % (sys.argv[2], text.count("gow_movie_do_frame(c);") + text.count("gow_movie_skip_decode())")))
