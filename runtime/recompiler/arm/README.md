# ARM recompiler runtime

This is the VitaRecompiler `arc.h`, `arc_abi.h`, and `arc_runtime.c` contract used by the neighboring Android
port, adapted for PowerPC/Xenon. The Xenon build needs guest little-endian memory accessors and cannot use the
original runtime's `__int128` shift helper, so those pieces are implemented here for the 32-bit PowerPC target.

`arc_runtime_bind` binds the selected statically linked module table and guest-memory window. `arc_dispatch`
resolves indirect calls through that table. The Xenon host personality is in `runtime/xenon/arc_platform.c`.

Guest-memory reservation/mapping, imports/HLE, SVC handling, and multithreaded exclusive-access fidelity still
need implementation before running normal game code. The current host personality deliberately stops on an
unbound Vita import or SVC instead of pretending it was handled.
