#ifndef GOW_GXM_GPU_H
#define GOW_GXM_GPU_H

/* GXM scenes drawn by Xenos (the Xbox 360's GPU) instead of the CPU rasterizer of runtime/vita/gxm_soft.c.
 *
 * The vertex work stays where it is (gxm_soft.c inspects GoW's vertex programs and transforms, skins and colours each
 * vertex on the CPU); what reaches here is a draw's triangles with their render state. Each GXM colour surface the
 * game draws into is a target in eDRAM, resolved into a GPU texture of its own at sceGxmEndScene: draws that sample a
 * surface read that texture, and sceDisplaySetFrameBuf shows it, scaled, on the 360's display. Guest memory never
 * receives the pixels.
 *
 * Every call is made from the game's threads under one lock of this module's, which also keeps the platform's own
 * presenting (graphics/xenos/renderer.c) off the GPU while the game draws. */

#include <stdbool.h>
#include <stdint.h>

/* a vertex as gxm_soft.c hands it over: x, y in target pixels times w (the viewport applied, no divide), z the window
 * depth (0..1) times w, w the clip w; colour 0xAABBGGRR (red in the low byte); texture coordinates */
/* nanoseconds since the start, for the draw path's own timing: on the console the time base read straight (49.875 MHz),
 * clock_gettime's two 64-bit divisions left out (the draw path reads the clock over a dozen times a draw) */
#include <time.h>
static inline uint64_t gow_clock_ns(void)
{
#if defined(__PPC__) && defined(__BIG_ENDIAN__)
	uint32_t hi, lo, again;
	do {
		__asm__ volatile("mftbu %0" : "=r"(hi));
		__asm__ volatile("mftb %0" : "=r"(lo));
		__asm__ volatile("mftbu %0" : "=r"(again));
	} while (hi != again);
	return ((uint64_t)hi << 32 | lo) * 8000u / 399u;
#else
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
#endif
}

typedef struct {
	float x, y, z, w;
	uint32_t rgba;
	float u, v;
} GxmGpuVertex;

typedef struct {
	uint32_t stencil, stencil_back; /* GxmSoftState's stencil words; stencil 0: no test */
	uint8_t stencil_ref, stencil_ref_back;
	bool two_sided;                 /* the back faces have theirs */
	/* the GXM texture structure's four words (address, format, size, control) and its palette; textured false: white */
	bool textured;
	uint32_t tex[4];
	uint32_t palette;
	bool clamp;
	/* the fragment program's blend info (hle_gxm.c's layout, gxm_soft.c's reading), when it has one */
	bool blend;
	uint32_t blend_info;
	/* colour mask none: depth only */
	bool depth_only;
	/* pixels whose alpha is at or under it are discarded; < 0 none */
	float alpha_ref;
	/* the colour times its alpha (textured, blended ONE, 1 - SA) */
	bool premultiply;
	/* the fragment program's kind (shaders/gxm_draw.frag's z: 0 colour times texture, 1 the models' gloss, 2 a fade) and
	 * its alpha test (w: 0 discard <= alpha_ref, 1 discard <, 2 discard >=) */
	int fkind, atest;
	/* a Bink movie frame: tex is luma, yuv_tex the two chroma planes, yuv_c yscale, crc, cbc, adj and consta */
	bool yuv;
	uint32_t yuv_tex[2][4];
	float yuv_c[20];
	bool depth_test;
	uint32_t depth_func; /* SceGxmDepthFunc >> 22, as XSDK_COMPARE_* */
	bool depth_write;
	int32_t bias_factor, bias_units; /* the depth bias (sceGxmSetFrontDepthBias), 0 none */
	uint32_t clip_x0, clip_y0, clip_x1, clip_y1;
	/* GoW's fog (gxm_gpu.c): 1 its factor, from the scene's depth (tex the depth surface; fog_c g_fogparameters, then
	 * the two samples' u offsets and their v offset); 2 a fog layer weighed by that factor (fog_tex the factor's
	 * surface, fog_c[0..1] gfogscreenoffset) */
	int fog;
	uint32_t fog_tex;
	float fog_c[8];
} GxmGpuDraw;

/* the GPU is open and presenting (renderer.c's xsdk_present_open done): width and height are the display's */
bool gxm_gpu_init(uint32_t display_width, uint32_t display_height);
/* draws go to the GPU (the first scene the game began); the platform then leaves the display alone */
bool gxm_gpu_active(void);
bool gxm_gpu_ready(void);
void gxm_gpu_lock(void);
void gxm_gpu_unlock(void);
/* before the title ends or another starts: no thread draws or presents from here on (the lock taken and kept). False
 * when a thread kept it for 3 s */
