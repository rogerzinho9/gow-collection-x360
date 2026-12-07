"""GoW I's FLP menus (the Flash-like UI records FLP_Shell / FLP_HUD): read their static labels and write them with
new text. Only what translating the labels needs: the tables before the labels (handlers, meshes, fonts) are read to
reach them, the labels are rewritten, and everything after them is kept byte for byte (the file has no absolute
pointers, only offsets into its string section, so the labels may change size).

GoW I's layout (0x60 header; counts u32 at 0xc handlers, 0x14 meshes, 0x1c fonts, 0x24 static labels), each table
its heads then its bodies, aligned to 4. A label: a 0x24 head (x s16 at 0x10, size of its commands u32 at 0x14),
then commands: a byte with 0x80 set opens one (flags 8 font u16 + scale s16, 4 colour 4 bytes, 2 x s16, 1 y s16),
a byte without it is a count of glyphs (glyph u16, advance s16) for the open one.

    flp_labels.py <file.flp> dump     the labels as text, by index
"""
import struct
import sys


def pad4(p):
    return (p + 3) & ~3


class Font:
    def __init__(self, b, p):
        self.count, = struct.unpack_from('<I', b, p)
        self.size, = struct.unpack_from('<h', b, p + 6)
        self.flags, = struct.unpack_from('<H', b, p + 0xc)

    def body(self, b, p):
        if self.flags & 6:  # glyph meshes: heads of 8 (material count at +2), then 8 per material
            n = []
            for _ in range(self.count):
                n.append(struct.unpack_from('<H', b, p + 2)[0])
                p += 8
            p += 8 * sum(n)
        self.widths = list(struct.unpack_from('<%dh' % self.count, b, p))
        p = pad4(p + 2 * self.count)
        k = 0x100 if self.flags & 1 else self.count
        self.cmap = list(struct.unpack_from('<%dh' % k, b, p))
        return pad4(p + 2 * k)

    def glyph(self, ch):
        c = ord(ch)
        return self.cmap[c] if c < len(self.cmap) and self.cmap[c] >= 0 else None


def parse_cmds(d):
    out, cur, i = [], None, 0
    while i < len(d):
        op = d[i]
        i += 1
        if op & 0x80:
            cur = {'flags': op & 0x7f, 'glyphs': []}
            out.append(cur)
            if op & 8:
                cur['font'], cur['scale'] = struct.unpack_from('<Hh', d, i)
                i += 4
            if op & 4:
                cur['color'] = bytes(d[i:i + 4])
                i += 4
            if op & 2:
                cur['x'], = struct.unpack_from('<h', d, i)
                i += 2
            if op & 1:
                cur['y'], = struct.unpack_from('<h', d, i)
                i += 2
        else:
            if cur is None:
                cur = {'flags': 0, 'glyphs': []}
                out.append(cur)
            cur['glyphs'] += [struct.unpack_from('<Hh', d, i + 4 * k) for k in range(op)]
            i += 4 * op
    return out


def write_cmds(cmds):
    o = bytearray()
    for c in cmds:
        f = c['flags']
        if f:
            o.append(f | 0x80)
            if f & 8:
                o += struct.pack('<Hh', c['font'], c['scale'])
            if f & 4:
                o += c['color']
            if f & 2:
                o += struct.pack('<h', c['x'])
            if f & 1:
                o += struct.pack('<h', c['y'])
        g = c['glyphs']
        while g or not f:  # at most 127 glyphs a count byte
            o.append(min(len(g), 0x7f))
            for gid, wd in g[:0x7f]:
                o += struct.pack('<Hh', gid, wd)
            g, f = g[0x7f:], 1
    return bytes(o)


