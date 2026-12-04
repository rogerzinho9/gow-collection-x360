#!/usr/bin/env python3
"""Package the game folder as a Games on Demand (GOD) title, the Xbox 360's own install format.

The game folder (default.xex, gow2.xex and the data beside them, as on the USB drive) is laid out as an Xbox disc
image (XDVDFS, built here on the fly: nothing as large as the image is written), and the image is cut into GOD part
files with their SHA-1 hash lists and a LIVE header, as iso2god does (github.com/iliazeus/iso2god-rs, MIT; the part
layout, hash chain and header fields follow it). Dashboards and Aurora list the result as an installed game; on the
console it reads like a disc (game: is read-only there, so the log goes to the hard drive's root instead).

  make_god.py <game folder> <output folder> [--title "God of War Collection"] [--icon cover.jpg]

writes <output>/<TitleID>/00007000/<MediaID> (the header) and <MediaID>.data/Data0000..., to be copied to
Content/0000000000000000/ on the console's hard drive or a USB drive. Logs (*.log) and dbgprint.txt are left out.
"""
import argparse
import bisect
import hashlib
import io
import os
import struct
import sys

SECTOR = 2048
BLOCK = 0x1000
BLOCKS_PER_SUBPART = 0xCC
SUBPARTS_PER_PART = 0xCB
BLOCKS_PER_PART = BLOCKS_PER_SUBPART * SUBPARTS_PER_PART  # 0xA1C4
PART_BLOCKS_WITH_HASHES = BLOCKS_PER_PART + SUBPARTS_PER_PART + 1  # 0xA290: data, sub hash lists, master list
GOD_CONTENT_TYPE = 0x7000
HEADER_SIZE = 0xB000
SKIP = (".log",)
SKIP_NAMES = ("dbgprint.txt", "net_log.txt")
MAGIC = b"MICROSOFT*XBOX*MEDIA"


# ---- the disc image (XDVDFS) ----

class Node:
    def __init__(self, name, path, is_dir):
        self.name, self.path, self.is_dir = name, path, is_dir
        self.children, self.sector, self.size = [], 0, 0


def scan(path, name=""):
    node = Node(name, path, os.path.isdir(path))
    if node.is_dir:
        for entry in sorted(os.listdir(path)):
            full = os.path.join(path, entry)
            if os.path.isfile(full) and (entry.lower().endswith(SKIP) or entry.lower() in SKIP_NAMES):
                continue
            if len(entry.encode("ascii")) > 255:
                raise SystemExit("name too long: " + full)
            node.children.append(scan(full, entry))
        # the directory table is a binary search tree by upper-cased name; kept sorted, each entry's right child is
        # the next one (a valid tree, searched in order)
        node.children.sort(key=lambda n: n.name.upper().encode("ascii"))
    else:
        node.size = os.path.getsize(path)
        if node.size >= 1 << 32:
            raise SystemExit("file over 4 GB, which a disc image can't hold: " + path)
    return node


def entry_size(child):
    return (14 + len(child.name) + 3) & ~3


def table_bytes(node):
    """the directory's table, its entries' sectors already set; entries don't cross a sector, padding is 0xFF"""
    out = bytearray()
    offsets = []
    for child in node.children:  # positions first: each entry names the next one's
        n = entry_size(child)
        if len(out) // SECTOR != (len(out) + n - 1) // SECTOR:
            out += b"\xff" * (SECTOR - len(out) % SECTOR)
        offsets.append(len(out))
        out += b"\x00" * n
    for i, child in enumerate(node.children):
        right = offsets[i + 1] // 4 if i + 1 < len(offsets) else 0
        name = child.name.encode("ascii")
        raw = struct.pack("<HHIIBB", 0, right, child.sector, child.size, 0x10 if child.is_dir else 0x20, len(name)) + name
        raw += b"\xff" * (entry_size(child) - len(raw))
        out[offsets[i]:offsets[i] + len(raw)] = raw
    if len(out) % SECTOR:
        out += b"\xff" * (SECTOR - len(out) % SECTOR)
    return bytes(out)


def table_length(node):
    length = 0
    for child in node.children:
        n = entry_size(child)
        if length // SECTOR != (length + n - 1) // SECTOR:
            length += SECTOR - length % SECTOR
        length += n
    return (length + SECTOR - 1) // SECTOR * SECTOR


