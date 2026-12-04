#!/usr/bin/env python3
"""Check a GOD title made by make_god.py against the game folder it came from.

Reads the header and the part files, checks every hash (header, the master hash list chain, sub hash lists, each 4 KB
block), puts the disc image back together, and finds every file of the folder in it by the directory tables' binary
search (as the console looks names up), comparing the contents byte for byte.

  check_god.py <header file> <game folder>
"""
import hashlib
import os
import struct
import sys

BLOCK = 0x1000
SUB = 0xCC
SUBS = 0xCB
SECTOR = 2048


def sha1(b):
    return hashlib.sha1(b).digest()


def fail(msg):
    raise SystemExit("FAIL: " + msg)


class God:
    def __init__(self, header_path):
        h = open(header_path, "rb").read()
        if h[:4] != b"LIVE" or len(h) != 0xB000:
            fail("header magic/size")
        if sha1(h[0x344:0xB000]) != h[0x32C:0x340]:
            fail("header hash")
        self.blocks = int.from_bytes(h[0x392:0x395], "big")
        self.parts = struct.unpack_from("<I", h, 0x3A0)[0]
        mht_hash = h[0x37D:0x391]
        d = header_path + ".data"
        self.files = [open(os.path.join(d, "Data%04d" % i), "rb") for i in range(self.parts)]
        for i, f in enumerate(self.files):
            master = f.read(BLOCK)
            if sha1(master) != mht_hash:
                fail("part %d master hash list" % i)
            if i + 1 < self.parts:
                # after the sub lists' hashes: the next part's list's hash
                n_sub = min(SUBS, -(-(self.blocks - i * SUB * SUBS) // SUB))
                mht_hash = master[20 * n_sub:20 * n_sub + 20]
            self._check_part(i, master)
        print("hashes ok: %d parts, %d blocks" % (self.parts, self.blocks))

    def _check_part(self, i, master):
        f = self.files[i]
        first = i * SUB * SUBS
        for s in range(SUBS):
            start = first + s * SUB
            if start >= self.blocks:
                break
            n = min(SUB, self.blocks - start)
            f.seek(BLOCK + s * (SUB + 1) * BLOCK)
            hashes = f.read(BLOCK)
            if sha1(hashes) != master[20 * s:20 * s + 20]:
                fail("part %d sub list %d" % (i, s))
            data = f.read(n * BLOCK)
            for k in range(n):
                if sha1(data[k * BLOCK:(k + 1) * BLOCK]) != hashes[20 * k:20 * k + 20]:
                    fail("part %d block %d" % (i, start + k))

    def read(self, offset, length):
        out = bytearray()
        while length:
            block = offset // BLOCK
            part, rest = divmod(block, SUB * SUBS)
            sub, k = divmod(rest, SUB)
            pos = BLOCK + sub * (SUB + 1) * BLOCK + BLOCK + k * BLOCK + offset % BLOCK
            n = min(length, BLOCK - offset % BLOCK)
            f = self.files[part]
            f.seek(pos)
            out += f.read(n)
            offset += n
            length -= n
        return bytes(out)


def lookup(god, sector, size, name):
    table = god.read(sector * SECTOR, size)
    off = 0
    key = name.upper().encode("ascii")
    while True:
        left, right, start, length, attr, nlen = struct.unpack_from("<HHIIBB", table, off * 4)
        here = table[off * 4 + 14:off * 4 + 14 + nlen].upper()
        if key == here:
            return start, length, attr
        nxt = left if key < here else right
        if not nxt:
            return None
        off = nxt


def main():
    god = God(sys.argv[1])
    vol = god.read(32 * SECTOR, SECTOR)
    if vol[:20] != b"MICROSOFT*XBOX*MEDIA" or vol[0x7EC:0x800] != b"MICROSOFT*XBOX*MEDIA":
        fail("volume descriptor")
    root = struct.unpack_from("<II", vol, 20)
    count = 0
    for dirpath, _dirs, files in os.walk(sys.argv[2]):
        rel = os.path.relpath(dirpath, sys.argv[2])
        parts = [] if rel == "." else rel.split(os.sep)
        for fname in files:
            if fname.lower().endswith(".log") or fname.lower() in ("dbgprint.txt", "net_log.txt"):
                continue
            sector, size = root
            for p in parts:
                e = lookup(god, sector, size, p)
                if not e or not e[2] & 0x10:
                    fail("directory %s" % p)
                sector, size = e[0], e[1]
            e = lookup(god, sector, size, fname)
            path = os.path.join(dirpath, fname)
            if not e or e[1] != os.path.getsize(path):
                fail("file %s" % path)
            with open(path, "rb") as f:
                pos = 0
                while True:
                    want = f.read(1 << 22)
                    if not want:
                        break
                    if god.read(e[0] * SECTOR + pos, len(want)) != want:
                        fail("contents of %s at %d" % (path, pos))
                    pos += len(want)
            count += 1
    print("files ok: %d" % count)


if __name__ == "__main__":
    main()
