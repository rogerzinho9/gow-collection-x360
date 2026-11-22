# God of War II

`profile.c` registers the GoW 2 identity and data path with VITART. When generated GoW 2 C/C++ is ready, select
`-DGOW_ACTIVE_GAME=GOW2`, pass it through `GOW_RECOMPILED_SOURCES`, and export
`gow2_recompiled_module` using `runtime/recompiler/module.h`. No translated module or game assets are included yet.
