#!/usr/bin/env python3
"""A translated copy of a game's .psarc: the PS TV's texts (wad/_VitaTV/r_perma.wad_psp2, the MSGS_TXT record of
GoW II, msgs_en.txt of GoW I) replaced by a translation in the game's message format ('*N*' then the message's lines,
UTF-8), as the Android port's translations (games/gow/traducoes/<code>/fontes/<game>.txt there) are written.

    make_translation.py <gow1|gow2> <original .psarc> <translation .txt> <out .psarc> [labels .tsv ...]
    make_translation.py system <original System.psarc> <out System.psarc>
    make_translation.py es <gow1|gow2> <original .psarc> <out .psarc>

system: the collection's health warning (Screen_Bootup3D_US.tga, the screen before the studio's logo) in Brazilian
Portuguese, drawn here in the original's size and style (Liberation Sans Bold, or DejaVu Sans Bold).

es: the games' own Spanish (the USA edition has it: wad/_VitaTV/r_perms, r_shells of GoW I, r_plocs of GoW II), which
they load by themselves when Spanish is chosen on the port's language screen. The DualShock's button names written out
become the Xbox pad's; GoW I's texts become UTF-8 (they are Latin-1, and the game lost letters); the messages Sony left
out are added (tools/mensagens_<game>_es.txt), and GoW I's menu labels of tools/rotulos_gow1_es.tsv. The copies go in
es/exec/ beside the XEX; without them the originals serve.

The port reads the copies from pt-BR/ beside the XEX when that language is chosen (runtime/vita/hle_io.c):
pt-BR/System.psarc, pt-BR/exec/gow1_psp2_SCEA.psarc, pt-BR/exec/gow2_psp2_SCEA.psarc.

GoW I's menus are not in its messages but in fixed labels of its FLP menus (FLP_Shell, the main menu, in
wad/_VitaTV/r_shella; FLP_HUD, the pause menu, in r_perma): the Android port's table of them (rotulos_gow1.tsv there:
record, label index, text) is applied by tools/flp_labels.py when given; more tables after it add to it or replace its
entries (tools/rotulos_gow1_extra.tsv: the labels it leaves in English, such as the combo counter's "Hits", and the
DualShock's L1 / R1 / L3 / R3 written as the Xbox pad's LB / RB / LS / RS).

The port shows the PS TV's texts (runtime/vita/hle_sys.c, gow_hle_pstv). The copy is the original with the new WAD
added at its end: the table of block sizes grows by the WAD's blocks, every offset moves by as much, and the WAD's
entry points at the new blocks; nothing else changes. Your own game's data: the output never goes in the repository.

Letters the game's HUD font has no glyph for are written as the nearest it has: its accented capitals are the Vita's
button icons there (written as the accented small capitals), and it has no ã / õ (written as ä / ö, which the pt-BR
font of tools/make_font_ptbr.py draws with a tilde).
"""
import re
import struct
import sys
import unicodedata
import zlib

TEXT_WAD = 'wad/_VitaTV/r_perma.wad_psp2'
TEXT_REC = {'gow1': 'msgs_en.txt', 'gow2': 'MSGS_TXT'}
ES_TEXT = {'gow1': ('wad/_VitaTV/r_perms.wad_psp2', 'msgsS.txt'), 'gow2': ('wad/_VitaTV/r_plocs.wad_psp2', 'MSGS_TXT')}
ES_LABEL_WAD = {'FLP_ShellS': 'wad/_VitaTV/r_shells.wad_psp2', 'FLP_HUDS': 'wad/_VitaTV/r_perms.wad_psp2'}
LABEL_WAD = {'FLP_Shell': 'wad/_VitaTV/r_shella.wad_psp2', 'FLP_HUD': TEXT_WAD}
NOBODY = {'gow1': (24,), 'gow2': (0, 2, 3, 24)}  # record tags with no body (their size field is a value)

