#!/usr/bin/env python3
"""The Android port's HD texture pack (its optional 'texpack', installed by its app from your own copy of the game:
/sdcard/God of War Collection/data/texpack/<game>/index.tsv and PNGs) as one file per game the console reads:
hd_gow1.pack, hd_gow2.pack beside the XEX. Game art: never kept in this repository.

Each texture is brought down to at most --max texels a side (the console's GPU pool holds tens of MB, the pack's
PNGs reach 4096), to a multiple of 4, and compressed: DXT1 when it has no alpha below 255, else DXT5; its blocks'
16-bit words byte-swapped as Xenos fetches them (ENDIAN_8IN16), so the console copies them as they are.

Pack (little-endian): 'HDPK', u32 version 1, u32 count, then count entries {u64 key, u32 offset, u32 size, u16 width,
u16 height, u8 format (1 DXT1, 5 DXT5), u8 levels, 2 bytes 0} sorted by key, then the data (each texture's levels
from the largest, each its rows of blocks, after the PNG's 256-byte alpha signature: its 16x16 cells' mean alphas). The key is the Android port's: FNV-1a
64 of the original texture's width and height and its first 4096 bytes (runtime/vita/gxm_soft.c).

usage: build_hd_pack.py <texpack/<game> dir> <out.pack> [--max 512] [--jobs N]
"""
import argparse
import os
import struct
import sys
from concurrent.futures import ProcessPoolExecutor

import numpy as np
from PIL import Image


def rgb565(c):
    c = np.clip(c, 0, 255).astype(np.uint32)
    return ((c[..., 0] >> 3) << 11) | ((c[..., 1] >> 2) << 5) | (c[..., 2] >> 3)


def unpack565(v):
    r = ((v >> 11) & 31) * 255 // 31
    g = ((v >> 5) & 63) * 255 // 63
    b = (v & 31) * 255 // 31
    return np.stack([r, g, b], -1).astype(np.float32)


