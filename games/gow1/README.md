# God of War I

`profile.c` registers the GoW 1 identity and data path with VITART. When generated GoW 1 C/C++ is ready, select
`-DGOW_ACTIVE_GAME=GOW1`, pass it through `GOW_RECOMPILED_SOURCES`, and export
`gow1_recompiled_module` using `runtime/recompiler/module.h`. No translated module or game assets are included yet.
