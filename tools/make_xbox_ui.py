#!/usr/bin/env python3
"""Xbox 360 UI art for the port (assets/xbox_ui: the user's sprite atlas and controller picture) as C arrays.

Writes a C file with the images the runtime draws in place of the game's PlayStation art, each 0xAABBGGRR (red in
the low byte, as runtime/vita/gxm_soft.c's images are), straight alpha:
  gow_xbox_button[4][BUTTON * BUTTON]   A, B, X, Y, each fitted into a square with its aspect kept
  gow_xbox_keys[2][KEY_W * KEY_H]       LB, RB (the shoulder buttons, in place of the Vita's L / R keys)
  gow_xbox_triggers[4][TRIGGER * TRIGGER]  LT, RT (in place of the Vita's rear / front touch prompts), LS, RS (the
                                        sticks pressed: GoW II's "L3 + R3")
  gow_xbox_names[2][NAME_W * NAME_H]    the names LT, RT on a dark key (chests, doors, altars: drawn here)
  gow_xbox_controls[CONTROLS_W * CONTROLS_H]  the controls screen (the Xbox controller with the game's actions)
  gow_xbox_returns[3][RETURN_W * RETURN_H]  "= Collection Menu" in the three languages (the games' title screens)
  gow_xbox_language[LANG_W * LANG_H]    the language screen shown before the game (the flags of the US, Brazil
                                        and Spain, drawn here), with gow_xbox_language_boxes: each flag's box (x0 y0 x1 y1) in it

usage: make_xbox_ui.py <assets/xbox_ui> <out.c>
"""
import json
import os
import sys

from PIL import Image, ImageDraw, ImageFont

BUTTON = 48
KEY_W, KEY_H = 96, 48
TRIGGER = 64
NAME_W, NAME_H = 128, 64
CONTROLS_W, CONTROLS_H = 1024, 576
LANG_W, LANG_H = 960, 540
RETURN_W, RETURN_H = 512, 64
RETURNS = ("Collection Menu", "Menu da Coletânea", "Menú de la Colección")  # hle_sys.c's order: en, pt-BR, es


def sprites(assets):
    meta = json.load(open(os.path.join(assets, "atlas.json")))
    pages = [Image.open(os.path.join(assets, p)).convert("RGBA") for p in meta["pages"]]
    out = {}
    for s in meta["sprites"]:
        x, y, w, h = s["x"], s["y"], s["width"], s["height"]
        out[s["name"]] = pages[s["page"]].crop((x, y, x + w, y + h))
    return out