def blocks_of(a):
    """(h, w, c) -> (h/4 * w/4, 16, c), blocks in row order"""
    h, w, c = a.shape
    return a.reshape(h // 4, 4, w // 4, 4, c).transpose(0, 2, 1, 3, 4).reshape(-1, 16, c)


def color_block(rgb, alpha_mode):
    """DXT colour part of each block: (n, 8) uint8, little-endian as DDS has it. Endpoints along the block's principal
    axis (its extremes projected), indices to the nearest of the 4 (or 3 + transparent, unused here) colours."""
    n = rgb.shape[0]
    mean = rgb.mean(1, keepdims=True)
    d = rgb - mean
    cov = np.einsum("nki,nkj->nij", d, d)
    # principal axis by a few power iterations
    v = np.ones((n, 3), np.float32)
    for _ in range(6):
        v = np.einsum("nij,nj->ni", cov, v)
        v /= np.maximum(np.linalg.norm(v, axis=1, keepdims=True), 1e-6)
    t = np.einsum("nki,ni->nk", d, v)
    lo = mean[:, 0] + v * t.min(1, keepdims=True)
    hi = mean[:, 0] + v * t.max(1, keepdims=True)
    c0, c1 = rgb565(hi), rgb565(lo)
    # four-colour mode needs c0 > c1
    swap = c0 < c1
    c0, c1 = np.where(swap, c1, c0), np.where(swap, c0, c1)
    p0, p1 = unpack565(c0), unpack565(c1)
    pal = np.stack([p0, p1, (2 * p0 + p1) / 3, (p0 + 2 * p1) / 3], 1)  # (n, 4, 3)
    same = c0 == c1
    dist = ((rgb[:, :, None, :] - pal[:, None, :, :]) ** 2).sum(-1)  # (n, 16, 4)
    idx = dist.argmin(-1).astype(np.uint32)
    idx = np.where(same[:, None], 0, idx)
    bits = (idx << (2 * np.arange(16, dtype=np.uint32))).sum(1).astype(np.uint32)
    out = np.zeros((n, 8), np.uint8)
    out[:, 0], out[:, 1] = c0 & 255, c0 >> 8
    out[:, 2], out[:, 3] = c1 & 255, c1 >> 8
    for k in range(4):
        out[:, 4 + k] = (bits >> (8 * k)) & 255
    return out


def alpha_block(a):
    """DXT5 alpha part: (n, 8) uint8; 8-value mode between the block's min and max"""
    n = a.shape[0]
    a0 = a.max(1).astype(np.int32)
    a1 = a.min(1).astype(np.int32)
    flat = a0 == a1
    a0 = np.where(flat, a0, a0)
    pal = np.stack([a0, a1] + [((7 - k) * a0 + k * a1) // 7 for k in range(1, 7)], 1).astype(np.float32)  # (n, 8)
    idx = np.abs(a[:, :, None] - pal[:, None, :]).argmin(-1).astype(np.uint64)
    idx = np.where(flat[:, None], 0, idx)
    bits = (idx << (3 * np.arange(16, dtype=np.uint64))).sum(1)
    out = np.zeros((n, 8), np.uint8)
    out[:, 0], out[:, 1] = a0, a1
    for k in range(6):
        out[:, 2 + k] = (bits >> np.uint64(8 * k)) & np.uint64(255)
    return out


def convert(args):
    key, path, maxs = args
    try:
        im = Image.open(path).convert("RGBA")
    except Exception as e:  # noqa: BLE001
        return key, None, 0, 0, 0, "unreadable: %s" % e
    # the PNG's alpha in 16x16 cells (their means), as the Android port's texsig takes it: the console weighs it
    # against the Vita's own texture to set the alpha as the port does (runtime/vita/gxm_soft.c, hd_alpha)
    sig = np.asarray(im.getchannel("A").resize((16, 16), Image.BOX), dtype=np.uint8).tobytes()
    def pow2(n):
        p = 4
        while p * 2 <= n:
            p *= 2
        return p
    # powers of two (each level half the one before, in whole 4x4 blocks), at most maxs
    w, h = min(pow2(im.size[0]), maxs), min(pow2(im.size[1]), maxs)
    if (w, h) != im.size:
        im = im.resize((w, h), Image.LANCZOS)
    # DXT5 always: the console may set the alpha from the Vita's texture (its blocks apart from the colour's)
    has_alpha = True
    fmt = 5
    raw, levels, lw, lh, level = b"", 0, w, h, im
    # every level down to 4 texels a side (the GPU samples them at a distance: without, the scenery shimmered)
    while True:
        a = np.asarray(level, dtype=np.float32)
        bl = blocks_of(a)
        col = color_block(bl[..., :3], has_alpha)
        data = np.concatenate([alpha_block(bl[..., 3]), col], 1) if has_alpha else col
        raw += data.reshape(-1, 2)[:, ::-1].tobytes()  # 16-bit words byte-swapped (Xenos's ENDIAN_8IN16)
        levels += 1
        if lw <= 4 or lh <= 4:
            break
        lw, lh = lw // 2, lh // 2
        level = im.resize((lw, lh), Image.LANCZOS)
    return key, sig + raw, w, h, fmt | levels << 8, "ok"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("out")
    ap.add_argument("--max", type=int, default=512)
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 2)
    a = ap.parse_args()
    items = []
    with open(os.path.join(a.src, "index.tsv"), encoding="utf-8") as f:
        for line in f:
            line = line.rstrip("\n")
            if not line or "\t" not in line or line.startswith("#"):
                continue
            k, p = line.split("\t", 1)
            items.append((int(k, 16), os.path.join(a.src, p), a.max))
    results = []
    with ProcessPoolExecutor(a.jobs) as ex:
        for i, r in enumerate(ex.map(convert, items, chunksize=8)):
            results.append(r)
            if (i + 1) % 500 == 0:
                print("%d/%d" % (i + 1, len(items)), file=sys.stderr)
    ok = sorted((r for r in results if r[1]), key=lambda r: r[0])
    head = struct.pack("<4sII", b"HDPK", 1, len(ok))
    off = len(head) + 24 * len(ok)
    table, data = [], []
    for key, raw, w, h, fmt, _ in ok:
        table.append(struct.pack("<QIIHHBB2x", key, off, len(raw), w, h, fmt & 255, fmt >> 8))
        data.append(raw)
        off += len(raw)
    with open(a.out, "wb") as f:
        f.write(head)
        f.write(b"".join(table))
        for d in data:
            f.write(d)
    bad = [r for r in results if not r[1]]
    print("%s: %d textures (%d DXT1, %d DXT5), %.1f MB; %d left out" % (
        a.out, len(ok), sum(1 for r in ok if r[4] & 255 == 1), sum(1 for r in ok if r[4] & 255 == 5), off / 1e6, len(bad)))


if __name__ == "__main__":
    main()
