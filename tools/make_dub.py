#!/usr/bin/env python3
"""The pt-BR fan dub (PS2 discs) into the Vita psarcs.

    make_dub.py list <iso>                                  the disc's files (TOC)
    make_dub.py build <gow1|gow2> <iso> <in.psarc> <out.psarc>
    make_dub.py movies <gow1|gow2> <iso> <exec/_movies/PSP2/gowN> <pt-BR/movies_dub/gowN>

Every spoken line on the Vita is wad/_sound/dvd_streams/PSP2[/<Language>]/<name>.at9, the English one in PSP2/ and
named as the PS2 disc's <NAME>.VAG (mono) or <NAME>.VPK (stereo). A line the Vita has in Spanish/ too is speech
(music and effects have no language copies): its English entry gets the dub's sound. There's no ATRAC9 encoder: the
sound goes in an .at9 of the same shape whose superframes hold IMA ADPCM (runtime/vita/hle_ngs.c dub_superframe),
resampled to 48 kHz as the Vita's. The disc is read as it is (both layers of the DVD9); nothing is kept from it but the
output psarc, which is the user's own and never goes in the repository or the releases.
"""
import struct
import sys
import zlib

import numpy as np

sys.path.insert(0, __file__.rsplit('/', 1)[0])
from make_translation import psarc_read, psarc_file, psarc_write  # noqa: E402

SECTOR = 2048
SPEECH = __import__('re').compile(r'^(\d|jg\d)|^[a-z]{1,2}\d+[a-z]*(hl|mi|ss|na|wi|mp|cmb)\d')