FONT_OK = set(chr(c) for c in range(0x20, 0x7f)) | set('¡©®°¿ÌÍÎÏÛÜßàáâäçèéêëìíîïñòóôöùúûü')
# the HUD font's lower case is small capitals, and its accented capitals are the controller's buttons: an accented
# capital is written as its small capital (VOCÊ as VOCê), ã and õ as ä and ö (tools/make_font_ptbr.py draws those
# two with a tilde in the font the port loads for pt-BR)
FONT_FIX = {'À': 'à', 'Á': 'á', 'Â': 'â', 'Ä': 'ä', 'Ã': 'ä', 'Ç': 'ç', 'È': 'è', 'É': 'é', 'Ê': 'ê', 'Ë': 'ë',
            'Ñ': 'ñ', 'Ò': 'ò', 'Ó': 'ó', 'Ô': 'ô', 'Ö': 'ö', 'Õ': 'ö', 'Ù': 'ù', 'Ú': 'ú', 'ã': 'ä', 'õ': 'ö',
            'œ': 'oe', 'Œ': 'OE', 'æ': 'ae', 'Æ': 'AE', '«': '"', '»': '"', '“': '"', '”': '"',
            '„': '"', '‘': "'", '’': "'", '‚': "'", '…': '...', '–': '-',
            '—': '-', '\u00a0': ' ', '\u2009': ' ', '\ufeff': ''}


# the DualShock's names written out in the messages, as the Xbox 360 pad's (the icons, [L1Button] and the like, are the
# font's: the port's font draws the Xbox buttons there)
XBOX_LINES = {'L1': 'LB', 'R1': 'RB', 'L2': 'LT', 'R2': 'RT', 'L3': 'LS', 'R3': 'RS'}
XBOX_WORDS = [(re.compile(r'\b(bot[ãä]o) Select\b', re.I), r'\1 Back'), (re.compile(r'\bbotões L3 e R3\b'), 'botões LS e RS'),
              (re.compile(r'\b(bot[oó]n) SELECT\b'), r'\1 BACK'),
              (re.compile(r'\bbotón L3 y botón R3\b'), 'botón LS y botón RS')]


def override_messages(text, extra):
    """the messages of extra (the game's own format: a line "*N*", then the message's lines) in place of the
    translation's: where its lines overflow the game's boxes"""
    head = re.compile(r'^\*(\d+)\*\r?$', re.M)
    blocks, marks = {}, list(head.finditer(extra))
    for m, nxt in zip(marks, marks[1:] + [None]):
        body = extra[m.end():nxt.start() if nxt else len(extra)]
        blocks[m.group(1)] = '\n'.join(l for l in body.replace('\r', '').strip('\n').split('\n') if not l.startswith('#'))
    n = 0
    out, marks = [], list(head.finditer(text))
    pos = 0
    for m, nxt in zip(marks, marks[1:] + [None]):
        if m.group(1) in blocks:
            end = nxt.start() if nxt else len(text)
            out.append(text[pos:m.end()] + '\n' + blocks[m.group(1)] + '\n')
            pos = end
            n += 1
    out.append(text[pos:])
    return ''.join(out), n


def add_messages(text, extra):
    """the messages of extra that text lacks, each in its number's place"""
    head = re.compile(r'^\*(\d+)\*[HT]?\r?$', re.M)
    marks, n = list(head.finditer(extra)), 0
    for m, nxt in zip(marks, marks[1:] + [None]):
        there = [(int(h.group(1)), h.start()) for h in head.finditer(text)]
        num = int(m.group(1))
        if num in (k for k, _ in there):
            continue
        at = next((o for k, o in there if k > num), len(text))
        text = text[:at] + extra[m.start():nxt.start() if nxt else len(extra)].rstrip('\r\n') + '\n' + text[at:]
        n += 1
    return text, n


# GoW I's move list (messages 700 to 799): a move's third line is a code ("L1" Poseidon's Rage level 1, "R1" Army of
# Hades level 1, "L2" ...) the upgrade screen picks the moves by; written as the Xbox names, those moves were lost there
MOVE_CODES = range(700, 800)


