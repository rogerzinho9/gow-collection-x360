#!/usr/bin/env python3
"""The Xbox font (xbox_font_gow1.bin / xbox_font_gow2.bin, tools/make_texpack.py; also the pt-BR/ copies,
tools/make_font_ptbr.py): the messages' [R2Button] ("Press and hold [R2Button] to open chests") is drawn from the
font's "Ä" place, where the Android port's font has LB. On the PS TV's layout R2 opens the chests, doors and levers,
and this port puts R2 on RT (platform/xbox360/adaptation.c), so LB was wrong there (the user: "the sentence says
press LB to open chests; the right button is RT, which opens them"). Here the font's own RT (at "Ñ" in God of War's
font, "Ò" in God of War II's: told apart by their shape, the trigger taller than the shoulder button) is drawn in
the "Ä" place, as large as the LB that was there.

    make_font_r2.py <xbox_font_gowN.bin> <out .bin>

The output is game art: it goes beside the XEX (or in pt-BR/), never into this repository.
"""
import struct
import sys

from PIL import Image

LB_SEED = (125, 172)                    # inside the LB at "Ä"
RT_SEEDS = [(865, 272), (420, 272)]     # "Ñ" and "Ò": RT in one, RB in the other
NEXT_LEFT, NEXT_RIGHT = 100, 210        # the glyphs beside "Ä" (B before it, Y after it)


def blob(alpha, seed, th=8):
    """the bounding box of the shape at seed (alpha over th, 4-connected)"""
    w, h = alpha.size
    px = alpha.load()
    assert px[seed] > th, 'the font is not laid out as expected (nothing at %s)' % (seed,)
    seen, todo = {seed}, [seed]
    x0 = x1 = seed[0]
    y0 = y1 = seed[1]
    while todo:
        x, y = todo.pop()
        x0, x1, y0, y1 = min(x0, x), max(x1, x), min(y0, y), max(y1, y)
        for nx, ny in ((x + 1, y), (x - 1, y), (x, y + 1), (x, y - 1)):
            if 0 <= nx < w and 0 <= ny < h and (nx, ny) not in seen and px[nx, ny] > th:
                seen.add((nx, ny))
                todo.append((nx, ny))
    return x0, y0, x1 + 1, y1 + 1


def main():
    src, dst = sys.argv[1], sys.argv[2]
    d = open(src, 'rb').read()
    magic, w, h, key = struct.unpack_from('<4sIIQ', d, 0)
    assert magic == b'XTEX' and (w, h) == (1024, 1024), 'not the 1024x1024 Xbox font'
    im = Image.frombytes('RGBA', (w, h), d[20:20 + w * h * 4])
    alpha = im.getchannel('A')
    lb = blob(alpha, LB_SEED)
    assert NEXT_LEFT < lb[0] and lb[2] < NEXT_RIGHT and 40 < lb[3] - lb[1] < 90, 'the LB is not where expected: %s' % (lb,)
    boxes = [blob(alpha, s) for s in RT_SEEDS]
    rt = max(boxes, key=lambda b: (b[3] - b[1]) / (b[2] - b[0]))
    assert (rt[3] - rt[1]) / (rt[2] - rt[0]) > 0.8, 'no trigger-shaped RT found: %s' % (boxes,)
    art = im.crop(rt)
    # as tall as the LB's place (and a little more: the trigger has less body than the shoulder button's wide box)
    th = lb[3] - lb[1] + 6
    tw = round(art.width * th / art.height)
    art = art.resize((tw, th), Image.LANCZOS)
    cx, cy = (lb[0] + lb[2]) // 2, (lb[1] + lb[3]) // 2
    x0, y0 = cx - tw // 2, cy - th // 2
    assert NEXT_LEFT < x0 and x0 + tw < NEXT_RIGHT, 'the RT would not fit in the LB place'
    clear = (max(min(lb[0] - 3, x0), NEXT_LEFT + 1), min(lb[1] - 3, y0), min(max(lb[2] + 3, x0 + tw), NEXT_RIGHT - 1),
             max(lb[3] + 3, y0 + th))
    im.paste((255, 255, 255, 0), clear)
    im.alpha_composite(art, (x0, y0))
    with open(dst, 'wb') as f:
        f.write(struct.pack('<4sIIQ', b'XTEX', w, h, key))
        f.write(im.tobytes())
    print('%s: RT (from %s) in the place of [R2Button], where LB was (%s)' % (dst, rt, lb))


if __name__ == '__main__':
    main()