class Image:
    """the disc image as extents (offset, length, bytes or file path), read without writing it out"""

    def __init__(self, root):
        dirs, files = [], []

        def walk(node):
            for child in node.children:
                (dirs if child.is_dir else files).append(child)
            for child in node.children:
                if child.is_dir:
                    walk(child)
        walk(root)
        sector = 33  # 0-31 unused, 32 the volume descriptor
        for d in [root] + dirs:
            d.size = table_length(d)
            d.sector = sector
            sector += d.size // SECTOR
        for f in files:
            f.sector = sector if f.size else 0
            sector += (f.size + SECTOR - 1) // SECTOR
        self.size = sector * SECTOR
        volume = bytearray(SECTOR)
        volume[0:20] = MAGIC
        struct.pack_into("<II", volume, 20, root.sector, root.size)
        volume[0x7EC:0x7EC + 20] = MAGIC
        self.extents = [(32 * SECTOR, SECTOR, bytes(volume))]
        for d in [root] + dirs:
            self.extents.append((d.sector * SECTOR, d.size, table_bytes(d)))
        for f in files:
            if f.size:
                self.extents.append((f.sector * SECTOR, f.size, f.path))
        self.extents.sort()
        self.starts = [e[0] for e in self.extents]
        self.files = {}

    def read(self, offset, length):
        out = bytearray(length)
        i = max(bisect.bisect_right(self.starts, offset) - 1, 0)
        end = offset + length
        while i < len(self.extents) and self.extents[i][0] < end:
            start, size, src = self.extents[i]
            a, b = max(start, offset), min(start + size, end)
            if a < b:
                if isinstance(src, bytes):
                    chunk = src[a - start:b - start]
                else:
                    f = self.files.get(src)
                    if f is None:
                        f = self.files[src] = open(src, "rb")
                    f.seek(a - start)
                    chunk = f.read(b - a)
                    if len(chunk) != b - a:
                        raise SystemExit("short read: " + src)
                out[a - offset:a - offset + len(chunk)] = chunk
            i += 1
        return bytes(out)


# ---- the GOD container ----

def sha1(data):
    return hashlib.sha1(data).digest()


def xex_execution_info(path):
    with open(path, "rb") as f:
        data = f.read(0x10000)
    if data[:4] != b"XEX2":
        raise SystemExit(path + " is not an XEX")
    count = struct.unpack_from(">I", data, 20)[0]
    for i in range(count):
        key, value = struct.unpack_from(">II", data, 24 + 8 * i)
        if key == 0x40006:
            media, version, base, title, platform, exe_type, disc, discs = struct.unpack_from(">IIIIBBBB", data, value)
            return dict(media=media, version=version, base=base, title=title, platform=platform, exe_type=exe_type,
                        disc=disc, discs=discs)
    raise SystemExit(path + " has no execution ID")


def write_part(image, total_blocks, index, path):
    first = index * BLOCKS_PER_PART
    master = bytearray(BLOCK)
    count = 0
    with open(path, "wb") as out:
        out.write(master)
        for sub in range(SUBPARTS_PER_PART):
            start = first + sub * BLOCKS_PER_SUBPART
            if start >= total_blocks:
                break
            n = min(BLOCKS_PER_SUBPART, total_blocks - start)
            data = image.read(start * BLOCK, n * BLOCK)
            hashes = bytearray(BLOCK)
            for k in range(n):
                hashes[20 * k:20 * k + 20] = sha1(data[k * BLOCK:(k + 1) * BLOCK])
            out.write(hashes)
            out.write(data)
            master[20 * count:20 * count + 20] = sha1(bytes(hashes))
            count += 1
        out.seek(0)
        out.write(master)
    return count


def icon_png(path):
    try:
        from PIL import Image as PilImage
    except ImportError:
        return b""
    picture = PilImage.open(path).convert("RGB")
    for side in (64, 48, 32):
        buf = io.BytesIO()
        picture.resize((side, side)).save(buf, "PNG", optimize=True)
        if buf.tell() <= 0x3D00:
            return buf.getvalue()
    return b""