# labels of the handheld Vita's menus with no PS TV twin (by their English text, '|' between lines, '@' an icon's room)
HANDHELD_LABELS = {
    'tap       to activate.': 'aperte@para ativar.',
    'Save data contains unlocked  | Treasures but no Saved Games.': 'Os dados têm Tesouros desbloqueados, | mas nenhum jogo salvo.',
    'At least 454KB free space | is required for  | God of War Data.': 'São necessários pelo menos 454KB | livres para os dados | de God of War.',
    'Select Load file.': 'Selecione o arquivo para carregar.',
    'Blade of Artemis': 'Lâmina de Ártemis',
}


def xbox_words(text):
    out, n, msg = [], 0, None
    for line in text.split('\n'):
        bare = line.rstrip('\r')
        m = re.match(r'^\*(\d+)\*$', bare)
        if m:
            msg = int(m.group(1))
        if bare.strip() in XBOX_LINES and msg not in MOVE_CODES:
            line = line.replace(bare.strip(), XBOX_LINES[bare.strip()])
            n += 1
        for rx, to in XBOX_WORDS:
            line, k = rx.subn(to, line)
            n += k
        out.append(line)
    return '\n'.join(out), n


# GoW II's difficulty list draws each message's two lines in two columns at fixed places: "Espartano", wider than
# "Spartan" and larger when chosen, ran over "(Normal)". The second column of the four moves right by these spaces.
PAD_SECOND_LINE = {'gow2': ((5052, 5053, 5054, 5055), '    ')}


def pad_second_line(text, game):
    ids, pad = PAD_SECOND_LINE.get(game, ((), ''))
    out, n, cur, line_no = [], 0, None, 0
    for line in text.split('\n'):
        m = re.match(r'\*(\d+)\*\r?$', line)
        if m:
            cur, line_no = int(m.group(1)), 0
        else:
            line_no += 1
            if cur in ids and line_no == 2 and line.strip():
                line, n = pad + line.lstrip(' '), n + 1
        out.append(line)
    return '\n'.join(out), n


def font_fix(text):
    out, changed, missing = [], 0, set()
    for ch in text:
        if ch in '\r\n\t' or ch in FONT_OK:
            out.append(ch)
            continue
        to = FONT_FIX.get(ch)
        if to is None:
            base = ''.join(c for c in unicodedata.normalize('NFKD', ch) if not unicodedata.combining(c))
            to = base if base and all(c in FONT_OK for c in base) else ''
            missing.add(ch)
        out.append(to)
        changed += 1
    return ''.join(out), changed, missing


def _plain(word):
    """a word without its accents, lower case (ä is ã: the translations write it so)"""
    return ''.join(c for c in unicodedata.normalize('NFKD', word.lower()) if not unicodedata.combining(c))


def restore_caps(text, *others):
    """accents back on words in capitals that lost them (the GoW II translation's VOCE MORREU): a word with capitals and
    no accent gets the accents of the one accented spelling the texts have of it (você), its accented letters in lower
    case (the font's accented capitals are buttons: make_translation writes VOCÊ as VOCê anyway). A word the texts
    also spell without accents (e / é) is left as it is."""
    words = re.findall(r"[^\W\d_]+", '\n'.join((text,) + others))
    spellings = {}
    for w in words:
        if w.lower() == w:
            spellings.setdefault(_plain(w), set()).add(w.replace('ä', 'ã').replace('ö', 'õ'))
    fixed = [0]

    def one(m):
        w = m.group(0)
        if w.lower() == w or _plain(w) != w.lower():
            return w
        forms = spellings.get(_plain(w), set())
        if len(forms) != 1:
            return w
        form = forms.pop()
        forms.add(form)
        if form == w.lower() or len(form) != len(w):
            return w
        fixed[0] += 1
        return ''.join(f if f != c.lower() else c for c, f in zip(w, form))
    out = re.sub(r"[^\W\d_]+", one, text)
    return out, fixed[0]