class FLP:
    def __init__(self, b):
        assert struct.unpack_from('<I', b, 0)[0] != 0x1b, "GoW II's FLP version: not handled"
        nh, nm, nf, ns = (struct.unpack_from('<I', b, o)[0] for o in (0xc, 0x14, 0x1c, 0x24))
        p = 0x60
        self.handlers = [struct.unpack_from('<HH', b, p + 4 * i) for i in range(nh)]
        p += 4 * nh
        mats = []
        for _ in range(nm):
            mats.append(struct.unpack_from('<H', b, p + 2)[0])
            p += 8
        p += 8 * sum(mats)
        self.fonts = []
        for _ in range(nf):
            self.fonts.append(Font(b, p))
            p += 0x24
        for ft in self.fonts:
            p = ft.body(b, p)
        self.before = bytes(b[:p])
        self.heads = []
        for _ in range(ns):
            self.heads.append(bytearray(b[p:p + 0x24]))
            p += 0x24
        self.labels = []
        for h in self.heads:
            n, = struct.unpack_from('<I', h, 0x14)
            self.labels.append(parse_cmds(b[p:p + n]))
            p = pad4(p + n)
        self.after = bytes(b[p:])

    def font_of(self, handle):
        if handle < len(self.handlers) and self.handlers[handle][0] == 3 and self.handlers[handle][1] < len(self.fonts):
            return self.fonts[self.handlers[handle][1]]
        return self.fonts[0]

    def text(self, i):
        s, font = [], self.fonts[0]
        for c in self.labels[i]:
            if 'font' in c:
                font = self.font_of(c['font'])
            inv = {g: chr(ch) for ch, g in enumerate(font.cmap) if g >= 0}
            s.append(''.join(inv.get(g, '?') for g, _ in c['glyphs']))
        return ' | '.join(s)

    def write(self):
        w = bytearray(self.before)
        datas = [write_cmds(c) for c in self.labels]
        for h, d in zip(self.heads, datas):
            struct.pack_into('<I', h, 0x14, len(d))
            w += h
        for d in datas:
            w += d
            w += bytes(pad4(len(d)) - len(d))
        return bytes(w + self.after)


# ---- translating
def _advances(f):
    """{(font, scale): {glyph: advance}} as the file's own labels space them, and {glyph: advance per 1000 of scale}"""
    from collections import Counter, defaultdict
    by, rel = defaultdict(lambda: defaultdict(Counter)), defaultdict(Counter)
    for cmds in f.labels:
        key = None
        for c in cmds:
            if 'font' in c:
                key = (c['font'], c['scale'])
            if key is None:
                continue
            for g, w in c['glyphs']:
                by[key][g][w] += 1
                if key[1]:
                    rel[g][round(w * 1000 / key[1])] += 1
    return ({k: {g: c.most_common(1)[0][0] for g, c in v.items()} for k, v in by.items()},
            {g: c.most_common(1)[0][0] / 1000 for g, c in rel.items()})


