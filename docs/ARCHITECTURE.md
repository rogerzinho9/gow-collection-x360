# Xbox 360 port architecture

```text
Vita game assets + VitaRecompiler output
                  |
                  v
       recompiled C / C++ (static link)
                  |
                  v
               VITART
                  |
           +------+------+
           |             |
        GoW 1          GoW 2
           |             |
           +------+------+
                  |
      Xbox 360 adaptation layer
           +------+------+
           |             |
     Xenos graphics   Xenon CPU
           |             |
           +------+------+
                  |
               GOW.XEX
```

## Ownership

- `recompiled/` contains generated Vita game translation units. `runtime/recompiler/module.h` is the
  static-link descriptor expected by this Xbox executable.
- `runtime/vitart/` owns the Vita runtime lifecycle and selects the current game profile.
- `games/gow1/` and `games/gow2/` supply independent metadata and translated module descriptors.
- `platform/xbox360/` adapts controller and title lifecycle to Xbox 360 services.
- `graphics/xenos/` owns presentation and will receive the GXM-to-Xenos renderer.
- `runtime/xenon/` owns the PowerPC/Xenon translated-function call boundary.

The ARM runtime and ABI are now present in `runtime/recompiler/arm/` and compile for the Xbox PowerPC
toolchain. Xenon-bound indirect dispatch uses the selected module's `arc_func_table`. The current Xbox target
still lacks game translation units, guest-memory mapping, Vita HLE/import services, and the GXM/NGS backends;
the Android window, Vulkan/D3D, audio, filesystem, and threading services are host-specific and are not reused.

## Selecting a game and linking generated code

The build defaults to GoW 1. Select GoW 2 with `-DGOW_ACTIVE_GAME=GOW2`. To link generated output,
pass its generated game C/C++ files using `-DGOW_RECOMPILED_SOURCES="path/to/module.c;path/to/support.cpp"`.
The adapter exposes VitaRecompiler's generated table and entry. Bind a guest-memory window and call a selected
address through `gow_vitart_call_function`; startup does not invoke the game's process entry by default. Until
guest memory and HLE are ready, only functions that do not touch guest memory or invoke Vita imports/SVCs are safe.