def msgs_need(body):
    """(messages, lines) the game counts reading the text: '*N*' (or '*N*H' / '*N*T') opens a message"""
    count = lines = 0
    pending = False
    for t in re.split(rb'[\r\n]+', body.split(b'\0')[0]):
        if not t or t.startswith(b'//'):
            continue
        if t.startswith(b'*') and (t.endswith(b'*') or (len(t) > 2 and t[-2:-1] == b'*' and t[-1:] in b'HT')):
            pending = True
            continue
        if pending:
            count, pending = count + 1, False
        lines += 1
    return count, lines


# ---- PSARC
def psarc_read(path):
    f = open(path, 'rb')
    head = f.read(32)
    magic, ver, comp, toc_len, ent_size, n, block, flags = struct.unpack('>4sI4sIIIII', head)
    assert magic == b'PSAR' and comp == b'zlib', (magic, comp)
    toc = f.read(toc_len - 32)
    w = 2 if block <= 0x10000 else 3 if block <= 0x1000000 else 4
    ents = []
    for i in range(n):
        e = toc[i * ent_size:(i + 1) * ent_size]
        ents.append([e[:16], struct.unpack('>I', e[16:20])[0], int.from_bytes(e[20:25], 'big'),
                     int.from_bytes(e[25:30], 'big'), e[30:]])
    tab = toc[n * ent_size:]
    zs = [int.from_bytes(tab[k:k + w], 'big') for k in range(0, len(tab) - w + 1, w)]
    return f, dict(head=head, ver=ver, toc_len=toc_len, ent_size=ent_size, block=block, flags=flags, w=w, ents=ents,
                   zs=zs)


def psarc_file(f, p, i):
    _, idx, size, off, _ = p['ents'][i]
    out = bytearray()
    f.seek(off)
    while len(out) < size:
        z = p['zs'][idx]
        want = min(p['block'], size - len(out))
        raw = f.read(z if z else p['block'])
        if z and z != want:
            raw = zlib.decompress(raw)
        out += raw[:want]
        idx += 1
    return bytes(out)


def psarc_write(f, p, path, new):
    """the original with each entry of `new` {entry: data} pointing at its data, added at the end"""
    block, w = p['block'], p['w']
    blocks, where = [], {}
    f.seek(0, 2)
    end = f.tell()
    for target, data in sorted(new.items()):
        where[target] = (len(p['zs']) + len(blocks), len(data), end + sum(len(b) for _, b in blocks))
        for o in range(0, len(data), block):
            raw = data[o:o + block]
            z = zlib.compress(raw, 9)
            if len(z) < len(raw):
                blocks.append((len(z), z))
            else:
                blocks.append((0 if len(raw) == block else len(raw), raw))
    zs = p['zs'] + [z for z, _ in blocks]
    n, es = len(p['ents']), p['ent_size']
    toc_len = 32 + n * es + len(zs) * w
    delta = toc_len - p['toc_len']
    out = open(path, 'wb')
    head = bytearray(p['head'])
    struct.pack_into('>I', head, 12, toc_len)
    out.write(head)
    for i, (md5, idx, size, off, rest) in enumerate(p['ents']):
        if i in where:
            idx, size, off = where[i]
        out.write(md5 + struct.pack('>I', idx) + size.to_bytes(5, 'big') + (off + delta).to_bytes(5, 'big') + rest)
    out.write(b''.join(z.to_bytes(w, 'big') for z in zs))
    f.seek(p['toc_len'])
    while True:
        chunk = f.read(16 << 20)
        if not chunk:
            break
        out.write(chunk)
    for _, b in blocks:
        out.write(b)
    out.close()


# ---- WAD records: 32-byte heads (tag u16, flags u16, size u32, name 24), bodies padded to 16
def wad_records(d, game):
    o, out = 0, []
    while o + 32 <= len(d):
        tag, flags, size = struct.unpack_from('<HHI', d, o)
        nobody = tag in NOBODY[game]
        body = d[o + 32:o + 32 + (0 if nobody else size)]
        out.append({'head': bytearray(d[o:o + 32]), 'tag': tag, 'name': d[o + 8:o + 32].split(b'\0')[0].decode('latin1'),
                    'body': body, 'nobody': nobody})
        o = (o + 32 + (0 if nobody else size) + 15) & ~15
    return out


