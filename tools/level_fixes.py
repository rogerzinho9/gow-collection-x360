#!/usr/bin/env python3
"""Changes to God of War's levels, in a copy of a game .psarc (your own game's data: the output never goes in the
repository).

    level_fixes.py <gow1 .psarc> <out .psarc> [extra seconds, default 7]

Pandora's Temple, the spike room (wad/pand04c.wad_psp2): after the lever that frees the block, the floor's spikes
come out 30 s later (game time); this gives the extra seconds more. The room's entity scripts (ESC_ records, the
engine's bytecode: 01 <int32> pushes an integer, 00 <float> a float, 38 3a ends an argument) hold the times since
the lever as arguments: spikes-AniFor and Cogs-AnimForwardDelay at 30, the gears' sound slow from 1.7 to 13, middle
13 to 23, fast 23 to 30. The spikes and the cogs move to 30 + extra, the sound's steps grow in proportion.

Run it on each copy the game may read: exec/, pt-BR/exec/ and es/exec/ (after tools/make_translation.py, which starts
from the original). A copy already changed is left as it is.
"""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import make_translation as mt  # noqa: E402

WAD = 'wad/pand04c.wad_psp2'
TRAP = 30
# record: [(offset of the push byte, kind, original value)]
TIMES = {
    'ESC_spikes': [(0xb0, 'i', 30)],
    'ESC_Cogs': [(0xb0, 'i', 30)],
    'ESC_SNDGrpGearsSlow': [(0xa3, 'i', 13), (0x143, 'f', 1.7)],
    'ESC_SNDGrpGearsMed': [(0xa3, 'i', 13), (0x143, 'i', 23)],
    'ESC_SNDGrpGearsFast': [(0xa3, 'i', 23), (0x13c, 'i', 30)],
}


def change(body, places, extra):
    b = bytearray(body)
    k = (TRAP + extra) / TRAP
    for off, kind, old in places:
        assert b[off - 2:off] == b'8:' and b[off + 5:off + 7] == b'8:', hex(off)
        if kind == 'i':
            assert b[off] == 1
            now = struct.unpack_from('<i', b, off + 1)[0]
            if now != old:
                return None
            new = TRAP + round(extra) if old == TRAP else round(old * k)
            struct.pack_into('<i', b, off + 1, new)
        else:
            assert b[off] == 0
            now = struct.unpack_from('<f', b, off + 1)[0]
            if abs(now - old) > 1e-4:
                return None
            struct.pack_into('<f', b, off + 1, old * k)
    return bytes(b)


def main():
    src, dst = sys.argv[1], sys.argv[2]
    extra = float(sys.argv[3]) if len(sys.argv) > 3 else 7.0
    f, p = mt.psarc_read(src)
    names = mt.psarc_file(f, p, 0).decode('latin1').split('\n')
    entry = names.index(WAD) + 1
    recs = mt.wad_records(mt.psarc_file(f, p, entry), 'gow1')
    done = set()
    for r in recs:
        if r['name'] in TIMES and r['body']:
            body = change(r['body'], TIMES[r['name']], extra)
            if body is None:
                print('%s: %s already changed: left as it is' % (src, r['name']))
                return
            r['body'] = body
            done.add(r['name'])
    assert done == set(TIMES), done
    print('spike room: the spikes %d s after the lever (was %d)' % (TRAP + round(extra), TRAP))
    mt.write_checked(f, p, dst, {entry: recs})


if __name__ == '__main__':
    main()