# ---- the PS2 disc: ISO9660 on each layer, GODOFWAR.TOC (24-byte records: name 12, part, size, sector), PART1/2.PAK
def iso_root(f, pvd_sector, base):
    f.seek(pvd_sector * SECTOR)
    pvd = f.read(SECTOR)
    assert pvd[1:6] == b'CD001', 'not an ISO9660 volume'
    rec = pvd[156:190]
    lba, size = struct.unpack_from('<I', rec, 2)[0], struct.unpack_from('<I', rec, 10)[0]
    f.seek((base + lba) * SECTOR)
    d = f.read(size)
    out, o = {}, 0
    while o < len(d):
        n = d[o]
        if n == 0:
            o = (o // SECTOR + 1) * SECTOR
            continue
        lba_, size_ = struct.unpack_from('<I', d, o + 2)[0], struct.unpack_from('<I', d, o + 10)[0]
        out[d[o + 33:o + 33 + d[o + 32]].decode('latin1').split(';')[0]] = (base + lba_, size_)
        o += n
    return out, struct.unpack_from('<I', pvd, 80)[0]


class Disc:
    def __init__(self, path):
        self.f = open(path, 'rb')
        root, blocks = iso_root(self.f, 16, 0)
        self.part = {0: root['PART1.PAK'][0]}
        # the second layer starts where the first volume ends, its own volume descriptor 16 sectors in
        self.f.seek(0, 2)
        if self.f.tell() // SECTOR > blocks + 16:
            layer = blocks - 16
            for pvd in (blocks, blocks + 16):
                self.f.seek(pvd * SECTOR)
                if self.f.read(6)[1:6] == b'CD001':
                    layer = pvd - 16
                    break
            r2, _ = iso_root(self.f, layer + 16, layer)
            if 'PART2.PAK' in r2:
                self.part[1] = r2['PART2.PAK'][0]
        lba, size = root['GODOFWAR.TOC']
        self.f.seek(lba * SECTOR)
        toc = self.f.read(size)
        self.files = {}
        n = struct.unpack_from('<I', toc, 0)[0]
        if 4 + n * 36 <= len(toc) and 32 <= toc[4] < 127:
            # GoW II: a count, 36-byte records (name 24, size, copies, first index), then the copies' sectors: on
            # PART1, or PART2's plus 10000000
            tab = struct.unpack_from('<%dI' % ((len(toc) - 4 - n * 36) // 4), toc, 4 + n * 36)
            for k in range(n):
                o = 4 + k * 36
                name = toc[o:o + 24].split(b'\0')[0].decode('latin1').upper()
                size, copies, first = struct.unpack_from('<III', toc, o + 24)
                for c in range(copies):
                    sec = tab[first + c]
                    part, sec = (1, sec - 10000000) if sec >= 10000000 else (0, sec)
                    if part in self.part:
                        self.files.setdefault(name, (part, size, sec))
                        break
            return
        for o in range(0, len(toc) - 23, 24):
            name = toc[o:o + 12].split(b'\0')[0].decode('latin1')
            part, size, sector = struct.unpack_from('<III', toc, o + 12)
            if name and part in self.part:
                self.files.setdefault(name.upper(), (part, size, sector))

    def read(self, name):
        part, size, sector = self.files[name]
        self.f.seek((self.part[part] + sector) * SECTOR)
        return self.f.read(size)


# ---- PS-ADPCM
COEF = [(0, 0), (60, 0), (115, -52), (98, -55), (122, -60)]


def adpcm_decode(data, stream=False):
    """16-byte blocks -> int16 samples; a line stops at its end flag, a movie's stream doesn't"""
    n = len(data) // 16
    out = np.zeros(n * 28, np.int32)
    h1 = h2 = 0
    k = 0
    for b in range(n):
        blk = data[b * 16:b * 16 + 16]
        shift, filt, flags = blk[0] & 15, min(blk[0] >> 4, 4), blk[1]
        if flags == 7 and not stream:
            break
        c1, c2 = COEF[filt]
        for i in range(14):
            byte = blk[2 + i]
            for nib in (byte & 15, byte >> 4):
                s = (nib - 16 if nib >= 8 else nib) << 12
                s = (s >> shift) + ((h1 * c1 + h2 * c2 + 32) >> 6)
                s = -32768 if s < -32768 else 32767 if s > 32767 else s
                out[k] = s
                k += 1
                h2, h1 = h1, s
        if flags & 1 and b > 0 and not stream:  # end of a one-shot
            break
    return out[:k]


def vag(data):
    assert data[:4] == b'VAGp'
    size, rate = struct.unpack_from('>II', data, 12)
    pcm = adpcm_decode(data[48:48 + size])
    return pcm[None, :], rate


def vpk(data):
    """' KPV': u32 size (of one channel), u32 data offset, u32 interleave, u32 rate, u32 channels"""
    assert data[:4] == b' KPV'
    size, start, inter, rate, ch = struct.unpack_from('<IIIII', data, 4)
    body = data[start:start + size * ch]
    chans = []
    for c in range(ch):
        parts = [body[o + c * inter:o + (c + 1) * inter] for o in range(0, len(body), inter * ch)]
        chans.append(adpcm_decode(b''.join(parts)))
    n = min(len(x) for x in chans)
    return np.stack([x[:n] for x in chans]), rate


def resample(pcm, rate, to=48000):
    if rate == to:
        return pcm
    n = int(round(pcm.shape[1] * to / rate))
    x = np.arange(n) * (rate / to)
    return np.stack([np.interp(x, np.arange(pcm.shape[1]), c) for c in pcm])


# ---- IMA ADPCM superframes in an .at9 shell
STEPS = [7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97,
         107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
         876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428,
         4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350,
         22385, 24623, 27086, 29794, 32767]
INDEX = [-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8]


def ima_channel(x):
    """int array (a multiple of 1024) -> per 1024 samples: header (pred, index) + 512 code bytes"""
    pred, idx = 0, 0
    blocks = []
    for o in range(0, len(x), 1024):
        head = struct.pack('<hBB', pred, idx, 0)
        codes = bytearray(512)
        for i in range(1024):
            step = STEPS[idx]
            diff = int(x[o + i]) - pred
            code = 0
            if diff < 0:
                code, diff = 8, -diff
            d = step >> 3
            if diff >= step:
                code |= 4; diff -= step; d += step
            if diff >= step >> 1:
                code |= 2; diff -= step >> 1; d += step >> 1
            if diff >= step >> 2:
                code |= 1; d += step >> 2
            pred = pred - d if code & 8 else pred + d
            pred = -32768 if pred < -32768 else 32767 if pred > 32767 else pred
            idx = min(max(idx + INDEX[code], 0), 88)
            codes[i >> 1] |= code << ((i & 1) * 4)
        blocks.append(head + bytes(codes))
    return blocks


def at9_shell(pcm):
    ch, n = pcm.shape
    pcm = np.clip(np.round(pcm), -32768, 32767).astype(np.int32)
    pad = (-n) % 1024
    pcm = np.pad(pcm, ((0, 0), (0, pad)))
    per = [ima_channel(c) for c in pcm]
    sf = 4 + 516 * ch
    frame = sf // 4 + (1 if sf % 4 else 0)
    sf = frame * 4
    data = b''.join((b'GDB1' + b''.join(per[c][k] for c in range(ch))).ljust(sf, b'\0') for k in range(len(per[0])))
    # config: 0xFE, rate index 7 (48 kHz), channels (0 mono, 2 stereo), frame bytes - 1, 4 frames a superframe
    # (rate 4 bits, channels 3, a zero, frame bytes - 1 11 bits, superframe index 2, 3 unused: the English FE 70 02 F0)
    bits = 7 << 20 | (0 if ch == 1 else 2) << 17 | (frame - 1) << 5 | 2 << 3
    cfg = bytes([0xFE, bits >> 16 & 255, bits >> 8 & 255, bits & 255])
    guid = bytes.fromhex('d242e147ba368d4d88fc61654f8c836c')
    fmt = struct.pack('<HHIIHHHHI', 0xFFFE, ch, 48000, 48000 * sf // 1024, sf, 0, 0x22, 1024,
                      4 if ch == 1 else 3) + guid + struct.pack('<I', 1) + cfg + b'\0' * 4
    fact = struct.pack('<III', n, 0, 0)
    body = b'WAVE' + b'fmt ' + struct.pack('<I', len(fmt)) + fmt + b'fact' + struct.pack('<I', 12) + fact + \
        b'data' + struct.pack('<I', len(data)) + data
    return b'RIFF' + struct.pack('<I', len(body)) + body


_disc = None


# ---- loudness: each dubbed line as loud as the Vita's line it replaces, each movie as its Vita one (the user, 25
# December: "adjust the volume, some are quiet, leave it balanced")
def level_db(pcm):
    """the speech's level: the power of the 20 ms blocks within 30 dB of the loudest (the pauses not counted), in dB"""
    x = np.asarray(pcm, np.float64)
    x = x.mean(axis=0) if x.ndim == 2 else x
    n = len(x) // 960
    if n < 1:
        return None
    p = (x[:n * 960].reshape(n, 960) ** 2).mean(axis=1) + 1e-9
    db = 10 * np.log10(p)
    keep = db > max(db.max() - 30.0, 10 * np.log10(32768.0 ** 2) - 70.0)
    return float(10 * np.log10(p[keep].mean())) if keep.any() else None


def at9_pcm(data):
    """a Vita .at9 decoded by at9dec (AT9DEC its path): channels x samples at 48 kHz; None without it"""
    import os
    import subprocess
    import tempfile
    tool = os.environ.get('AT9DEC')
    if not tool or data[:4] != b'RIFF':
        return None
    with tempfile.NamedTemporaryFile(suffix='.at9') as t:
        t.write(data)
        t.flush()
        r = subprocess.run([tool, t.name], capture_output=True)
    if r.returncode or not r.stdout:
        return None
    ch = int(r.stderr.split()[0]) if r.stderr.split() else 1
    return np.frombuffer(r.stdout[:len(r.stdout) // (2 * ch) * 2 * ch], '<i2').reshape(-1, ch).T.astype(np.float64)


def at9_level(data):
    """the level of a Vita .at9; None without at9dec"""
    pcm = at9_pcm(data)
    return level_db(pcm) if pcm is not None else None


# ---- the lip sync (the user, 25 December: "the dub is out of lip sync, the mouths don't match the lines"): the
# models' mouths move with the English line, so each dubbed line's speech is put where the English one's is: started at
# the same moment and stretched (WSOLA, the pitch kept) to end with it, by 25% at most either way
def speech_span(x, rate=48000):
    """where the speech starts and ends (samples): the 10 ms blocks within 35 dB of the loudest; None if too short"""
    x = np.asarray(x, np.float64)
    x = x.mean(axis=0) if x.ndim == 2 else x
    hop = rate // 100
    n = len(x) // hop
    if n < 30:
        return None
    e = 20 * np.log10(np.sqrt((x[:n * hop].reshape(n, hop) ** 2).mean(axis=1)) + 1.0)
    on = e > max(e.max() - 35.0, 20.0)
    if not on.any():
        return None
    a, b = int(np.argmax(on)), n - int(np.argmax(on[::-1]))
    return (a * hop, b * hop) if b - a >= 30 else None


def wsola(x, ratio, frame=1920, search=480):
    """x (channels x samples) made ratio times as long, its pitch kept: 40 ms frames overlapped by half, each placed
    where it best continues the last (within 10 ms), on the mono mix"""
    ch, n = x.shape
    hop = frame // 2
    out_n = int(round(n * ratio))
    win = np.hanning(frame)
    mono = x.mean(axis=0)
    pad = np.pad(x, ((0, 0), (search, frame + search)))
    mpad = np.pad(mono, (search, frame + search))
    out = np.zeros((ch, out_n + frame))
    norm = np.zeros(out_n + frame)
    prev = None
    for k in range(0, out_n, hop):
        centre = int(k / ratio) + search
        if prev is None:
            best = centre
        else:
            # the natural continuation of the last frame, and the frames near where the input is due
            want = mpad[prev + hop:prev + hop + frame]
            seg = mpad[centre - search:centre + search + frame]
            if len(want) < frame or len(seg) < 2 * search + frame:
                best = centre
            else:
                c = np.correlate(seg, want, 'valid')
                best = centre - search + int(np.argmax(c))
        out[:, k:k + frame] += pad[:, best:best + frame] * win
        norm[k:k + frame] += win
        prev = best
    norm[norm < 1e-3] = 1.0
    return (out / norm)[:, :out_n]


def lip_sync(dub, vita):
    """the dubbed line (48 kHz, channels x samples) with its speech where the Vita line's is; as it was when either
    has no speech to go by"""
    sv, sd = speech_span(vita), speech_span(dub)
    if not sv or not sd or vita.shape[1] < 48000 * 0.3:
        return dub, 0, 1.0
    ratio = float(np.clip((sv[1] - sv[0]) / (sd[1] - sd[0]), 0.8, 1.25))
    lead = int(np.clip(sv[0], 0, 48000 * 1.5))
    speech = dub[:, sd[0]:sd[1]]
    if abs(ratio - 1.0) > 0.02:
        speech = wsola(speech, ratio)
    out = np.concatenate([np.zeros((dub.shape[0], lead)), speech, dub[:, sd[1]:]], axis=1)
    return out, lead - sd[0], ratio


def balance(pcm, target_db):
    """pcm (float, channels x samples) to the target level; past 0.75 of full scale, softly limited"""
    now = level_db(pcm)
    if target_db is None or now is None:
        return pcm, 1.0
    # (down to -24 dB: some of GoW II's dubbed lines are at full scale where the Vita's are 20 dB under; up 18 at most)
    g = float(np.clip(10 ** ((target_db - now) / 20), 1 / 16, 8.0))
    y = pcm * g / 32768.0
    t = 0.75
    a = np.abs(y)
    y = np.where(a > t, np.sign(y) * (t + (1 - t) * np.tanh((a - t) / (1 - t))), y)
    return y * 32768.0, g


def convert(job):
    """one line: (entry, disc name, the Vita's channels, iso) -> (entry, .at9 or None)"""
    global _disc
    entry, disc_name, want, iso, orig = job
    if _disc is None:
        _disc = Disc(iso)
    raw = _disc.read(disc_name)
    pcm, rate = vag(raw) if raw[:4] == b'VAGp' else vpk(raw)  # some .VPK are VAGs
    if not pcm.shape[1]:
        return entry, None
    if want == 1 and pcm.shape[0] > 1:
        pcm = pcm.mean(axis=0, keepdims=True)
    elif want == 2 and pcm.shape[0] == 1:
        pcm = np.repeat(pcm, 2, axis=0)
    # a dubbed line all but silent (GoW I's a6bkrat, at -60 dBFS): the Vita's own kept
    lv = level_db(pcm)
    if lv is None or lv < 20 * np.log10(32768.0) - 45.0:
        return entry, None
    vita = at9_pcm(orig)
    pcm = resample(pcm.astype(np.float64), rate)
    if vita is not None:
        pcm, _, _ = lip_sync(pcm, vita)
    pcm, g = balance(pcm, level_db(vita) if vita is not None else None)
    return entry, at9_shell(np.clip(np.round(pcm), -32768, 32767)), g


def build(game, iso, src, dst):
    import multiprocessing
    disc = Disc(iso)
    f, p = psarc_read(src)
    names = psarc_file(f, p, 0).decode('utf-8', 'replace').split('\n')
    pre = 'wad/_sound/dvd_streams/PSP2/'
    lower = {n.lower() for n in names}
    jobs, missing = [], []
    for i, n in enumerate(names):
        if not (n.startswith(pre) and n.endswith('.at9') and '/' not in n[len(pre):]):
            continue
        base = n[len(pre):-4]
        # speech: what the Vita has in Spanish too, or named as a line (area + digits + hl/mi/ss/na/wi/mp + digits:
        # a01hl02, p0hl2a, d01mi05; GoW II's start with a digit, 16g01kr, as the translated 16g04tr do); the rest is music (..._2, ...lp) and wordless cries (moan_, mscrm, ogrnt)
        if (pre + 'spanish/' + base + '.at9').lower() not in lower and not SPEECH.match(base.lower()):
            continue
        disc_name = next((base.upper() + e for e in ('.VAG', '.VPK') if base.upper() + e in disc.files), None)
        if not disc_name:
            missing.append(base)
            continue
        # the Vita's channel count (a mono line stays mono)
        orig = psarc_file(f, p, i + 1)
        want = struct.unpack_from('<H', orig, 22)[0] if orig[:4] == b'RIFF' else 0
        jobs.append((i + 1, disc_name, want, iso, orig))
    print(f'{game}: {len(jobs)} lines to dub, {len(missing)} not on the disc: {" ".join(missing[:40])}', flush=True)
    new = {}
    with multiprocessing.Pool() as pool:
        gains = []
        for k, (entry, data, *g) in enumerate(pool.imap_unordered(convert, jobs, chunksize=4)):
            if data:
                new[entry] = data
                gains.append(g[0] if g else 1.0)
            if (k + 1) % 50 == 0:
                print(f'{k + 1} / {len(jobs)}', flush=True)
    if gains:
        gd = 20 * np.log10(np.array(gains))
        print(f'{game}: gains to the Vita lines\' levels: median {np.median(gd):+.1f} dB, {gd.min():+.1f} to {gd.max():+.1f}',
              flush=True)
    print(f'{game}: {len(new)} lines dubbed; writing {dst}', flush=True)
    psarc_write(f, p, dst, new)


# ---- the movies' sound: the PSS's private stream 1, substream 0xA0: "SShd" (24: type 1 s16 / else PS-ADPCM, rate,
# channels, interleave), "SSbd" (size), the channels interleaved in blocks
def pss_audio(data):
    buf, i = bytearray(), 0
    while True:
        i = data.find(b'\x00\x00\x01\xbd', i)
        if i < 0 or i + 9 > len(data):
            break
        size, hl = int.from_bytes(data[i + 4:i + 6], 'big'), data[i + 8]
        pay = data[i + 9 + hl:i + 6 + size]
        j = next((k for k in range(min(4, len(pay))) if 0xA0 <= pay[k] <= 0xAF), -1)  # GoW I 0xA0, GoW II 0xA1
        if j >= 0:
            buf += pay[j + 3:]
        i += 6 + size
    if buf[:4] != b'SShd':
        return None, 0
    kind, rate, ch, inter = struct.unpack_from('<IIII', buf, 8)
    o = 8 + struct.unpack_from('<I', buf, 4)[0]
    assert buf[o:o + 4] == b'SSbd'
    body = bytes(buf[o + 8:o + 8 + struct.unpack_from('<I', buf, o + 4)[0]])
    chans = []
    for c in range(ch):
        part = b''.join(body[k + c * inter:k + (c + 1) * inter] for k in range(0, len(body), inter * ch))
        chans.append(np.frombuffer(part[:len(part) // 2 * 2], '<i2').astype(np.int32) if kind == 1
                     else adpcm_decode(part, True))
    n = min(len(x) for x in chans)
    return np.stack([x[:n] for x in chans]), rate


def bk2_seconds(path):
    """a Bink 2 movie's length: frames (u32 at 8) at the frame rate at 28 (numerator, denominator)"""
    with open(path, 'rb') as f:
        h = f.read(36)
    num, den = struct.unpack_from('<II', h, 28)
    return struct.unpack_from('<I', h, 8)[0] * den / num if num else 0.0


def bk2_level(path):
    """the level of a Vita movie's own sound (decoded by ffmpeg); None if it can't be"""
    import subprocess
    r = subprocess.run(['ffmpeg', '-v', 'error', '-i', path, '-vn', '-ac', '1', '-ar', '48000', '-f', 's16le', '-'],
                       capture_output=True)
    return level_db(np.frombuffer(r.stdout[:len(r.stdout) // 2 * 2], '<i2')) if r.stdout else None


def movie(job):
    out, disc_name, iso, seconds, bk2 = job
    global _disc
    if _disc is None:
        _disc = Disc(iso)
    pcm, rate = pss_audio(_disc.read(disc_name))
    if pcm is None or not pcm.shape[1]:
        return out, False
    # another cut of the movie (GoW I's Semo01 logos, Bonus16, Bonus20): its sound wouldn't match the picture
    if abs(pcm.shape[1] / rate - seconds) > 1.0:
        return out, False
    pcm, _ = balance(resample(pcm.astype(np.float64), rate), bk2_level(bk2))
    pcm = np.clip(np.round(pcm), -32768, 32767).astype(np.int32)
    ch, n = pcm.shape
    pcm = np.pad(pcm, ((0, 0), (0, (-n) % 1024)))
    per = [ima_channel(c) for c in pcm]
    with open(out, 'wb') as f:
        f.write(b'GDBM' + struct.pack('<III', 48000, ch, n))
        for k in range(len(per[0])):
            f.write(b'GDB1' + b''.join(per[c][k] for c in range(ch)))
    return out, True


def movies(game, iso, vita_dir, out_dir):
    """every .bk2 under the Vita's _movies/PSP2/<game> with a PSS of its name (or without its last letter: Semo01A,
    Semo01E are Semo01) -> <out_dir>/<the same relative path>.gdb"""
    import multiprocessing
    import os
    disc = Disc(iso)
    jobs, missing = [], []
    for root, _, files in os.walk(vita_dir):
        for fn in files:
            if not fn.lower().endswith('.bk2'):
                continue
            base = fn[:-4].upper()
            name = next((b + '.PSS' for b in (base, base[:-1]) if b + '.PSS' in disc.files), None)
            if not name:
                missing.append(fn)
                continue
            rel = os.path.relpath(os.path.join(root, fn[:-4] + '.gdb'), vita_dir)
            os.makedirs(os.path.dirname(os.path.join(out_dir, rel)), exist_ok=True)
            jobs.append((os.path.join(out_dir, rel), name, iso, bk2_seconds(os.path.join(root, fn)), os.path.join(root, fn)))
    print(f'{game}: {len(jobs)} movies, not on the disc: {" ".join(missing)}', flush=True)
    with multiprocessing.Pool() as pool:
        bad = [o for o, ok in pool.imap_unordered(movie, jobs) if not ok]
    print(f'{game}: {len(jobs) - len(bad)} movies dubbed; no sound found or another cut in: {" ".join(bad)}')


def main():
    if len(sys.argv) >= 3 and sys.argv[1] == 'list':
        d = Disc(sys.argv[2])
        for k, v in sorted(d.files.items()):
            print(k, *v)
        print(len(d.files), 'files, parts', d.part)
    elif len(sys.argv) == 6 and sys.argv[1] == 'build':
        build(*sys.argv[2:])
    elif len(sys.argv) == 6 and sys.argv[1] == 'movies':
        movies(*sys.argv[2:])
    else:
        sys.exit(__doc__)


if __name__ == '__main__':
    main()
