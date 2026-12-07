#!/usr/bin/env python3
"""The Xbox font (xbox_font_gow1.bin / xbox_font_gow2.bin, tools/make_texpack.py) for Brazilian Portuguese: the game's
HUD font has no ã or õ, so tools/make_translation.py writes them as ä and ö, and here those two letters get a tilde in
place of their two dots. (The font's lower case is small capitals: the other accented letters Portuguese needs are
there, and its accented capitals are the controller's buttons, so make_translation.py writes Á É Ê ... as á é ê ....)

    make_font_ptbr.py <xbox_font_gowN.bin> <out .bin>

Both games' fonts have the letters in the same places (1024x1024): checked before anything is drawn. The output is
game art: it goes in pt-BR/ beside the XEX (runtime/vita/gxm_soft.c reads it there when that language is chosen),
never into this repository.
"""
import math
import struct
import sys

from PIL import Image, ImageDraw

# the two dots of ö and ä: x0, y0, x1, y1 (the letter's body starts at y 459)
DOTS = {'ö': (391, 437, 437, 457), 'ä': (831, 437, 877, 457)}


def main():
    src, dst = sys.argv[1], sys.argv[2]
    d = open(src, 'rb').read()
    magic, w, h, key = struct.unpack_from('<4sIIQ', d, 0)
    assert magic == b'XTEX' and (w, h) == (1024, 1024), 'not the 1024x1024 Xbox font'
    im = Image.frombytes('RGBA', (w, h), d[20:20 + w * h * 4])
    for ch, (x0, y0, x1, y1) in DOTS.items():
        # two blobs, apart, and nothing else in the box
        alpha = [[im.getpixel((x, y))[3] > 80 for x in range(x0, x1)] for y in range(y0, y1)]
        cols = [any(alpha[y][x] for y in range(len(alpha))) for x in range(x1 - x0)]
        runs = sum(1 for i, c in enumerate(cols) if c and (i == 0 or not cols[i - 1]))
        assert runs == 2, '%s: the font is not laid out as expected (%d marks over the letter)' % (ch, runs)
        for y in range(y0, y1):
            for x in range(x0, x1):
                im.putpixel((x, y), (255, 255, 255, 0))
        # the tilde: one wave across the dots' width, as thick as the accents of ò / ó, drawn at 4x and reduced
        s = 4
        bw, bh = (x1 - x0) * s, (y1 - y0) * s
        mark = Image.new('L', (bw, bh), 0)
        md = ImageDraw.Draw(mark)
        pts = []
        for i in range(61):
            t = i / 60
            x = (0.04 + 0.92 * t) * bw
            y = bh * (0.52 - 0.26 * math.sin(2 * math.pi * t))
            pts.append((x, y))
        md.line(pts, fill=255, width=round(9 * s), joint='curve')
        for p in (pts[0], pts[-1]):
            r = 9 * s / 2
            md.ellipse([p[0] - r, p[1] - r, p[0] + r, p[1] + r], fill=255)
        mark = mark.resize((x1 - x0, y1 - y0), Image.LANCZOS)
        for y in range(y1 - y0):
            for x in range(x1 - x0):
                a = mark.getpixel((x, y))
                if a:
                    im.putpixel((x0 + x, y0 + y), (255, 255, 255, a))
    with open(dst, 'wb') as f:
        f.write(struct.pack('<4sIIQ', b'XTEX', w, h, key))
        f.write(im.tobytes())
    print('%s: ä and ö drawn as ã and õ' % dst)


if __name__ == '__main__':
    main()