def wad_write(recs):
    w = bytearray()
    for r in recs:
        head = bytearray(r['head'])
        if not r['nobody']:
            struct.pack_into('<I', head, 4, len(r['body']))
        w += head
        if not r['nobody']:
            w += r['body']
            w += bytes((-len(w)) % 16)
    return bytes(w)


WARNING_TGA = '/System/Screen_Bootup3D_US.tga'
WARNING_TITLE = 'AVISO:'
WARNING_LINES = ('SE VOCÊ TEM HISTÓRICO DE EPILEPSIA OU',
                 'CONVULSÕES, CONSULTE UM MÉDICO ANTES',
                 'DE JOGAR. CERTOS PADRÕES DE LUZ PODEM',
                 'PROVOCAR CONVULSÕES MESMO EM QUEM',
                 'NUNCA AS TEVE. JOGUE EM UM AMBIENTE',
                 'BEM ILUMINADO E FAÇA PAUSAS.')


def warning_tga(orig):
    """the warning screen in pt-BR, a TGA as the original's (its 18-byte head and its footer kept)"""
    import os
    from PIL import Image, ImageDraw, ImageFont
    w, h = struct.unpack_from('<HH', orig, 12)
    bpp, desc = orig[16], orig[17]
    assert orig[2] == 2 and bpp == 24 and orig[0] == 0, 'an uncompressed 24-bit TGA expected'

    def font(size):
        for f in ('/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf',
                  '/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf'):
            if os.path.exists(f):
                return ImageFont.truetype(f, size)
        sys.exit('no Liberation Sans Bold or DejaVu Sans Bold font')
    s = 4  # drawn at 4x, then reduced: smooth edges
    img = Image.new('L', (w * s, h * s), 0)
    d = ImageDraw.Draw(img)
    t = font(round(h * 0.118 * s))
    tw = d.textlength(WARNING_TITLE, font=t)
    d.text(((w * s - tw) / 2, h * 0.2 * s), WARNING_TITLE, font=t, fill=255)
    b = font(round(h * 0.041 * s))
    for i, line in enumerate(WARNING_LINES):
        lw = d.textlength(line, font=b)
        d.text(((w * s - lw) / 2, (h * 0.355 + i * 0.0667 * h) * s), line, font=b, fill=255)
    img = img.resize((w, h), Image.LANCZOS)
    px = img.tobytes()
    rows = [px[y * w:(y + 1) * w] for y in range(h)]
    if not desc & 0x20:
        rows.reverse()  # stored from the bottom
    body = b''.join(bytes(v for v in row for _ in range(3)) for row in rows)
    return orig[:18] + body + orig[18 + w * h * 3:]


def system(src, dst):
    f, p = psarc_read(src)
    names = psarc_file(f, p, 0).decode('latin1').split('\n')
    i = names.index(WARNING_TGA) + 1
    new = {i: warning_tga(psarc_file(f, p, i))}
    psarc_write(f, p, dst, new)
    g, q = psarc_read(dst)
    assert psarc_file(g, q, i) == new[i]
    print('%s written (%s in pt-BR, entry %d)' % (dst, WARNING_TGA, i))


def short_back(text):
    """GoW II's difficulty screen has room for the English "[TriangleButton] = Back" and broke Sony's own Spanish one
    after its third letter ("Atr" / "ás"): without the "=" it fits"""
    return text.replace('[TriangleButton] = Atrás', '[TriangleButton] Atrás')


