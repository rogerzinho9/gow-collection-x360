# X360 Mobile ADB test

Date: 2026-11-18

## Device and app

- Samsung SM-A165M, Android API 36, `arm64-v8a`
- X360 Mobile `0.6.4+f398ad183`
- Input: `build/gow_collection.xex` (479,232 bytes)
- Device copy: `/sdcard/Download/360/GOW-Collection-Xenon-Probe/gow_collection.xex`

## Result

The app imported the XEX and Xenia parsed its module metadata successfully:

- Title: `God of War Collection`
- Title ID: `0x47574331`
- Entry point: `0x82042A38`
- Xenia log: `Android title launched: God of War Collection`

The title did not reach its guest entry point. X360 Mobile held the main guest
thread for shader/UI readiness, then the scheduler reported that no guest fiber
was dispatched because the thread remained suspended. Xenia then called
`KernelState::ExitToDashboard` and shut down the title. Therefore the test
confirms XEX parsing and session startup, but does not confirm execution of
VITART or the recompiled ARM probe on the Android device.

Relevant log sequence:

```text
Loading module GAME:\gow_collection.xex
Title name: God of War Collection
KernelState: Launching module...
created 'Main XThread' ... entry=82042A38 ... suspended=1
Android launch held for shader/UI readiness: thread=6 guest suspend 1 -> 2
Android title launched: God of War Collection
GuestScheduler: no guest fiber dispatched ... every guest thread is unqueued
KernelState::ExitToDashboard
ShutdownTitle: complete
```

## 2026-11-19 — Etapas 1 e 2 executadas

Input: `build-stage1/gow_collection.xex` (507,904 bytes, MD5 `b762afa6fa29af9b3979c597ccf5c05a`), built with
`-DGOW_RECOMP_DIR=<local gow_recomp/gow1>` (11 real GoW 1 functions extracted at build time).

How to see the title's log: `game:` is read-only in X360 Mobile, so `gow_collection.log` can't be created there
(xsdk falls back to `cache:`). Put a `dbgprint.txt` beside the `.xex`; every log line then also goes to `DbgPrint`,
which Xenia prints as `(DbgPrint) ...` in logcat (`adb logcat | grep DbgPrint`). The title must be started from
inside X360 Mobile (its deep link needs the library's internal UUID); the home-screen "God of War Collection" icon is
the separate Android port (`com.luisxl.gowcollection`).

This time the launch hold was released and the main thread ran:

```text
(DbgPrint) gow: cpu selftest result: 10/10 passed
(DbgPrint) gow: ETAPA 1 (CPU) OK: funcoes ARM recompiladas executaram no Xenon
(DbgPrint) gow: guest memory: heap 0x10000000-0x1BFFFFFF -> host 0x1fcc0000 (196608 KiB reserved, 0 KiB committed)
(DbgPrint) gow: mem selftest: 11 real GoW 1 functions linked
(DbgPrint) gow: mem selftest result: 30/30 passed
(DbgPrint) gow: ETAPA 2 (MEMORIA) OK: codigo recompilado le e grava a memoria convidada no Xenon
(DbgPrint) display: the LUT autofill didn't finish: 0xC00000B5
(DbgPrint) gow: Xenos display init failed: 0xC00000B5
(DbgPrint) exit: status 1
KernelState::ExitToDashboard
```

The exit after the tests is the Xenos display init: xsdk waits for the display LUT autofill (GPU registers
0x1921-0x1930), which Xenia doesn't implement ("Read from unknown register (1928)"), and times out. That is an
emulator compatibility issue in the graphics path (Etapa 4), not in the CPU or memory stages. Still unverified on a
real RGH/JTAG console.

## 2026-11-20 — Etapa 3: the collection menu (eboot.bin) runs on Xenon

Input: `build-stage1/gow_collection.xex` (11,980,800 bytes) built with
`-DGOW_MENU_RECOMP_DIR=<local gow_recomp>` (eboot + libc + libfios2 recompiled with Nativ, ~45 MB of C), plus
`eboot.img`, `libc.img`, `libfios2.img` and `System.psarc` beside the `.xex`.

Fixes needed on the way:
- xsdk `xsdk_display_open`: the LUT autofill timeout is now a warning (Xenia doesn't model it), so the title stays open.
- xsdk `sbrk`: a title can cap newlib's heap with `xsdk_sbrk_max_bytes` (a weak *reference*: a weak const definition
  was folded to 0 by GCC). The port caps it at 64 MB; before, `sbrk` reserved all free memory and the 320 MB guest
  heap could not be reserved ("could not reserve 327680 KiB for heap").

Result in X360 Mobile: libc's and libfios2's module_start finish, the menu's own code runs (prints its banner, creates
its worker, FIOS and audio threads, reads `System.psarc` through libfios2, loads `System\Shaders.Zip`, allocates its
GPU memory blocks) for 85,151 system calls, then stops in NGS audio set-up (`sceNgsVoiceLockParams`, still a stub, hands
back a null pointer; `memset(0x00000001, ...)`). Same point as the x86 host build. The title keeps running and shows
the stop reason on screen. Guest memory in use: ~318 MB.