def fit(img, w, h):
    """img scaled to fit w x h (aspect kept), centred on a transparent canvas"""
    k = min(w / img.width, h / img.height)
    sw, sh = max(1, round(img.width * k)), max(1, round(img.height * k))
    canvas = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    canvas.alpha_composite(img.resize((sw, sh), Image.LANCZOS), ((w - sw) // 2, (h - sh) // 2))
    return canvas


def font(size):
    for f in ("/usr/share/fonts/truetype/dejavu/DejaVuSerif-Bold.ttf",
              "/usr/share/fonts/truetype/liberation/LiberationSerif-Bold.ttf",
              "/usr/share/fonts/truetype/freefont/FreeSerifBold.ttf"):
        if os.path.exists(f):
            return ImageFont.truetype(f, size)
    return ImageFont.load_default()


def sans(size):
    for f in ("/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
              "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
              "/usr/share/fonts/truetype/freefont/FreeSansBold.ttf"):
        if os.path.exists(f):
            return ImageFont.truetype(f, size)
    return ImageFont.load_default()


def flag_us(w, h):
    """the flag of the United States: 13 stripes, the canton with 50 stars (rows of 6 and 5)"""
    s = 4
    img = Image.new("RGB", (w * s, h * s), (255, 255, 255))
    d = ImageDraw.Draw(img)
    sh = h * s / 13
    for i in range(0, 13, 2):
        d.rectangle([0, round(i * sh), w * s, round((i + 1) * sh) - 1], fill=(178, 34, 52))
    cw, ch = round(w * s * 0.4), round(7 * sh)
    d.rectangle([0, 0, cw, ch - 1], fill=(60, 59, 110))
    r = ch * 0.032
    for row in range(9):
        cols = 6 if row % 2 == 0 else 5
        for c in range(cols):
            x = cw * ((2 * c + (1 if row % 2 == 0 else 2)) / 12)
            y = ch * ((row + 1) / 10)
            pts = []
            import math
            for k in range(10):
                a = -math.pi / 2 + k * math.pi / 5
                rr = r if k % 2 == 0 else r * 0.4
                pts.append((x + rr * math.cos(a), y + rr * math.sin(a)))
            d.polygon(pts, fill=(255, 255, 255))
    return img.resize((w, h), Image.LANCZOS)


def flag_br(w, h):
    """the flag of Brazil: the green field, the yellow rhombus, the blue disc and its white band"""
    s = 4
    W, H = w * s, h * s
    img = Image.new("RGB", (W, H), (0, 156, 59))
    d = ImageDraw.Draw(img)
    m = round(W * 0.085)
    d.polygon([(m, H / 2), (W / 2, m * H / W * 1.0 + H * 0.085 - m * H / W), (W - m, H / 2), (W / 2, H - H * 0.085)],
              fill=(255, 223, 0))
    r = H * 0.25
    cx, cy = W / 2, H / 2
    d.ellipse([cx - r, cy - r, cx + r, cy + r], fill=(0, 39, 118))
    # the band: a circle's arc, its centre below the flag's
    band = Image.new("L", (W, H), 0)
    bd = ImageDraw.Draw(band)
    R = r * 2.0
    ox, oy = cx - r * 0.25, cy + r * 1.55
    t = r * 0.16
    bd.ellipse([ox - R - t / 2, oy - R - t / 2, ox + R + t / 2, oy + R + t / 2], fill=255)
    bd.ellipse([ox - R + t / 2, oy - R + t / 2, ox + R - t / 2, oy + R - t / 2], fill=0)
    disc = Image.new("L", (W, H), 0)
    ImageDraw.Draw(disc).ellipse([cx - r, cy - r, cx + r, cy + r], fill=255)
    from PIL import ImageChops
    img.paste((255, 255, 255), (0, 0), ImageChops.multiply(band, disc))
    # a few stars below the band
    import random
    rnd = random.Random(7)
    for _ in range(22):
        a, b = rnd.uniform(-0.8, 0.8), rnd.uniform(0.05, 0.85)
        x, y = cx + a * r, cy + b * r
        if (x - cx) ** 2 + (y - cy) ** 2 < (r * 0.92) ** 2 and (x - ox) ** 2 + (y - oy) ** 2 < (R - t) ** 2:
            sr = H * rnd.choice((0.006, 0.008, 0.011))
            d.ellipse([x - sr, y - sr, x + sr, y + sr], fill=(255, 255, 255))
    return img.resize((w, h), Image.LANCZOS)


def flag_es(w, h):
    """the flag of Spain: red, yellow (twice as high), red, and its coat of arms, simplified, a third from the hoist"""
    s = 8
    W, H = w * s, h * s
    red, yellow = (173, 21, 25), (250, 189, 0)
    white, gold, purple, blue = (240, 240, 240), (214, 160, 30), (140, 60, 120), (0, 60, 150)
    img = Image.new("RGB", (W, H), red)
    d = ImageDraw.Draw(img)
    d.rectangle([0, H // 4, W, H * 3 // 4 - 1], fill=yellow)
    u = H / 100.0  # the drawing's unit: a hundredth of the flag's height
    cx, cy = W / 3, H * 0.515

    def box(x0, y0, x1, y1, **k):
        d.rectangle([cx + x0 * u, cy + y0 * u, cx + x1 * u, cy + y1 * u], **k)

    def ell(x0, y0, x1, y1, **k):
        d.ellipse([cx + x0 * u, cy + y0 * u, cx + x1 * u, cy + y1 * u], **k)

    def crown(x, y, k):
        """the crown: its band, the red cap under gold arches, the orb"""
        box(x - 8 * k, y - 2.4 * k, x + 8 * k, y, fill=gold)
        d.pieslice([cx + (x - 9 * k) * u, cy + (y - 11 * k) * u, cx + (x + 9 * k) * u, cy + (y + 6.2 * k) * u], 180, 360,
                   fill=red, outline=gold, width=max(1, round(1.4 * k * u)))
        for i in (-4.4, 0, 4.4):
            ell(x + (i - 1.3) * k, y - 10.4 * k, x + (i + 1.3) * k, y - 2.4 * k, outline=gold,
                width=max(1, round(0.9 * k * u)))
        ell(x - 1.5 * k, y - 13.4 * k, x + 1.5 * k, y - 10.4 * k, fill=gold)
    # the pillars of Hercules, each with its red ribbon, base and crown
    for sx in (-1, 1):
        x = sx * 15.5
        box(x - 1.9, -8, x + 1.9, 14, fill=white)
        box(x - 2.9, -10, x + 2.9, -8, fill=gold)
        box(x - 2.9, 14, x + 2.9, 16, fill=gold)
        box(x - 3.4, 16, x + 3.4, 18, fill=blue)
        for y in (-3, 5):
            d.polygon([(cx + (x - 3.2) * u, cy + (y + sx * 1.6) * u), (cx + (x + 3.2) * u, cy + (y - sx * 1.6) * u),
                       (cx + (x + 3.2) * u, cy + (y - sx * 1.6 + 3.2) * u),
                       (cx + (x - 3.2) * u, cy + (y + sx * 1.6 + 3.2) * u)], fill=red)
        crown(x, -10, 0.36)
    # the shield: quarters of Castile, Leon, Aragon and Navarre, cut to a round-based shape
    shield = Image.new("RGB", (W, H), red)
    keep, d = d, ImageDraw.Draw(shield)
    box(0, -10, 12, 4, fill=white)                        # Leon
    box(-12, 4, 0, 20, fill=yellow)                       # Aragon: four red pales
    for i in range(4):
        box(-11 + i * 2.8, 4, -9.6 + i * 2.8, 20, fill=red)
    box(-8.6, -5, -3.4, 2, fill=gold)                     # Castile: its castle
    for i in (-8.6, -6.7, -4.8):
        box(i, -7.6, i + 1.4, -5, fill=gold)
    box(-6.7, -1.4, -5.3, 2, fill=blue)
    d.polygon([(cx + x * u, cy + y * u) for x, y in  # Leon: the lion, rampant
               ((3.2, 2.4), (4.4, -1.6), (3.4, -4.2), (5.2, -7.4), (7.8, -7.6), (8.6, -5.6), (7.4, -4.6), (9.6, -3.4),
                (7.6, -2.4), (9.4, 2.4), (7.4, 2.4), (6.2, -0.4), (5.2, 2.4))], fill=purple)
    for k in range(3):                                    # Navarre: its chains
        ell(6 - 1.6 * (k + 0.6), 10 - 1.6 * (k + 0.6), 6 + 1.6 * (k + 0.6), 10 + 1.6 * (k + 0.6), outline=gold,
            width=max(1, round(0.7 * u)))
    box(5.6, 4.6, 6.4, 15.4, fill=gold)
    box(1, 9.6, 11, 10.4, fill=gold)
    ell(-3.4, 0.6, 3.4, 7.4, fill=red)                    # the Bourbons: three gold lilies on blue
    ell(-2.6, 1.4, 2.6, 6.6, fill=blue)
    for x, y in ((-1.1, 3.1), (1.1, 3.1), (0, 5)):
        ell(x - 0.6, y - 0.7, x + 0.6, y + 0.7, fill=gold)
    d = keep
    mask = Image.new("L", (W, H), 0)
    md = ImageDraw.Draw(mask)
    md.rectangle([cx - 12 * u, cy - 10 * u, cx + 12 * u, cy + 8 * u], fill=255)
    md.ellipse([cx - 12 * u, cy - 4 * u, cx + 12 * u, cy + 20 * u], fill=255)
    box(-12.8, -10.8, 12.8, 8, fill=gold)
    ell(-12.8, -4.8, 12.8, 20.8, fill=gold)
    img.paste(shield, (0, 0), mask)
    crown(0, -11, 1.0)
    return img.resize((w, h), Image.LANCZOS)


def language():
    """the language screen: title, the three flags with their names, and what A does"""
    img = Image.new("RGBA", (LANG_W, LANG_H), (8, 6, 6, 255))
    d = ImageDraw.Draw(img)
    # a dark red glow from the top, as the games' menus
    for y in range(LANG_H):
        k = max(0.0, 1.0 - y / (LANG_H * 0.8))
        d.line([(0, y), (LANG_W, y)], fill=(int(8 + 70 * k * k), int(6 + 8 * k * k), int(6 + 4 * k * k), 255))
    gold = (226, 182, 98, 255)
    t = sans(44)
    title = "IDIOMA  /  LANGUAGE"
    tw = d.textlength(title, font=t)
    d.text(((LANG_W - tw) / 2, 52), title, font=t, fill=gold)
    d.line([(LANG_W * 0.25, 118), (LANG_W * 0.75, 118)], fill=(120, 90, 50, 255), width=2)
    fw, fh = 258, 172
    gap = (LANG_W - 3 * fw) // 4
    boxes = [(gap + i * (fw + gap), 184) for i in range(3)]  # in the order of runtime/vita/hle_sys.c's languages
    names = ("English", "Português (Brasil)", "Español (España)")
    lab = sans(27)
    for (x, y), flag, name in zip(boxes, (flag_us(fw, fh), flag_br(fw, fh), flag_es(fw, fh)), names):
        img.paste(flag, (x, y))
        d.rectangle([x - 1, y - 1, x + fw, y + fh], outline=(30, 30, 30, 255), width=1)
        nw = d.textlength(name, font=lab)
        d.text((x + (fw - nw) / 2, y + fh + 22), name, font=lab, fill=(235, 235, 235, 255))
    foot = sans(26)
    msg = "Confirmar / Confirm"
    mw = d.textlength(msg, font=foot)
    d.text(((LANG_W - mw) / 2 + 26, LANG_H - 62), msg, font=foot, fill=(200, 200, 200, 255))
    # the A button's place: left of the message (drawn by the runtime)
    a_box = (round((LANG_W - mw) / 2 + 26 - 48), LANG_H - 66, round((LANG_W - mw) / 2 + 26 - 12), LANG_H - 30)
    return img, [(x, y, x + fw, y + fh) for x, y in boxes], a_box


def controls(assets, sp):
    """the controls screen: the controller picture, the game's actions on leader lines, in its colours"""
    pad = Image.open(os.path.join(assets, "controller_xbox360.jpg")).convert("RGBA")
    # the picture's dark background, made see-through at its edges so the game's own backdrop shows around it
    W, H = CONTROLS_W, CONTROLS_H
    img = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    k = 0.80
    pw, ph = round(pad.width * k), round(pad.height * k)
    px, py = (W - pw) // 2, (H - ph) // 2 + 10
    padk = pad.resize((pw, ph), Image.LANCZOS)
    # fade the photo's black surround to transparent (luminance below a threshold), keeping the outline and buttons
    pxl = padk.load()
    for y in range(ph):
        for x in range(pw):
            r, g, b, a = pxl[x, y]
            lum = max(r, g, b)
            pxl[x, y] = (r, g, b, 0 if lum < 14 else min(255, (lum - 14) * 24))
    img.alpha_composite(padk, (px, py))

    def at(fx, fy):
        """a point on the controller picture (fractions of the original 1376 x 768 photo) on the screen"""
        return (px + fx * pw, py + fy * ph)

    # the controller's parts, measured on the photo
    parts = {
        "lb": at(0.335, 0.300), "rb": at(0.665, 0.300),
        "lt": at(0.360, 0.285), "rt": at(0.640, 0.285),
        "ls": at(0.354, 0.435), "dpad": at(0.423, 0.565), "rs": at(0.582, 0.565),
        "back": at(0.443, 0.440), "start": at(0.553, 0.440),
        "y": at(0.640, 0.378), "x": at(0.602, 0.437), "b": at(0.678, 0.437), "a": at(0.640, 0.494),
    }
    gold = (232, 196, 140, 255)
    f = font(25)
    labels = [
        # (text, anchor part, label position, side): left, right, and the two middle buttons above
        ("MAGIC", "lt", (28, 30), "l"),
        ("BLOCK", "lb", (28, 92), "l"),
        ("WALK / RUN", "ls", (28, 210), "l"),
        ("CHANGE MAGIC", "dpad", (28, 400), "l"),
        ("INTERACT", "rt", (W - 28, 30), "r"),
        ("PUSH", "rb", (W - 28, 92), "r"),
        ("HEAVY ATTACK", "y", (W - 28, 170), "r"),
        ("GRAB", "b", (W - 28, 232), "r"),
        ("ATTACK", "x", (W - 28, 294), "r"),
        ("JUMP", "a", (W - 28, 356), "r"),
        ("ROLL / EVADE", "rs", (W - 28, 430), "r"),
        ("MENUS", "back", (W // 2 - 150, 20), "l"),
        ("PAUSE", "start", (W // 2 + 150, 20), "r"),
    ]
    d = ImageDraw.Draw(img)
    for text, part, (lx, ly), side in labels:
        tw = d.textlength(text, font=f)
        tx = lx if side == "l" else lx - tw
        # shadow, then the gold label
        d.text((tx + 2, ly + 2), text, font=f, fill=(0, 0, 0, 200))
        d.text((tx, ly), text, font=f, fill=gold)
        ux0, ux1 = (lx, lx + tw) if side == "l" else (lx - tw, lx)
        uy = ly + 32
        ex, ey = parts[part]
        # underline, then the leader to the part
        d.line([(ux0, uy), (ux1, uy)], fill=gold, width=2)
        jx = ux1 if side == "l" else ux0
        d.line([(jx, uy), (ex, ey)], fill=gold, width=2)
        d.ellipse([ex - 4, ey - 4, ex + 4, ey + 4], fill=gold)
    # LS + RS: Rage of the Gods, under the controller
    rage = fit(sp["Rage"], 280, 96)
    img.alpha_composite(rage, (20, H - 104))  # bottom left: the game prints "Y = Back" at the bottom centre
    return img


def name_key(text):
    """text in white on a dark key with a light rim, as large as it fits"""
    k = 4
    img = Image.new("RGBA", (NAME_W * k, NAME_H * k), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    d.rounded_rectangle((2 * k, 4 * k, NAME_W * k - 2 * k, NAME_H * k - 4 * k), 12 * k, fill=(16, 16, 18, 215),
                        outline=(200, 200, 200, 235), width=2 * k)
    f = font(44 * k)
    x0, y0, x1, y1 = d.textbbox((0, 0), text, font=f)
    x, y = (NAME_W * k - (x1 - x0)) / 2 - x0, (NAME_H * k - (y1 - y0)) / 2 - y0
    d.text((x + 2 * k, y + 2 * k), text, font=f, fill=(0, 0, 0, 255))
    d.text((x, y), text, font=f, fill=(255, 255, 255, 255))
    return img.resize((NAME_W, NAME_H), Image.LANCZOS)


def return_label(text):
    """"= text" in white small capitals over a dark edge, from the left: the games' footers' look"""
    k = 4
    img = Image.new("RGBA", (RETURN_W * k, RETURN_H * k), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    big, small = font(27 * k), font(21 * k)
    x, base = 6 * k, 44 * k
    for ch in "= " + text:
        f = small if ch.islower() else big
        d.text((x, base), ch.upper(), font=f, fill=(255, 255, 255, 255), anchor="ls", stroke_width=2 * k,
               stroke_fill=(0, 0, 0, 255))
        x += d.textlength(ch.upper(), font=f) + k
    assert x < RETURN_W * k, text
    # the letters again over their neighbours' edges
    x = 6 * k
    for ch in "= " + text:
        f = small if ch.islower() else big
        d.text((x, base), ch.upper(), font=f, fill=(255, 255, 255, 255), anchor="ls")
        x += d.textlength(ch.upper(), font=f) + k
    return img.resize((RETURN_W, RETURN_H), Image.LANCZOS)


def rgba_words(img):
    out = []
    for r, g, b, a in img.getdata():
        out.append(a << 24 | b << 16 | g << 8 | r)
    return out


def emit(f, name, words, per_line=8):
    f.write("const uint32_t %s[%d] = {\n" % (name, len(words)))
    for i in range(0, len(words), per_line):
        f.write("\t" + ", ".join("0x%08Xu" % w for w in words[i:i + per_line]) + ",\n")
    f.write("};\n")


def main():
    assets, out = sys.argv[1], sys.argv[2]
    sp = sprites(assets)
    buttons = [fit(sp[n], BUTTON, BUTTON) for n in ("A_Color", "B_Color", "X_Color", "Y_Color")]
    ctl = controls(assets, sp)
    if len(sys.argv) > 3:
        ctl.save(sys.argv[3])
    with open(out, "w") as f:
        f.write("/* generated by tools/make_xbox_ui.py from assets/xbox_ui: do not edit */\n#include <stdint.h>\n")
        f.write("const unsigned gow_xbox_button_size = %d;\n" % BUTTON)
        f.write("const unsigned gow_xbox_controls_w = %d, gow_xbox_controls_h = %d;\n" % (CONTROLS_W, CONTROLS_H))
        words = []
        for b in buttons:
            words += rgba_words(b)
        emit(f, "gow_xbox_buttons", words)
        f.write("const unsigned gow_xbox_key_w = %d, gow_xbox_key_h = %d;\n" % (KEY_W, KEY_H))
        words = []
        for n in ("LB_Light", "RB_Light"):
            words += rgba_words(fit(sp[n], KEY_W, KEY_H))
        emit(f, "gow_xbox_keys", words)
        f.write("const unsigned gow_xbox_trigger_size = %d;\n" % TRIGGER)
        words = []
        for n in ("LT_Light", "RT_Light", "LS_Button", "RS_Button"):
            words += rgba_words(fit(sp[n], TRIGGER, TRIGGER))
        emit(f, "gow_xbox_triggers", words)
        f.write("const unsigned gow_xbox_name_w = %d, gow_xbox_name_h = %d;\n" % (NAME_W, NAME_H))
        emit(f, "gow_xbox_names", rgba_words(name_key("LT")) + rgba_words(name_key("RT")))
        emit(f, "gow_xbox_controls", rgba_words(ctl))
        f.write("const unsigned gow_xbox_return_w = %d, gow_xbox_return_h = %d;\n" % (RETURN_W, RETURN_H))
        words = []
        for t in RETURNS:
            words += rgba_words(return_label(t))
        emit(f, "gow_xbox_returns", words)
        lang, boxes, a_box = language()
        if len(sys.argv) > 4:
            lang.save(sys.argv[4])
        f.write("const unsigned gow_xbox_language_w = %d, gow_xbox_language_h = %d;\n" % (LANG_W, LANG_H))
        f.write("const int gow_xbox_language_boxes[4][4] = {%s};\n" % ", ".join(
            "{%d, %d, %d, %d}" % b for b in boxes + [a_box]))
        emit(f, "gow_xbox_language", rgba_words(lang))


if __name__ == "__main__":
    main()
