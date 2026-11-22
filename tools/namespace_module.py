#!/usr/bin/env python3
"""Give a recompiled module's functions their own names, so two programs linked at the same address can share a build.

The collection menu (eboot.bin) and each game are all linked at 0x81000000, so recomp.py names their functions alike
(fn_81062404 in both). Lookups go by address through each module's own table, so only the C symbols clash: this
renames fn_XXXXXXXX to <prefix>XXXXXXXX in every file given (definitions, prototypes, calls and the table alike).

usage: namespace_module.py <prefix> <file.c|file.h> [...]      (rewrites the files in place; idempotent)
"""
import re
import sys

PATTERN = re.compile(r"\bfn_([0-9a-f]{8})\b")


def main(argv):
    if len(argv) < 3:
        raise SystemExit(__doc__)
    prefix = argv[1]
    for path in argv[2:]:
        with open(path, encoding="utf-8") as f:
            text = f.read()
        new = PATTERN.sub(lambda m: prefix + m.group(1), text)
        if new != text:
            with open(path, "w", encoding="utf-8") as f:
                f.write(new)


if __name__ == "__main__":
    main(sys.argv)
