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
NULL_STR = "if (gow_null_strcasecmp(c)) return;"  # libc strcasecmp given a null string (runtime/vita/vita_runtime.c)
HOOKS = {
    "gow1_81141af4": DO_FRAME, "gow1_8114c1a8": SKIP_DECODE,
    "gow1_8110e65c": MATMUL, "gow2_8113d2b4": MATMUL,
    "gow2_8117a5b0": DO_FRAME, "gow2_81184c64": SKIP_DECODE,
    "gow2_811349f6": NULL_NAME,
    "fn_820066cc": NULL_STR,  # (libc, both games)
}
DECLS = "extern void gow_matmul4(Cpu *c);\nextern void gow_movie_do_frame(Cpu *c);\nextern int gow_movie_skip_decode(void);\nextern int gow_null_name(Cpu *c);\nextern int gow_null_strcasecmp(Cpu *c);\n"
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