bool gxm_gpu_stop(void);

/* sceGxmBeginScene: the colour surface at target (w x h pixels), with a depth surface or not; its depth cleared to
 * background unless load (force load) and eDRAM still holds it */
void gxm_gpu_begin_scene(uint32_t target, uint32_t width, uint32_t height, uint32_t depth_key, bool load,
	float background);
void gxm_gpu_end_scene(void);
/* a triangle list: nv vertices, ni indices into them */
void gxm_gpu_draw(const GxmGpuDraw *draw, const GxmGpuVertex *vertices, uint32_t nv, const uint32_t *indices,
	uint32_t ni);
/* the language screen, presented on its own (the lock held): sel 0 English, 1 Brazilian Portuguese */
bool gxm_gpu_language_screen(int sel);
/* an Xbox button (0 A, 1 B, 2 X, 3 Y; -1 the game's grey disc) over the rectangle, in target pixels */
void gxm_gpu_button(float x0, float y0, float x1, float y1, int button, float alpha, const GxmGpuDraw *state);
/* the Xbox shoulder button (0 LB, 1 RB) over a Vita L / R key's box, in target pixels */
void gxm_gpu_key(float x0, float y0, float x1, float y1, int key, float alpha, const GxmGpuDraw *state);
/* the Xbox LT (0) or RT (1), or the sticks LS (2) and RS (3), square, centred on the box given */
void gxm_gpu_trigger(float x0, float y0, float x1, float y1, int which, float alpha, const GxmGpuDraw *state);
/* an animated prompt (the quick time events'): kind 0 a button (0 A .. 3 Y), 1 a trigger (0 LT, 1 RT), centred on cx,
 * cy, half sizes rx, ry; with the state's depth_test, at window depth z and behind what's nearer */
void gxm_gpu_icon(float cx, float cy, float rx, float ry, int kind, int which, float alpha, float z,
	const GxmGpuDraw *state);
/* the name LT (0) or RT (1) on a dark key, twice as wide as high, over the box given */
void gxm_gpu_name(float x0, float y0, float x1, float y1, int which, float alpha, const GxmGpuDraw *state);
/* "= Collection Menu" in a language (hle_sys.c's order), eight times as wide as high, over the box given */
void gxm_gpu_return_label(float x0, float y0, float x1, float y1, int language, float alpha, const GxmGpuDraw *state);
/* the controls screen's image (tools/make_xbox_ui.py) over the rectangle, in target pixels */
void gxm_gpu_controls(float x0, float y0, float x1, float y1, int language, const GxmGpuDraw *state);
/* sceDisplaySetFrameBuf: shows the surface at base (false: no scene drew it, nothing shown) */
bool gxm_gpu_present(uint32_t base, uint32_t width, uint32_t height);
/* the game's frame is drawn: what its depth surfaces hold is not the next one's */
void gxm_gpu_frame_done(void);

/* ---- the game's own vertices and indices, converted once into GPU memory and kept (checked by a hash) ---- */
typedef struct {
	uint32_t key[4];
	volatile uint32_t *data;
	uint32_t gpu, bytes;
	uint32_t hash, checked, used;
	uint32_t user; /* the caller's: an index buffer's largest index, a vertex buffer's vertex count */
	uint16_t stable; /* checks in a row that found it unchanged */
	uint16_t bones;  /* a vertex buffer's: the bones its vertices use (the highest index + 1) */
	uint32_t bone_at; /* the caller's: which attribute bones was read from, 0 not read */
	float alpha_min; /* a vertex buffer's: its vertices' lowest colour alpha (1 without colours) */
	uint32_t full;   /* the caller's: a hash of every word (checked now and then; 0 not yet taken) */
	uint8_t fresh;   /* the caller's, a vertex buffer's: frames in a row that found it rewritten (native_draw) */
	/* (bits: the whole in 64 bytes, two to a cache line; the table is searched twice a draw) */
	bool midframe : 1; /* the caller's: seen rewritten between two draws of a frame; kept as dynamic is */
	bool dynamic : 1;  /* the caller's: seen rewritten by the game; kept when the buffer is made again on the same key */
	bool live : 1;
	bool ring : 1;     /* in the vertex ring (gxm_gpu_buffer_alloc_frame): good for the frame it was made in only */
	bool idx16 : 1;    /* an index buffer's: 16-bit indices (else 32-bit) */
} GxmGpuBuf;
/* presented frames so far (buffers are checked once a frame) */
uint32_t gxm_gpu_frame(void);
GxmGpuBuf *gxm_gpu_buffer_find(const uint32_t key[4]);
/* a draw's two at once */
void gxm_gpu_buffer_find2(const uint32_t ka[4], const uint32_t kb[4], GxmGpuBuf **a, GxmGpuBuf **b);
/* memory for the buffer (replacing what the key held); the caller fills data, then gxm_gpu_buffer_written */
GxmGpuBuf *gxm_gpu_buffer_alloc(const uint32_t key[4], uint32_t bytes, uint32_t hash);
void gxm_gpu_buffer_written(GxmGpuBuf *b);
/* the same in the vertex ring, for a buffer the game rewrites every frame (no pool page of its own each time); falls
 * back to the pool when the ring has no room */