def set_messages(by, rec, body, game):
    """the record rec of the WAD (its records by name) with the text body, and GoW II's table sizes for it"""
    by[rec]['body'] = body
    count, lines = msgs_need(body)
    if 'MSGS_COUNT' in by:  # GoW II sizes its tables by these two (their size field is the value)
        for name, v in (('MSGS_COUNT', count), ('MSGS_LINES', lines)):
            r = by[name]
            old = struct.unpack_from('<I', r['head'], 4)[0]
            struct.pack_into('<I', r['head'], 4, max(old, v))
    print('%s: %d messages, %d lines; %s %d bytes' % (game, count, lines, rec, len(body)))


def write_checked(f, p, dst, wads):
    """the psarc with the WADs changed (entry -> records), read back: they as written, another entry as before"""
    new = {i: wad_write(recs) for i, recs in wads.items()}
    psarc_write(f, p, dst, new)
    g, q = psarc_read(dst)
    for i, data in new.items():
        assert psarc_file(g, q, i) == data
    other = next(i for i in range(1, len(p['ents'])) if i not in new)
    assert psarc_file(g, q, other) == psarc_file(f, p, other)
    print('%s written (entries %s)' % (dst, ', '.join(str(i) for i in sorted(new))))


def spanish(game, src, dst):
    import os
    import flp_labels
    here = os.path.dirname(os.path.abspath(__file__))
    f, p = psarc_read(src)
    names = psarc_file(f, p, 0).decode('latin1').split('\n')
    wads = {}

    def wad(name):
        if name not in names:
            sys.exit('%s: no %s: not the edition with Spanish (USA, En/Fr/Es)' % (src, name))
        i = names.index(name) + 1
        if i not in wads:
            wads[i] = wad_records(psarc_file(f, p, i), game)
        return {r['name']: r for r in wads[i]}
    name, rec = ES_TEXT[game]
    by = wad(name)
    raw = by[rec]['body'].split(b'\0')[0]
    try:
        text, code = raw.decode('utf-8'), 'utf-8'
    except UnicodeDecodeError:
        # GoW I's: the game reads its messages as UTF-8 and swallowed the letters after an accent ("Espadas mcas"
        # for "mágicas", "Mant" for "Mantén"): written as UTF-8
        text, code = raw.decode('latin1'), 'latin1'
    extra = open(os.path.join(here, 'mensagens_%s_es.txt' % game), encoding='utf-8').read()
    text, added = add_messages(text.replace('\r\n', '\n'), extra)
    text, renamed = xbox_words(text)
    text, padded = pad_second_line(text, game)
    if game == 'gow2':
        text = short_back(text)
    text, changed, _ = font_fix(text)
    print('%s: %d messages added, %d button names written as the Xbox pad\'s, %d lines moved right, %d letters as the '
          'font has them (from %s)' % (game, added, renamed, padded, changed, code))
    set_messages(by, rec, text.replace('\n', '\r\n').encode('utf-8') + b'\0\0', game)
    if game == 'gow1':
        for label_rec, labels in sorted(flp_labels.read_table(os.path.join(here, 'rotulos_gow1_es.tsv')).items()):
            r = wad(ES_LABEL_WAD[label_rec])[label_rec]
            fl = flp_labels.FLP(r['body'])
            assert fl.write() == r['body'], label_rec + ': not read back as it was'
            tr = flp_labels.Translator(fl, lambda ch: font_fix(ch)[0])
            done = sum(tr.apply(i, t) for i, t in sorted(labels.items()))
            r['body'] = fl.write()
            print('%s: %d of %d labels written' % (label_rec, done, len(labels)))
    write_checked(f, p, dst, wads)