Not done (Etapa 4): GXM (82 functions) and NGS (35) are stubs; nothing of the menu is drawn yet.

## 2026-11-20 — the selection menu runs and draws on Xenon

GXM is now implemented (runtime/vita/hle_gxm.c) over a CPU rasterizer (runtime/vita/gxm_soft.c); the Vita frame from
sceDisplaySetFrameBuf is scaled into the 360's front buffer every frame, and the 360 pad is mapped to the Vita's.
NGS is silent. A big-endian bug was found on the way: rt.h's VFP union puts S(2k) in the high half of D(k) on the
Xenon, so the generated C is now built from copies with swapped single-register indices (tools/vfp_big_endian.py).

Result in X360 Mobile: boot screens, then the selection screen (Icon_GOW1/GOW2/Credits, Selection_Indicator,
AppSel_Bg loaded), 4-15 fps; choosing God of War made the menu call `sceAppMgrLoadExec(app0:GOW1.self)`, where the
runtime stops (Etapa 5: launching the games).

## 2026-11-20 — Etapa 5: God of War I boots (x86 host build)

- `sceAppMgrLoadExec` relaunches the XEX with the chosen program as launch data (`xsdk_launch`); the runtime selects
  the program at 0x81000000 (`gow_vita_select_program`) and loads `gow1.img` instead of the menu.
- GoW1 was re-analysed linked against libc/libfios2 (`gow_recomp/gow1_linked`) and its functions renamed to
  `gow1_XXXXXXXX` (`tools/namespace_module.py`) so it links beside the menu. CMake: `-DGOW_LINK_GOW1=ON
  -DGOW_GOW1_ENTRY=0x810983cc`; `exec/gow1_psp2_SCEA.psarc` goes in an `exec` folder beside the XEX.
- Fixed on the way: `sceKernelWaitEventFlag` clear modes are 2 (all) and 4 (pattern); with the wrong ones GoW1's
  Render thread read an empty queue and crashed.
- On the x86 host build GoW1 mounts its psarc, starts its threads, SCREAM, streams, auto-load, draws its first 2D
  screens (9 fps), and after a button enters 3D rendering, where frames come out black: its 3D programs (skinning with
  g_transforms, normals, fog) need real shader execution — the CPU rasterizer only recognises the menu's 2D programs.
  Next: GPU (Xenos) rendering with translated shaders. Missing HLE so far: sceKernelCreateMsgPipe, sceNpInit,
  scePowerSetConfigurationMode, sceGxmTextureSetLodBias, sceKernelIsPSVitaTV, sceCtrlReadBufferPositive2; texture
  format 0x15000000 not decoded.