def header(info, title, block_count, part_count, parts_size, mht_hash, icon):
    h = bytearray(HEADER_SIZE)
    h[0:4] = b"LIVE"
    h[0x22C:0x234] = b"\xff" * 8  # license: anyone
    struct.pack_into(">II", h, 0x340, 0xAD0E, GOD_CONTENT_TYPE)
    struct.pack_into(">I", h, 0x348, 2)  # metadata version
    struct.pack_into(">III", h, 0x354, info["media"], info["version"], info["base"])
    struct.pack_into(">IBBBB", h, 0x360, info["title"], info["platform"], info["exe_type"], info["disc"],
                     info["discs"])
    # SVOD volume descriptor: size, block cache element count, worker thread processor and priority (iso2god's),
    # the first part's master hash list's hash, device features, data block count, start block
    h[0x379:0x37D] = bytes((0x24, 0x05, 0x05, 0x11))
    h[0x37D:0x391] = mht_hash
    h[0x392:0x395] = block_count.to_bytes(3, "big")
    struct.pack_into("<I", h, 0x3A0, part_count)  # (little-endian, as iso2god writes it)
    struct.pack_into(">I", h, 0x3A4, parts_size // 0x100)
    struct.pack_into(">I", h, 0x3A9, 1)  # descriptor type: SVOD
    name = title.encode("utf-16-be") + b"\0\0"
    h[0x411:0x411 + len(name)] = name
    h[0x1691:0x1691 + len(name)] = name
    if icon:
        struct.pack_into(">II", h, 0x1712, len(icon), len(icon))
        h[0x171A:0x171A + len(icon)] = icon
        h[0x571A:0x571A + len(icon)] = icon
    h[0x32C:0x340] = sha1(bytes(h[0x344:HEADER_SIZE]))
    return bytes(h)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("game")
    p.add_argument("output")
    p.add_argument("--title", default="God of War Collection")
    p.add_argument("--icon")
    p.add_argument("--iso", help="also write the disc image to this file (to check it with other tools)")
    a = p.parse_args()
    xex = os.path.join(a.game, "default.xex")
    if not os.path.isfile(xex):
        raise SystemExit("no default.xex in " + a.game)
    info = xex_execution_info(xex)
    image = Image(scan(a.game))
    if a.iso:
        with open(a.iso, "wb") as f:
            for offset in range(0, image.size, 1 << 24):
                f.write(image.read(offset, min(1 << 24, image.size - offset)))
    block_count = (image.size + BLOCK - 1) // BLOCK
    part_count = (block_count + BLOCKS_PER_PART - 1) // BLOCKS_PER_PART
    base = os.path.join(a.output, "%08X" % info["title"], "%08X" % GOD_CONTENT_TYPE)
    data_dir = os.path.join(base, "%08X.data" % info["media"])
    os.makedirs(data_dir, exist_ok=True)
    for old in os.listdir(data_dir):
        if old.startswith("Data"):
            os.remove(os.path.join(data_dir, old))
    print("title %08X, image %.1f MB, %d parts" % (info["title"], image.size / 1e6, part_count))
    parts = [os.path.join(data_dir, "Data%04d" % i) for i in range(part_count)]
    for i, path in enumerate(parts):
        write_part(image, block_count, i, path)
        print("part %d/%d" % (i + 1, part_count), flush=True)
    # each part's master hash list ends with the hash of the next part's: the chain from the last part back
    mht = None
    for path in reversed(parts):
        with open(path, "r+b") as f:
            master = bytearray(f.read(BLOCK))
            if mht is not None:
                k = next(i for i in range(0, BLOCK, 20) if master[i:i + 20] == bytes(20))
                master[k:k + 20] = sha1(bytes(mht))
                f.seek(0)
                f.write(master)
            mht = master
    parts_size = os.path.getsize(parts[-1]) + (part_count - 1) * BLOCK * PART_BLOCKS_WITH_HASHES
    icon = icon_png(a.icon) if a.icon else b""
    with open(os.path.join(base, "%08X" % info["media"]), "wb") as f:
        f.write(header(info, a.title, block_count, part_count, parts_size, sha1(bytes(mht)), icon))
    print("done:", base)


if __name__ == "__main__":
    sys.exit(main())
