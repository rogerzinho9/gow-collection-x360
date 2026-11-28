#!/usr/bin/env python3
"""A texture replacement for the runtime: a PNG (the Android port's texture packs, from your own copy of it) as a raw
file the console reads without a PNG decoder. The output is game art: it goes beside the XEX, never into this repo.

Format (little-endian): 'XTEX', u32 width, u32 height, u64 key, then width * height RGBA texels (R, G, B, A bytes).
The key is the Android port's: FNV-1a 64 of the original texture's width and height (u32 each) and its first 4096
bytes as they are in memory (runtime/vita/gxm_soft.c computes the same).

usage: make_texpack.py <png> <key hex> <out.bin>
"""
import struct
import sys

from PIL import Image


def main():
    png, key, out = sys.argv[1], int(sys.argv[2], 16), sys.argv[3]
    im = Image.open(png).convert("RGBA")
    with open(out, "wb") as f:
        f.write(struct.pack("<4sIIQ", b"XTEX", im.width, im.height, key))
        f.write(im.tobytes())
    print("%s: %ux%u key %016x" % (out, im.width, im.height, key))


if __name__ == "__main__":
    main()