GxmGpuBuf *gxm_gpu_buffer_alloc_frame(const uint32_t key[4], uint32_t bytes, uint32_t hash);

/* a draw of cached buffers, its vertices transformed by the GPU as GoW's vertex programs do (shaders/gxm_mesh.vert) */
enum { GXM_MESH_VERTEX_BYTES = 40 }; /* position f32 x4 (w the first bone's weight when skinned), colour f16 x4, uv f32
                                      x2, bone indices u8 x4, normal s8n x4 (40 bytes: 64 with floats took the console's
                                      GPU pool) */
typedef struct {
	GxmGpuDraw st;
	uint32_t prim;           /* SceGxmPrimitiveType >> 26: 0 triangles, 3 strip, 4 fan */
	uint32_t cull;           /* hle_gxm.c's: 0 none, 1 clockwise on screen, 2 counter-clockwise */
	const GxmGpuBuf *vertices, *indices;
	uint32_t index_count;
	float rows[16];          /* the matrix, row-major */
	bool matrix, skinned, flat, premultiply;
	float ucol[4];
	float uvx[6];
	float vp[6];             /* x scale, x offset, y scale, y offset (pixels), z scale, z offset */
	const float *bones;      /* row-major 4x4 matrices when skinned, bone_count of them */
	uint32_t bone_count;
	bool lit;                /* GoW's lit programs (see shaders/gxm_mesh.vert) */
	bool vcolor_x2;          /* input.vertexcolor: rgb min(2, 2 c), a min(1, c) */
	/* light: 0 L0 direction, 1 L1 direction, 2 C0 colour, 3 C1 colour, 4 ambient, 5 material (1 absent), 6 emissive
	 * (0 absent), 7 x = the alpha's factor (specular.w, or material.w), y = the alpha's offset (emissive.w) */
	float light[32];
} GxmGpuMesh;
void gxm_gpu_draw_mesh(const GxmGpuMesh *mesh);

/* ---- the game's own shaders: the Android port's SPIR-V translations of its programs, compiled for Xenos into
 * shaders_x360.pack beside the XEX (tools/build_shader_pack.py, from the user's own copy: game data) ---- */
typedef struct GxmGpuShader GxmGpuShader;
/* the pack at path (once; false: none, the game's draws keep the emulated shaders) */
bool gxm_gpu_shader_pack_open(const char *path);
/* reads the whole pack into memory (the preload thread, gxm_soft_preload); until it's done shaders come from the file */
void gxm_gpu_shader_pack_fill(const char *path);
/* the program whose .gxp's FNV-1a 64 is hash; NULL when the pack hasn't it (or its container didn't load) */
const GxmGpuShader *gxm_gpu_shader(uint64_t hash);
/* its uniform block's registers (the default uniform buffer's words, 4 a register), 0 none */
uint32_t gxm_gpu_shader_uniform_regs(const GxmGpuShader *s);
/* room in GPU memory for the shader's uniform block, which the GPU then loads itself (PM4_LOAD_ALU_CONSTANT, as
 * vulkan4xenon's milestone 7): words * 4 bytes to write, the block's first word at *skip (the words before it and
 * after the block, padding to whole groups of 4 registers, written as zeros). NULL: the block shares a group of 4 with
 * the shader's literals or viewport constants, or the ring had no room; the caller passes the floats instead. regs: only
 * the block's first so many registers, the ones the draw reads (0: all); *load_regs is then GxmGpuNative's vu_regs */
volatile uint32_t *gxm_gpu_uniform_space(const GxmGpuShader *s, uint32_t regs, uint32_t *gpu_address, uint32_t *skip,
	uint32_t *words, uint32_t *load_regs);
