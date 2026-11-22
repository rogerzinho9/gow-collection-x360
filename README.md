# God of War Collection — Xbox 360 port

Experimental native Xbox 360 homebrew port of the PS Vita God of War Collection. This project follows
[the port architecture](docs/ARCHITECTURE.md): VitaRecompiler output is statically linked into VITART, separate
GoW 1/2 profiles feed the runtime, and the Xbox 360 adaptation routes graphics to Xenos and translated calls to
the Xenon CPU backend. The local `xsdk` builds an unsigned `.xex`; running it requires an RGH or JTAG console.
No game data or translated game modules are included yet.

## Build

Build the SDK and its PowerPC toolchain first, following `../xsdk/docs/GETTING_STARTED.md`. In this setup the toolchain
is installed at `/home/roginho/Ports/tools/xsdk-gcc`.

The project folder name ends with a space (`gow colleccion vita `), and xsdk's linker flags (`-T .../xsdk.ld`,
`libxsdk.a`) are not quoted, so the toolchain file must be reached through a path without spaces. Use a symlink:

```sh
ln -sfn "$(realpath ../xsdk)" /tmp/xsdk
cmake -S . -B build-stage1 -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=/tmp/xsdk/cmake/xsdk.cmake \
  -DXSDK_TOOLCHAIN=/home/roginho/Ports/tools/xsdk-gcc \
  -DGOW_ACTIVE_GAME=GOW1 \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-stage1
```

Use `-DGOW_ACTIVE_GAME=GOW2` to select GoW 2. Once generated code is adapted to the Xbox module ABI, pass its
translation units through `-DGOW_RECOMPILED_SOURCES="path/to/module.c;path/to/support.cpp"`; see
[`recompiled/README.md`](recompiled/README.md). The output is `build-stage1/gow_collection.xex`. The current title shows
a per-game bootstrap screen; press **Back** to exit. xsdk writes `gow_collection.log` beside the executable.

## Current milestone — Etapas 1 e 2

- **Etapa 1 (CPU):** `recompiled/gow1_probe.c` (the real GoW 1 function `0x81016b18` plus synthetic ARM sequences
  for NZCV flags, `bl` and `blx` through `arc_func_table`); `runtime/xenon/cpu_selftest.c` runs 10 vectors.
- **Etapa 2 (memory):** `memory/guest_memory.c` maps the Vita guest space as 256 slices of 16 MiB (unmapped slices
  fault into a trap block), variable slots at `0xFFF00000` and a commit-on-demand heap at `0x10000000`
  (`GOW_GUEST_HEAP_MB`). `rt.h` reads/writes little-endian guest memory (`lwbrx`/`stwbrx` when aligned) and its
  `LDREX`/`STREX` now swap bytes on Xenon. `memory/memory_selftest.c` runs 19 synthetic checks and, with
  `-DGOW_RECOMP_DIR=<local recompilation>`, 11 real GoW 1 functions (CAS, atomic add 32/64, FNV-1 hash, stream copy,
  loops) extracted at build time by `tools/extract_recomp_functions.py` — game code never enters the source tree.
- **Verified:** 10/10 and 30/30 on x86, and on Xenon in X360 Mobile (Xenia) on 2026-11-19
  ([docs/X360_MOBILE_ADB_TEST.md](docs/X360_MOBILE_ADB_TEST.md)). Real RGH/JTAG console still pending.
- **Etapa 3 (Vita runtime, in progress):** `runtime/vita/` loads VRIM images, links imports by name (module export →
  HLE → logged stub), runs module_starts, and implements kernel (threads on pthreads, LwMutex/LwCond, semaphores, event
  flags, memory blocks, TLS, time), file I/O (`app0:` = the XEX folder), printf, controller/touch/display/AppUtil.
  With `-DGOW_MENU_RECOMP_DIR=<local recompilation of eboot, libc, libfios2>` the collection menu runs on Xenon for
  ~85k system calls and stops in NGS set-up ([docs/X360_MOBILE_ADB_TEST.md](docs/X360_MOBILE_ADB_TEST.md)).
- **Etapa 4 (first pass):** GXM over a CPU rasterizer; the collection's selection menu (God of War, God of War II,
  Credits) draws and takes the pad on Xenon at 4-15 fps; audio (NGS) is silent. Choosing a game stops at
  `sceAppMgrLoadExec`.
- Not done: launching GoW 1/2 from the menu (Etapa 5), real audio, GPU (Xenos) rendering instead of the CPU.

## Planned module boundaries

| Directory | Responsibility |
|---|---|
| `runtime/recompiler/` | C ABI descriptor for statically linked translated modules |
| `runtime/vitart/` | Vita runtime lifecycle and active game profile |
| `runtime/xenon/` | PowerPC/Xenon translated-function dispatch |
| `platform/xbox360/` | Xbox title lifecycle, input, and platform adaptation |
| `graphics/xenos/` | Xenos presentation and future GXM state/draw translation |
| `audio/` | NGS/ATRAC9 mixing and PCM submission through xsdk audio |
| `input/` | Xbox controller state mapped to Vita controls |
| `filesystem/` | Vita file calls mapped to Xbox storage and game data |
| `memory/` | Guest address space, allocation and module loading |
| `games/gow1/`, `games/gow2/` | Game-specific profiles and module configuration |
| `launcher/` | Optional title and settings UI |
| `tools/` | Host-side conversion and packaging tools |

The next milestone is to supply the VitaRecompiler C output and call one function that does not yet require missing
guest memory or Vita HLE services. After that, wire those services and implement the game GXM path on Xenos.
