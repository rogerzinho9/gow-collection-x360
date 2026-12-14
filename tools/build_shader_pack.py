#!/usr/bin/env python3
"""The game's shaders for Xenos, from the Android port's SPIR-V translations of them (tools/spv2glsl.py): each through
glslang and xsdk's shader compiler (xost), into one pack the runtime loads beside the XEX. Game data: never kept in
this repository.

usage: build_shader_pack.py <dir of <hash>.spv> <out pack> [--only hash,...] [--base pack] [--jobs N] [--report file]
(--base: a pack already built, whose other shaders are kept: with --only, a few compiled again in minutes)

The pack: "GXSP", version, count, then count entries {u64 hash, u32 offset, u32 size} sorted by hash, then each
shader: the xost container, its literal constants and where its blocks and samplers landed (shader_pack.h).
"""
import argparse
import os
import struct
import subprocess
import sys
import tempfile
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
XSDK = Path(os.environ.get("XSDK_ROOT", HERE.parent.parent / "xsdk"))
sys.path.insert(0, str(XSDK / "xenos-toolchain"))

import spv2glsl  # noqa: E402


def compile_one(path):
    """(hash, blob or None, reason)"""
    h = Path(path).stem
    try:
        glsl = spv2glsl.convert(str(path))
    except spv2glsl.Unsupported as e:
        return h, None, "convert: %s" % e
    except Exception as e:  # noqa: BLE001
        return h, None, "convert crash: %r" % e
    stage = "vert" if "gl_Position" in glsl else "frag"
    with tempfile.TemporaryDirectory() as d:
        src = Path(d) / ("s." + stage)
        src.write_text(glsl)
        r = subprocess.run(["glslang", "-V", str(src), "-o", str(Path(d) / "s.spv")], capture_output=True, text=True)
        if r.returncode != 0:
            return h, None, "glslang: " + (r.stdout + r.stderr).strip().split("\n")[-1][:200]
        spirv = (Path(d) / "s.spv").read_bytes()
    import xsc.native as native
    from xasm.program import XSDK_REGISTERS
    try:
        container, manifest, resources = native.compile_spirv(spirv, XSDK_REGISTERS.pixel, XSDK_REGISTERS.vertex,
                                                               optimize=True)
    except native.CompileError as e:
        return h, None, "xsc: %s" % str(e)[:200]
    lits = [m for m in manifest if isinstance(m[0], int)]
    if len(lits) != len(manifest):
        return h, None, "xsc: a manifest entry other than literals: %r" % (manifest[:3],)
    # the blob: stage, container, literals, resources
    out = struct.pack("<II", 0 if stage == "vert" else 1, len(container)) + container
    out += struct.pack("<I", len(lits))
    for reg, vals in lits:
        out += struct.pack("<I4f", reg, *vals)
    out += struct.pack("<I", len(resources))
    kinds = {"uniform": 0, "push": 0, "sampler": 1, "comparison": 2}
    for kind, dset, binding, reg, regs in resources:
        out += struct.pack("<5I", kinds.get(kind, 9), dset, binding, reg, regs)
    return h, out, "ok"


def read_pack(path):
    """{hash: blob}"""
    b = Path(path).read_bytes()
    magic, version, n = struct.unpack_from("<4sII", b)
    if magic != b"GXSP" or version != 1:
        raise SystemExit("%s: not a shader pack" % path)
    out = {}
    for i in range(n):
        h, off, size = struct.unpack_from("<QII", b, 12 + 16 * i)
        out[h] = b[off:off + size]
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("out")
    ap.add_argument("--only")
    ap.add_argument("--base")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 2)
    ap.add_argument("--report")
    a = ap.parse_args()
    # (<hash>.pbr.spv: the Android port's own physically based variants, not the game's)
    files = sorted(f for f in Path(a.src).glob("*.spv") if ".pbr" not in f.name) if os.path.isdir(a.src) else [Path(a.src)]
    if a.only:
        want = set(a.only.split(","))
        files = [f for f in files if f.stem in want]
    results = []
    with ProcessPoolExecutor(a.jobs) as ex:
        for i, r in enumerate(ex.map(compile_one, files, chunksize=8)):
            results.append(r)
            if (i + 1) % 500 == 0:
                print("%d/%d" % (i + 1, len(files)), file=sys.stderr)
    ok = [(int(h, 16), b) for h, b, _ in results if b]
    if a.base:
        kept = read_pack(a.base)
        kept.update(ok)
        ok = list(kept.items())
    ok.sort()
    with open(a.out, "wb") as f:
        head = struct.pack("<4sII", b"GXSP", 1, len(ok))
        off = len(head) + 16 * len(ok)
        table, data = b"", b""
        for h, b in ok:
            table += struct.pack("<QII", h, off + len(data), len(b))
            data += b
        f.write(head + table + data)
    reasons = {}
    for h, b, why in results:
        if not b:
            key = why.split(":")[0] + ": " + ":".join(why.split(":")[1:2]).strip()[:60]
            reasons[key] = reasons.get(key, 0) + 1
    print("%d of %d shaders compiled, %d in the pack" % (sum(1 for r in results if r[1]), len(results), len(ok)))
    for k, n in sorted(reasons.items(), key=lambda x: -x[1])[:25]:
        print("%6d  %s" % (n, k))
    if a.report:
        with open(a.report, "w") as f:
            for h, b, why in results:
                f.write("%s\t%s\n" % (h, why))


if __name__ == "__main__":
    main()