/* its sampler for texture unit unit, false none */
bool gxm_gpu_shader_samples(const GxmGpuShader *s, unsigned unit);
typedef struct {
	uint32_t usage, usage_index, format, stream, offset; /* as XsdkVertexElement's */
} GxmGpuAttr;
typedef struct {
	GxmGpuDraw st;                 /* blend, depth, scissor, bias (the textures below, not st's) */
	const GxmGpuShader *vs, *ps;
	uint32_t prim, cull;           /* as GxmGpuMesh's */
	const GxmGpuBuf *streams[4];   /* the game's vertex streams, copied word for word (each word's bytes swapped) */
	uint32_t strides[4], nstreams;
	const GxmGpuAttr *attrs;
	uint32_t nattrs, layout_key;   /* the key: a hash of the attributes and strides (one copy of the shader for each) */
	const GxmGpuBuf *indices;
	uint32_t index_count;
	const float *vu, *fu;          /* the default uniform buffers' words as floats, uniform_regs * 4 of them */
	uint32_t vu_gpu, fu_gpu;       /* or, when not 0, where gxm_gpu_uniform_space put them for the GPU to load */
	uint32_t vu_regs, fu_regs;     /* and how many registers, whole groups of 4 */
	uint32_t tex[4][4], palette[4];
	bool clamp[4];
	bool solid;              /* a solid mesh: tex[0]'s alpha, if hardly any of it is near 0, is gloss and read as 1 */
	float vp[6];                   /* as GxmGpuMesh's */
} GxmGpuNative;
/* false: not drawn (a texture is a render target's, or the vertex shader didn't take the layout): the caller draws it
 * its own way */
bool gxm_gpu_draw_native(const GxmGpuNative *n);
/* whether the pixel shader reads a surface the game draws into (gxm_gpu_draw_native leaves those draws to the emulated
 * path): asked before the vertices are made for it */
bool gxm_gpu_reads_target(const GxmGpuShader *ps, uint32_t textures[][4]);

/* from gxm_soft.c: a texture decoded to 0xAABBGGRR (red low), w x h; and the hash that tells it changed */
bool gxm_soft_decode_texture(const uint32_t tex[4], uint32_t palette, uint32_t *rgba);
bool gxm_soft_decode_texture_bg(const uint32_t tex[4], uint32_t palette, uint32_t *rgba);
bool gxm_soft_hd_present(void);
/* a replacement for the texture from the game folder's texture packs (tools/make_texpack.py: xbox_font_gow1.bin and
 * the like), keyed as the Android port's packs; its texels 0xAABBGGRR, w x h; false: none */
bool gxm_soft_texture_pack(const uint32_t tex[4], const uint32_t **rgba, uint32_t *w, uint32_t *h);
uint32_t gxm_soft_texture_hash(const uint32_t tex[4], uint32_t palette);
/* an eighth of that sample (part 0 to 7); 0: not to be looked at in parts */
uint32_t gxm_soft_texture_part(const uint32_t tex[4], uint32_t palette, uint32_t part);
/* from gxm_soft.c: the Android port's HD texture for tex (hd_<game>.pack), DXT5 levels from the first at most cap a
 * side, w x h, levels; malloc'd (the caller frees it), NULL none. orig: tex decoded (0xAABBGGRR), for the alpha */
uint8_t *gxm_soft_hd_texture(const uint32_t tex[4], uint32_t palette, const uint32_t *orig, uint32_t cap, uint32_t *w,
	uint32_t *h, uint32_t *levels);
/* k: the movie's constants (yscale, crc, cbc, adj, consta): rgba is its colour; 0: the planes packed (r y, g cr, b cb) */
bool gxm_soft_decode_yuv(const uint32_t y[4], const uint32_t cr[4], const uint32_t cb[4], const float k[20],
	uint32_t *rgba);
/* from gxm_soft.c: an Xbox button image, size x size, 0xAABBGGRR */
void gxm_soft_button_image(int button, uint32_t *rgba, int size);
/* from gxm_soft.c: its time per frame, by step */
void gxm_soft_stats(char *out, unsigned size, double frames);
/* from gxm_soft.c: the debug tool's modes (each a gpu_debug value with a name), the one picked on the pad, and the
 * draw path's counters for the overlay */
int gxm_soft_debug_mode_count(void);
int gxm_soft_debug_mode(void);
const char *gxm_soft_debug_mode_name(int i);
void gxm_soft_debug_select(int i);
void gxm_soft_counters(uint64_t *draw_ns, uint64_t *draws, uint64_t *native);

/* ---- the debug tool on the console (platform/xbox360/adaptation.c's pad: Back + LB shows it, Back + RB / Back + X the
 * next / previous mode): frame rate and times, where a frame's time goes, the draws, the mode; a line a second in the
 * log while it shows ---- */

#endif