def main():
    if len(sys.argv) == 4 and sys.argv[1] == 'system':
        return system(sys.argv[2], sys.argv[3])
    if len(sys.argv) == 5 and sys.argv[1] == 'es' and sys.argv[2] in ES_TEXT:
        return spanish(*sys.argv[2:])
    if len(sys.argv) < 5:
        sys.exit(__doc__)
    game, src, txt, dst = sys.argv[1:5]
    tables = [t for t in sys.argv[5:] if not t.endswith('.txt')]
    overrides = [t for t in sys.argv[5:] if t.endswith('.txt')]
    f, p = psarc_read(src)
    names = psarc_file(f, p, 0).decode('latin1').split('\n')
    wads = {}  # entry -> its records, for the WADs changed

    def wad(name):
        i = names.index(name) + 1
        if i not in wads:
            wads[i] = wad_records(psarc_file(f, p, i), game)
        return {r['name']: r for r in wads[i]}

    by = wad(TEXT_WAD)
    text = open(txt, 'rb').read().decode('utf-8').lstrip('\ufeff')
    import os
    others = [open(os.path.join(os.path.dirname(txt), g + '.txt'), 'rb').read().decode('utf-8')
              for g in ('gow1', 'gow2') if g != game and os.path.exists(os.path.join(os.path.dirname(txt), g + '.txt'))]
    for o in overrides:
        text, n = override_messages(text, open(o, 'rb').read().decode('utf-8').lstrip('\ufeff'))
        print('%s: %d messages replaced (%s)' % (game, n, os.path.basename(o)))
    text, restored = restore_caps(text, *others)
    print('%s: %d words in capitals given their accents back' % (game, restored))
    text, renamed = xbox_words(text)
    text, padded = pad_second_line(text, game)
    if padded:
        print('%s: %d second lines moved right (difficulty list)' % (game, padded))
    print('%s: %d PlayStation button names written as the Xbox pad\'s' % (game, renamed))
    fixed, changed, missing = font_fix(text)
    print('%s: %d letters written as others the font has%s' % (game, changed,
          (' (no glyph: %s)' % ' '.join(sorted(missing))) if missing else ''))
    body = re.sub(rb'\r?\n', b'\r\n', fixed.encode('utf-8').rstrip(b'\0'))
    if not body.endswith(b'\r\n'):
        body += b'\r\n'
    body += b'\0\0'
    set_messages(by, TEXT_REC[game], body, game)
    if tables:
        import flp_labels
        assert game == 'gow1', "the label table is GoW I's"
        merged = {}
        for t in tables:
            for rec, labels in flp_labels.read_table(t).items():
                merged.setdefault(rec, {}).update(labels)
        for rec, labels in sorted(merged.items()):
            r = wad(LABEL_WAD[rec])[rec]
            fl = flp_labels.FLP(r['body'])
            assert fl.write() == r['body'], rec + ': not read back as it was'
            english = {i: fl.text(i) for i in range(len(fl.labels))}
            tr = flp_labels.Translator(fl, lambda ch: font_fix(ch)[0])
            done = sum(tr.apply(i, font_fix(t)[0]) for i, t in sorted(labels.items()))
            r['body'] = fl.write()
            print('%s: %d of %d labels translated' % (rec, done, len(labels)))
            # the handheld Vita's copy of the same menu (wad/ without _VitaTV: the upgrade screen came up in English
            # from it, the user: "texts in English when the weapons are upgraded"), by the English text of each label;
            # not the short ones ("L1", the header's balls, moved when changed)
            by_text = {}
            for i, t in labels.items():
                e = english.get(i, '')
                if len(e.strip()) > 3:
                    by_text.setdefault(e, t)
            by_text.update(HANDHELD_LABELS)
            name2 = LABEL_WAD[rec].replace('_VitaTV/', '')
            if name2 in names:
                r2 = wad(name2).get(rec)
                if r2:
                    fl2 = flp_labels.FLP(r2['body'])
                    assert fl2.write() == r2['body'], rec + ' (handheld): not read back as it was'
                    tr2 = flp_labels.Translator(fl2, lambda ch: font_fix(ch)[0])
                    done2 = sum(tr2.apply(j, font_fix(by_text[fl2.text(j)])[0]) for j in range(len(fl2.labels))
                                if fl2.text(j) in by_text)
                    r2['body'] = fl2.write()
                    print('%s (%s): %d labels translated by their English text' % (rec, name2, done2))
    write_checked(f, p, dst, wads)


if __name__ == '__main__':
    main()
