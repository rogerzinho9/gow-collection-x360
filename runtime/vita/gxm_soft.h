#ifndef GOW_GXM_SOFT_H
#define GOW_GXM_SOFT_H

/* A software rasterizer for GXM draws (runtime/vita/hle_gxm.c): fetches the game's vertex streams, transforms by the
 * vertex program's matrix uniform, and fills triangles into the scene's colour surface in guest memory, sampling the
 * bound texture and blending as the fragment program says. */

#include <stdbool.h>
#include <stdint.h>

typedef struct {
	/* colour surface (guest memory, 32-bit pixels) */
	uint32_t target, target_format, target_width, target_height, target_stride;
	uint32_t clip_x0, clip_y0, clip_x1, clip_y1;
	/* viewport: x = ndc.x * xs + xo, y = ndc.y * ys + yo */
	float vp_xo, vp_xs, vp_yo, vp_ys, vp_zo, vp_zs;
	bool viewport_set;
	/* depth: a buffer of the scene's own (host floats, the target's size), cleared at sceGxmBeginScene when the scene
	 * has a depth surface; func is SceGxmDepthFunc >> 22 (0 never .. 7 always) */
	float *depth;
	uint32_t depth_w, depth_h;
	uint32_t depth_func;
	bool depth_write;
	bool fp_disabled; /* sceGxmSetFrontFragmentProgramEnable(DISABLED): depth/stencil and the visibility test only */
	bool has_depth; /* the scene has a depth surface */
	uint32_t cull;
	/* the stencil test (front, back): func | fail << 4 | depth fail << 8 | pass << 12 | read mask << 16 | write mask << 24,
	 * func and operations numbered as Xenos's (0 never .. 7 always; 0 keep .. 7 decrement, wrapping); its references */
	uint32_t stencil[2];
	uint8_t stencil_ref[2];
	bool two_sided;
	int32_t bias_factor, bias_units; /* sceGxmSetFrontDepthBias: the slope's factor and the constant, in depth units */
	/* programs and their inputs (guest addresses of hle_gxm.c's objects) */
	uint32_t vertex_program, fragment_program;
	uint32_t streams[4];
	uint32_t textures[4][4];
	uint32_t texture_palette[4];
	uint32_t vertex_uniforms, fragment_uniforms;
} GxmSoftState;

void gxm_soft_init(GxmSoftState *s);
/* starts reading the font and the game's shaders, in the background; once the program is selected */
void gxm_soft_preload(void);
/* sceGxmBeginScene: the depth buffer of the scene's depth surface (key: its data address; 0 none), cleared to
 * background unless the surface loads what the last scene left (force load) */
void gxm_soft_begin_depth(GxmSoftState *s, uint32_t key, bool load, float background);
/* primitive: SCE_GXM_PRIMITIVE_* (top bits); index_type: 0 u16, 0x01000000 u32 */
void gxm_soft_draw(GxmSoftState *s, uint32_t primitive, uint32_t index_type, uint32_t indices, uint32_t count);
/* sceGxmEndScene: what the scene still holds back (a key prompt) drawn in it */
void gxm_soft_end_scene(GxmSoftState *s);

/* palettes are set on a texture structure (sceGxmTextureSetPalette); kept beside it */
/* a scene drew into [lo, hi): cached textures read from there are decoded again */
void gxm_soft_forget_range(uint32_t lo, uint32_t hi);

/* a new frame: cached textures check their source data again (once a frame) */
void gxm_soft_new_frame(void);

void gxm_soft_set_palette(uint32_t texture, uint32_t palette);
uint32_t gxm_soft_palette_of(uint32_t texture);

#endif
