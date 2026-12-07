#!/usr/bin/env python3
"""Xbox 360 UI art for the port (assets/xbox_ui: the user's sprite atlas and controller picture) as C arrays.

Writes a C file with the images the runtime draws in place of the game's PlayStation art, each 0xAABBGGRR (red in
the low byte, as runtime/vita/gxm_soft.c's images are), straight alpha:
  gow_xbox_button[4][BUTTON * BUTTON]   A, B, X, Y, each fitted into a square with its aspect kept
  gow_xbox_keys[2][KEY_W * KEY_H]       LB, RB (the shoulder buttons, in place of the Vita's L / R keys)
  gow_xbox_triggers[2][TRIGGER * TRIGGER]  LT, RT (in place of the Vita's rear / front touch prompts)
  gow_xbox_controls[CONTROLS_W * CONTROLS_H]  the controls screen (the Xbox controller with the game's actions)

usage: make_xbox_ui.py <assets/xbox_ui> <out.c>
"""
import json
import os
import sys

from PIL import Image, ImageDraw, ImageFont

BUTTON = 48
KEY_W, KEY_H = 96, 48
TRIGGER = 64
CONTROLS_W, CONTROLS_H = 1024, 576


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
        for n in ("LT_Light", "RT_Light"):
            words += rgba_words(fit(sp[n], TRIGGER, TRIGGER))
        emit(f, "gow_xbox_triggers", words)
        emit(f, "gow_xbox_controls", rgba_words(ctl))


if __name__ == "__main__":
    main()
