# VITART runtime boundary

`vitart.c` initializes the selected game profile and exposes an explicit translated-function call through
`runtime/xenon/cpu.c`. Startup does not run the game's ELF entry automatically: that needs mapped guest memory and
working Vita imports first. Bind the memory window with `gow_vitart_bind_guest_memory`, then call a chosen translated
address with `gow_vitart_call_function`. Game metadata stays in `games/gow1/` and `games/gow2/`; Xbox services stay
behind `platform/xbox360/` and the Xenos graphics backend.

This is currently a lifecycle seam, not the full Vita runtime. Guest memory, module imports/exports, HLE services,
threading, Vita filesystem calls, NGS audio, and GXM command translation are not implemented here yet. The existing
Android VITART code is a reference for behavior; its host services and `arc_abi.h` ABI need an explicit adapter before
its generated modules can be linked into this title.
