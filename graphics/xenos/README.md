# Xenos backend

`renderer.c` owns Xenos GPU/display setup and the current bootstrap presentation. The next graphics milestone is
to translate VITART's Vita GXM state, render targets, textures, and shader programs into `xsdk` Xenos calls.
Shader translation and render-target compatibility still need to be proven against captured game workloads.
