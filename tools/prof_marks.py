#!/usr/bin/env python3
"""Marks for the console's sampling profiler (runtime/vita/vita_runtime.c, "gow: profile" lines in the log).

Each recompiled function notes its own guest address in a thread-local word (GOW_PROF, rt.h) when it starts and again
after each call it makes returns (appended to its RSI / RSIC macros, which reload its registers after a call). A thread
on another core reads the game's main and Render threads' words about a thousand times a second, so the counts say
which function each thread was in: one store per function entry and per call, and no reads on the game's threads.

usage: as a module (vfp_big_endian.py)
"""
import re

HEAD = re.compile(r"^((?:__attribute__\(\([^\n]*?\)\) )?void (?:gow1|gow2|fn)_([0-9a-f]{8})\(Cpu \*c\) \{\n)", re.M)
RS_IN = re.compile(r"^(#define RSIC? .*?) *$", re.M)


def transform(text):
    out, start = [], 0
    for m in HEAD.finditer(text):
        mark = "GOW_PROF(0x%su);" % m.group(2)
        # the macros defined for this function sit between the previous function's end and its head
        between = text[start:m.start()]
        out.append(RS_IN.sub(lambda r: "%s %s" % (r.group(1), mark), between))
        out.append(m.group(1) + "\t" + mark + "\n")
        start = m.end()
    out.append(text[start:])
    return "".join(out)