class Translator:
    def __init__(self, f, fix):
        self.f, self.fix = f, fix  # fix: a letter the font lacks -> the letters to write instead
        self.adv, self.prop = _advances(f)

    def glyphs(self, text, key):
        font = self.f.font_of(key[0])
        out = []
        for ch in text:
            g = font.glyph(ch)
            if g is None:
                for alt in self.fix(ch):
                    g2 = font.glyph(alt)
                    if g2 is not None:
                        out.append(self._w(g2, key))
                continue
            out.append(self._w(g, key))
        return out

    def _w(self, g, key):
        w = self.adv.get(key, {}).get(g)
        if w is None:
            font = self.f.font_of(key[0])
            w = round(self.prop[g] * key[1]) if g in self.prop else round(font.widths[g] * 0.73 * key[1] / 720)
        return (g, w)

    def apply(self, i, text):
        """label i shows text ('|' between lines, '@' where the original leaves room for an icon); True if done"""
        cmds = self.f.labels[i] if i < len(self.f.labels) else None
        if not cmds or 'font' not in cmds[0]:
            return False
        if len(cmds) > 1 or '|' in text or '@' in text:  # '@': the icon's room kept in place (_lines)
            return self._lines(i, cmds, text)
        c0 = cmds[0]
        key = (c0['font'], c0['scale'])
        gl = self.glyphs(text, key)
        if not gl:
            return False
        w_old, w_new = sum(w for _, w in c0['glyphs']), sum(w for _, w in gl)
        h = self.f.heads[i]
        x, = struct.unpack_from('<h', h, 0x10)
        if x == 0 or text.startswith('='):
            nx = x                                    # left edge, beside an icon ("= Back")
        else:
            # the original's middle kept: GoW I's menus centre their labels on a point of their own (most on 1438, not
            # on the clip's origin), which the old test (a middle near 0, else the right edge kept) missed: the longer
            # Portuguese ran off to the left ("Reiniciar do Último Checkpoint")
            nx = round(x + w_old / 2 - w_new / 2)
        struct.pack_into('<h', h, 0x10, max(-32768, min(32767, nx)))
        self.f.labels[i] = [dict(c0, glyphs=gl)]
        return True

    def _lines(self, i, cmds, text):
        rows, key = [], None
        for k, c in enumerate(cmds):
            if 'font' in c:
                key = (c['font'], c['scale'])
            if k and not c['flags'] & 1:
                return False  # a command going on with the line before (a font change mid-line): left as it is
            rows.append((key, c.get('x', 0) or 0, c.get('y', 0) or 0, sum(w for _, w in c['glyphs']), c['glyphs']))
        centres = [x + w / 2 for _, x, _, w, _ in rows]
        tol = max(60, max(r[3] for r in rows) * 0.06)
        centred = max(centres) - min(centres) <= tol * 2
        axis, left = sum(centres) / len(centres), min(r[1] for r in rows)
        space = self.f.font_of(rows[0][0][0]).glyph(' ')
        new = []
        for k, t in enumerate(text.split('|')):
            if k < len(rows):
                key, xo, y, _, go = rows[k]
            else:  # more lines than the original: spaced as its last two
                step = rows[-1][2] - rows[-2][2] if len(rows) > 1 else 460
                key, xo, y, go = rows[-1][0], 0, rows[-1][2] + step * (k - len(rows) + 1), []
            x = None
            if '@' in t and k < len(rows):  # the icon's room: the original's longest run of spaces, kept in place
                best, run = [], []
                for j, (g, _) in enumerate(go):
                    if g == space:
                        run = run + [j] if run and run[-1] == j - 1 else [j]
                        best = run if len(run) > len(best) else best
                if len(best) >= 2:
                    a, b = t.split('@', 1)
                    ga = self.glyphs(a, key)
                    gl = ga + [go[j] for j in best] + self.glyphs(b, key)
                    x = xo + sum(w for _, w in go[:best[0]]) - sum(w for _, w in ga)
            if x is None:
                gl = self.glyphs(t.replace('@', '   '), key)
                x = round(axis - sum(w for _, w in gl) / 2) if centred else left
            x = max(-32768, min(32767, x))
            if k < len(cmds):
                c = dict(cmds[k], x=x, y=y, glyphs=gl)
                c['flags'] = cmds[k]['flags'] | 3
            else:
                c = {'flags': 3, 'x': x, 'y': y, 'glyphs': gl}
                if 'color' in cmds[-1]:
                    c['color'], c['flags'] = cmds[-1]['color'], 7
            new.append(c)
        self.f.labels[i] = new
        return True


def read_table(path):
    """the Android port's label table (rotulos_gow1.tsv): record <TAB> index <TAB> text -> {record: {index: text}}"""
    out = {}
    for line in open(path, encoding='utf-8'):
        f = line.rstrip('\r\n').split('\t')
        if len(f) >= 3 and not f[0].startswith('#') and f[1].isdigit():
            out.setdefault(f[0], {})[int(f[1])] = f[2]
    return out


if __name__ == '__main__':
    fl = FLP(open(sys.argv[1], 'rb').read())
    for i in range(len(fl.labels)):
        print(i, repr(fl.text(i)))
