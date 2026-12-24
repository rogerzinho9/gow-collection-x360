#include "gxm_soft.h"
#if defined(__ALTIVEC__)
#include <altivec.h>
#undef vector
#undef pixel
#undef bool
#define bool _Bool
#endif

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#if defined(__PPC__) || defined(__powerpc__)
#include "xsdk/thread.h"
#endif
#include <stdlib.h>

#include "vita_runtime.h"
#include "../../memory/guest_memory.h"
#include "xsdk/log.h"
#ifdef GOW_GPU
#include "../../graphics/xenos/gxm_gpu.h"
#ifdef GOW_GPU
#include "xsdk/shader.h"
#endif
#define GPU_ON() gxm_gpu_ready()
#else
#define GPU_ON() false
#endif
/* the PlayStation buttons drawn as the Xbox ones: by the GPU, or by the CPU in the tests on a PC (soft_ui.inc) */
#if defined(GOW_GPU)
#define UI_XBOX 1
#define UI_ON() GPU_ON()
#elif defined(GOW_SOFT_UI)
#define UI_XBOX 1
#define UI_ON() true
#endif

/* ---- palettes beside texture structures ---- */
#define MAX_PALETTES 1024u /* (a texture's place comes from its address; it was looked for in a row, at every texture set) */
static struct {
	uint32_t texture, palette;
} g_palettes[MAX_PALETTES];

static uint32_t palette_slot(uint32_t texture)
{
	uint32_t i = (texture >> 2) * 2654435761u >> 22;
	for (uint32_t n = 0; n < MAX_PALETTES && g_palettes[i].texture && g_palettes[i].texture != texture; ++n)
		i = (i + 1u) % MAX_PALETTES;
	return i;
}

void gxm_soft_set_palette(uint32_t texture, uint32_t palette)
{
	uint32_t i = palette_slot(texture);
	if (texture && (!g_palettes[i].texture || g_palettes[i].texture == texture)) {
		g_palettes[i].palette = palette;
		__atomic_store_n(&g_palettes[i].texture, texture, __ATOMIC_RELEASE);
	}
}

uint32_t gxm_soft_palette_of(uint32_t texture)
{
	uint32_t i = palette_slot(texture);
	return g_palettes[i].texture == texture ? g_palettes[i].palette : 0;
}

/* one host depth buffer per depth surface, kept across scenes (a frame is drawn in several) */
static struct {
	uint32_t key, w, h;
	float *z;
} g_depths[8];

void gxm_soft_begin_depth(GxmSoftState *s, uint32_t key, bool load, float background)
{
	s->depth_w = s->depth_h = 0;
	s->depth = 0;
	s->has_depth = key != 0;
	if (!key || !s->target || !s->target_width || !s->target_height)
		return;
	if (GPU_ON())
		return; /* the depth is eDRAM's (graphics/xenos/gxm_gpu.c) */
	int slot = -1;
	for (int i = 0; i < 8 && slot < 0; ++i)
		if (g_depths[i].key == key)
			slot = i;
	for (int i = 0; i < 8 && slot < 0; ++i)
		if (!g_depths[i].key)
			slot = i;
	if (slot < 0)
		slot = 0;
	uint32_t n = s->target_width * s->target_height;
	bool fresh = g_depths[slot].key != key || g_depths[slot].w != s->target_width || g_depths[slot].h != s->target_height;
	if (fresh) {
		free(g_depths[slot].z);
		g_depths[slot].z = malloc((size_t)n * sizeof(float));
		g_depths[slot].key = g_depths[slot].z ? key : 0;
		g_depths[slot].w = s->target_width;
		g_depths[slot].h = s->target_height;
		if (!g_depths[slot].z)
			return;
	}
	if (fresh || !load)
		for (uint32_t i = 0; i < n; ++i)
			g_depths[slot].z[i] = background;
	s->depth = g_depths[slot].z;
	s->depth_w = s->target_width;
	s->depth_h = s->target_height;
}

void gxm_soft_init(GxmSoftState *s)
{
	memset(s, 0, sizeof *s);
	s->depth_func = 7; /* ALWAYS, writes on: the context's defaults */
	s->depth_write = true;
	s->stencil[0] = s->stencil[1] = 0xFFFF0007u; /* always, keep */
}

static inline bool depth_pass(uint32_t func, float z, float d)
{
	switch (func) {
	case 0: return false;
	case 1: return z < d;
	case 2: return z == d;
	case 3: return z <= d;
	case 4: return z > d;
	case 5: return z != d;
	case 6: return z >= d;
	default: return true;
	}
}

static float f32_of(uint32_t bits)
{
	float f;
	memcpy(&f, &bits, 4);
	return f;
}

static float f16_of(uint16_t h)
{
	uint32_t sign = (uint32_t)(h >> 15) << 31, exp = (h >> 10) & 31u, man = h & 0x3FFu, bits;
	if (exp == 0) {
		if (!man)
			bits = sign;
		else {
			exp = 127 - 15 + 1;
			while (!(man & 0x400u)) {
				man <<= 1;
				exp--;
			}
			bits = sign | (exp << 23) | ((man & 0x3FFu) << 13);
		}
	} else if (exp == 31) {
		bits = sign | 0x7F800000u | (man << 13);
	} else {
		bits = sign | ((exp - 15 + 127) << 23) | (man << 13);
	}
	return f32_of(bits);
}

/* ---- programs: what the rasterizer needs to know of them ---- */
static void param_name(uint32_t param, char *out, size_t size)
{
	uint32_t a = param + RD32(param);
	size_t n = 0;
	for (; n + 1 < size; ++n) {
		uint8_t ch = RD8(a + (uint32_t)n);
		if (!ch)
			break;
		out[n] = (char)(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
	}
	out[n] = 0;
}

typedef struct {
	int pos_reg, color_reg, uv_reg;  /* attribute resource indices, -1 absent */
	int matrix, color_uniform;       /* uniform resource indices (in 32-bit words), -1 absent */
	bool textured;
	int alpha_test;                  /* fragment uniform resource index, -1 absent */
	int frag_color, frag_alpha;      /* fragment uniforms: a constant colour (vec4) or alpha (x), -1 absent */
	bool skinned;                    /* bone matrices (GoW's posandweight/indices/g_transforms) */
	bool fog;                        /* a fragment program reading GoW's fog buffer (sfogsampler) */
	int nparams;                     /* parameters the program declares */
	int bones;                       /* g_transforms: 4x4 bone matrices, row-vector convention (v' = v B) */
	int bone_idx_reg;                /* indices attribute: bone numbers (two used; posandweight.w weighs the first) */
	int uv_xform;                    /* g_uvtransform: two rows of three, u' = row . (u, v, 1) */
	int yuv[5];                      /* Bink's movie program: yscale, crc, cbc, adj, consta (resource + 1; 0 absent) */
	bool model;                      /* a model's vertex program (posandweight or normal attributes) */
	int normal_reg;                  /* the normal attribute */
	int light_dir, light_color, ambient; /* GoW's lighting uniforms (words; the first light of the arrays) */
	int material, emissive, specular;    /* g_materialcolor, g_emissive, g_specular (words), -1 absent */
	int vcolor_x2;                       /* 1: input.vertexcolor, which GoW's programs take as min(2, 2 c.rgb),
	                                      * min(1, c.a) (the PS2's scale in a normalized byte) */
	int light_count;                     /* lights in g_lightdir / g_lightcolor (arrays of vec3, 4 words apart) */
	bool vcolor_k1;                      /* input.vertexcolor taken at 1x, not doubled (vcolor_k1.inc) */
	/* GoW's fog (gxm_gpu.c): the factor pass's g_fogparameters and g_resolveparameterswidth / height, a layer's
	 * gfogscreenoffset (words, -1 absent); a fragment program sampling the depth (sdepthsampler) */
	int fog_params, resolve_w, resolve_h, fog_offset;
	bool depth_sampler;
	/* a fragment program's kind and alpha test (fp_kinds.inc; shaders/gxm_draw.frag's z and w) */
	int fkind, ftest;
	/* God of War II's passes over the whole picture (uniforms_of): 1 Downsample's and Bloom's g_ColorScale (a float2),
	 * 2 CameraFilter's g_ColorMod, 3 FSWarp's g_Parameters; 4 ShadowVolume's g_transform (a 4x4); its word */
	int post, post_reg;
} ProgramInfo;

#include "vcolor_k1.inc"
#include "fp_kinds.inc"

static uint64_t gxp_fnv(uint32_t gxp)
{
	uint64_t h = 0xCBF29CE484222325ull;
	for (uint32_t i = 0, size = RD32(gxp + 8); i < size && i < (1u << 20); ++i)
		h = (h ^ RD8(gxp + i)) * 0x100000001B3ull;
	return h;
}

/* a fragment program's kind and alpha test from fp_kinds.inc (0, 0 if not there) */
static void fp_kind_of(uint32_t gxp, ProgramInfo *pi)
{
	uint64_t h = gxp_fnv(gxp);
	size_t lo = 0, hi = sizeof g_fp_kinds / sizeof g_fp_kinds[0];
	while (lo < hi) {
		size_t mid = (lo + hi) / 2;
		if (g_fp_kinds[mid].h < h)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo < sizeof g_fp_kinds / sizeof g_fp_kinds[0] && g_fp_kinds[lo].h == h) {
		pi->fkind = g_fp_kinds[lo].kind;
		pi->ftest = g_fp_kinds[lo].test;
	}
}

static bool vcolor_k1_of(uint32_t gxp)
{
	uint64_t h = gxp_fnv(gxp);
	size_t lo = 0, hi = sizeof g_vcolor_k1 / sizeof g_vcolor_k1[0];
	while (lo < hi) {
		size_t mid = (lo + hi) / 2;
		if (g_vcolor_k1[mid] < h)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo < sizeof g_vcolor_k1 / sizeof g_vcolor_k1[0] && g_vcolor_k1[lo] == h;
}

static void inspect(uint32_t gxp, ProgramInfo *pi, bool fragment)
{
	if (!gxp || RD32(gxp) != 0x00505847u)
		return;
	uint32_t n = RD32(gxp + 0x24), base = gxp + 0x28 + RD32(gxp + 0x28);
	char name[64];
	pi->nparams = (int)n;
	for (uint32_t i = 0; i < n; ++i) {
		uint32_t p = base + 16u * i;
		uint32_t category = RD16(p + 4) & 15u, array = RD32(p + 8), res = RD32(p + 12);
		param_name(p, name, sizeof name);
#ifdef GOW_GXM_TRACE
		if (getenv("GOW_TRACE_PARAMS"))
			fprintf(stderr, "param %08X %s %s cat %u flags %04X array %08X res %u\n", (unsigned)base, fragment ? "fp" : "vp", name,
				(unsigned)category, (unsigned)RD16(p + 4), (unsigned)array, (unsigned)res);
#endif
		if (fragment && category == 1) {
			static const char *const yuv[5] = {"yscale", "crc", "cbc", "adj", "consta"};
			bool hit = false;
			for (int k = 0; k < 5; ++k)
				if (!strcmp(name, yuv[k])) {
					pi->yuv[k] = (int)res + 1;
					hit = true;
				}
			if (hit)
				continue;
		}
		if (!fragment && category == 1 && (strstr(name, "fogparameters") || strstr(name, "resolveparameters") ||
				strstr(name, "fogscreenoffset"))) {
			if (strstr(name, "fogparameters"))
				pi->fog_params = (int)res;
			else if (strstr(name, "fogscreenoffset"))
				pi->fog_offset = (int)res;
			else if (strstr(name, "width"))
				pi->resolve_w = (int)res;
			else
				pi->resolve_h = (int)res;
			continue;
		}
		if (!fragment && category == 1) {
			const uint32_t comps = RD16(p + 4) >> 8 & 15u;
			const int post = !strcmp(name, "g_colorscale") && comps == 2u ? 1 : !strcmp(name, "g_colormod") && comps == 4u ? 2 :
				!strcmp(name, "g_parameters") && comps == 4u ? 3 : !strcmp(name, "g_transform") ? 4 : 0;
			if (post) {
				pi->post = post;
				pi->post_reg = (int)res;
				continue;
			}
		}
		if (fragment && category == 2 && strstr(name, "depthsampler"))
			pi->depth_sampler = true;
		if (!fragment && (strstr(name, "transforms") || strstr(name, "indices") || strstr(name, "andweight")))
			pi->skinned = true;
		if (!fragment && category == 0 && (strstr(name, "andweight") || strstr(name, "normal")))
			pi->model = true;
		if (!fragment && category == 0 && strstr(name, "normal")) {
			pi->normal_reg = (int)res;
			continue;
		}
		if (!fragment && category == 0 && strstr(name, "vertexcolor"))
			pi->vcolor_x2 = 1;
		if (!fragment && category == 1 && strstr(name, "g_materialcolor"))
			pi->material = (int)res; /* also the colour uniform below (2D programs: the colour itself) */
		if (!fragment && category == 1 && strstr(name, "g_emissive")) {
			pi->emissive = (int)res;
			continue;
		}
		if (!fragment && category == 1 && strstr(name, "g_specular")) {
			pi->specular = (int)res;
			continue;
		}
		if (!fragment && category == 1 && strstr(name, "g_lightdir")) {
			pi->light_dir = (int)res;
			pi->light_count = (int)(array ? array : 1);
		}
		if (!fragment && category == 1 && strstr(name, "g_lightcolor")) {
			pi->light_color = (int)res;
			continue;
		}
		if (!fragment && category == 1 && strstr(name, "g_ambient")) {
			pi->ambient = (int)res;
			continue;
		}
		if (!fragment && category == 1 && strstr(name, "g_transforms"))
			pi->bones = (int)res;
		if (!fragment && category == 1 && strstr(name, "uvtransform"))
			pi->uv_xform = (int)res;
		if (!fragment && category == 0 && strstr(name, "indices")) {
			pi->bone_idx_reg = (int)res;
			continue;
		}
		if (!fragment && category == 1 && (strstr(name, "uvtransform") || strstr(name, "g_transforms")))
			continue;
		if (!fragment && category == 1 && strstr(name, "alphatest")) {
			pi->alpha_test = (int)res; /* gps_alphatest: the PS2's alpha test, for the fragment program */
			continue;
		}
		if (!fragment && category == 0) {
			if (strstr(name, "pos") && pi->pos_reg < 0)
				pi->pos_reg = (int)res;
			else if (strstr(name, "color") && pi->color_reg < 0)
				pi->color_reg = (int)res;
			else if ((strstr(name, "uv") || strstr(name, "tex")) && pi->uv_reg < 0)
				pi->uv_reg = (int)res;
		} else if (!fragment && category == 1) {
			if (array == 4 && pi->matrix < 0 && (strstr(name, "proj") || strstr(name, "mvp") || strstr(name, "view")))
				pi->matrix = (int)res;
			else if (array == 1 && strstr(name, "color") && pi->color_uniform < 0)
				pi->color_uniform = (int)res;
		} else if (fragment && category == 2) {
			if (strstr(name, "fog"))
				pi->fog = true;
			else
				pi->textured = true;
		} else if (category == 1 && strstr(name, "alphatest")) {
			pi->alpha_test = (int)res; /* the fragment program's; or the vertex program's gps_alphatest */
		} else if (fragment && category == 1 && strstr(name, "color") && !strstr(name, "fog") &&
			pi->frag_color < 0) {
			pi->frag_color = (int)res;
		} else if (fragment && category == 1 && strstr(name, "alpha") && pi->frag_alpha < 0) {
			pi->frag_alpha = (int)res;
		}
	}
	if (!fragment && pi->vcolor_x2)
		pi->vcolor_k1 = vcolor_k1_of(gxp);
	if (fragment)
		fp_kind_of(gxp, pi);
}

/* inspecting a program reads its parameter names: done once per program, kept by address */
#define INSPECT_CACHE 256
static struct {
	uint32_t gxp;
	bool fragment;
	ProgramInfo pi;
} g_inspected[INSPECT_CACHE];

static void inspect_cached(uint32_t gxp, ProgramInfo *pi, bool fragment)
{
	static const ProgramInfo none = {-1, -1, -1, -1, -1, false, -1, -1, -1, false, false, 0, -1, -1, -1, {0, 0, 0, 0, 0}, false, -1, -1, -1, -1, -1, -1, -1, 0, 0, false, -1, -1, -1, -1, false, 0, 0, 0, 0};
	uint32_t slot = ((gxp >> 4) * 2654435761u) % INSPECT_CACHE;
	for (uint32_t i = 0; i < INSPECT_CACHE; ++i) {
		uint32_t k = (slot + i) % INSPECT_CACHE;
		if (g_inspected[k].gxp == gxp && g_inspected[k].fragment == fragment) {
			*pi = g_inspected[k].pi;
			return;
		}
		if (!g_inspected[k].gxp) {
			*pi = none;
			inspect(gxp, pi, fragment);
			if (gxp) {
				g_inspected[k].gxp = gxp;
				g_inspected[k].fragment = fragment;
				g_inspected[k].pi = *pi;
			}
			return;
		}
	}
	*pi = none;
	inspect(gxp, pi, fragment);
}

/* the title-safe shift of the draw (safe_area): added to the viewport's origin on every path */
static float g_safe_dx, g_safe_dy;

/* ---- vertex fetch ---- */
typedef struct {
	float x, y, z, w;   /* clip space, then screen */
	float r, g, b, a;
	float u, v;
	float X, Y, Z;      /* the GPU's: x, y (pixels) and the window depth, each times w (no divide) */
} Vtx;

/* attribute formats (SceGxmAttributeFormat): u8 s8 u16 s16 u8n s8n u16n s16n f16 f32 */
static void fetch(uint32_t a, uint32_t format, uint32_t comps, float out[4])
{
	out[0] = out[1] = out[2] = 0.f;
	out[3] = 1.f;
	for (uint32_t i = 0; i < comps && i < 4; ++i) {
		switch (format) {
		case 0: out[i] = (float)RD8(a + i); break;
		case 1: out[i] = (float)(int8_t)RD8(a + i); break;
		case 2: out[i] = (float)RD16(a + 2 * i); break;
		case 3: out[i] = (float)(int16_t)RD16(a + 2 * i); break;
		case 4: out[i] = RD8(a + i) / 255.f; break;
		case 5: out[i] = fmaxf((float)(int8_t)RD8(a + i) / 127.f, -1.f); break;
		case 6: out[i] = RD16(a + 2 * i) / 65535.f; break;
		case 7: out[i] = fmaxf((float)(int16_t)RD16(a + 2 * i) / 32767.f, -1.f); break;
		case 8: out[i] = f16_of(RD16(a + 2 * i)); break;
		default: out[i] = f32_of(RD32(a + 4 * i)); break;
		}
	}
}

static bool attr_of(uint32_t vp, int reg, uint32_t *stream, uint32_t *offset, uint32_t *format, uint32_t *comps)
{
	if (reg < 0)
		return false;
	uint32_t n = RD32(vp + 4);
	for (uint32_t i = 0; i < n; ++i) {
		uint32_t a = vp + 16 + i * 8u;
		if (RD16(a + 6) == (uint32_t)reg) {
			*stream = RD16(a);
			*offset = RD16(a + 2);
			*format = RD8(a + 4);
			*comps = RD8(a + 5);
			return true;
		}
	}
	return false;
}

/* ---- textures ---- */
static uint32_t tile_index(uint32_t x, uint32_t y, uint32_t w)
{
	/* 32x32-texel tiles, row-major inside and across */
	uint32_t tiles_x = (w + 31u) / 32u;
	return ((y / 32u) * tiles_x + x / 32u) * 1024u + (y % 32u) * 32u + (x % 32u);
}

/* swizzled textures: Morton (Z) order over the power-of-two padded size; y takes the even bits, x the odd ones, over
 * the smaller side, and the larger side's remaining bits pick square blocks laid one after another */
static uint32_t pow2_up(uint32_t v)
{
	uint32_t p = 1;
	while (p < v)
		p <<= 1;
	return p;
}

static uint32_t swizzle_index(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
	uint32_t pw = pow2_up(w), ph = pow2_up(h), m = pw < ph ? pw : ph, i = 0;
	for (uint32_t bit = 0; (1u << bit) < m; ++bit)
		i |= ((y >> bit) & 1u) << (2 * bit) | ((x >> bit) & 1u) << (2 * bit + 1);
	uint32_t blk = pw > ph ? x / m : y / m;
	return blk * m * m + i;
}

static uint32_t rgba_from(uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t swizzle)
{
	/* pack as R | G<<8 | B<<16 | A<<24 from four components in memory order (byte 0 first) */
	switch (swizzle) {
	case 0x0: return x | y << 8 | z << 16 | w << 24;          /* ABGR: R G B A in memory */
	case 0x1: return z | y << 8 | x << 16 | w << 24;          /* ARGB: B G R A */
	case 0x2: return w | z << 8 | y << 16 | x << 24;          /* RGBA: A B G R */
	case 0x3: return y | z << 8 | w << 16 | x << 24;          /* BGRA: A R G B */
	case 0x4: return x | y << 8 | z << 16 | 0xFFu << 24;      /* 1BGR */
	case 0x5: return z | y << 8 | x << 16 | 0xFFu << 24;      /* 1RGB */
	default: return x | y << 8 | z << 16 | w << 24;
	}
}

static uint32_t dxt_color(uint32_t block, int i, bool alpha1)
{
	uint16_t c0 = (uint16_t)RD16(block), c1 = (uint16_t)RD16(block + 2);
	uint32_t bits = RD32(block + 4), idx = (bits >> (2 * i)) & 3u;
	uint32_t r0 = (c0 >> 11) * 255u / 31u, g0 = ((c0 >> 5) & 63u) * 255u / 63u, b0 = (c0 & 31u) * 255u / 31u;
	uint32_t r1 = (c1 >> 11) * 255u / 31u, g1 = ((c1 >> 5) & 63u) * 255u / 63u, b1 = (c1 & 31u) * 255u / 31u;
	uint32_t r, g, b, a = 255;
	if (idx == 0) { r = r0; g = g0; b = b0; }
	else if (idx == 1) { r = r1; g = g1; b = b1; }
	else if (c0 > c1 || !alpha1) {
		uint32_t k0 = idx == 2 ? 2 : 1, k1 = 3 - k0;
		r = (k0 * r0 + k1 * r1) / 3; g = (k0 * g0 + k1 * g1) / 3; b = (k0 * b0 + k1 * b1) / 3;
	} else if (idx == 2) {
		r = (r0 + r1) / 2; g = (g0 + g1) / 2; b = (b0 + b1) / 2;
	} else {
		r = g = b = 0; a = 0;
	}
	return r | g << 8 | b << 16 | a << 24;
}

static uint32_t texel(const uint32_t tex[4], uint32_t palette, uint32_t x, uint32_t y)
{
	uint32_t data = tex[0], format = tex[1], w = tex[2] & 0xFFFFu, h = tex[2] >> 16;
	uint32_t stride = tex[3] & 0xFFFFu, flags = tex[3] >> 16;
	if (!w || !h || !data)
		return 0xFFFFFFFFu;
	x %= w;
	y %= h;
	uint32_t base = format & 0xFF000000u, swizzle = (format >> 12) & 0xFu;
	bool swizzled = (flags & 8u) != 0;
	bool tiled = (flags & 1u) != 0 || swizzled;
	uint32_t aligned_w = (w + 7u) & ~7u;
	uint32_t i = swizzled ? swizzle_index(x, y, w, h) : tiled ? tile_index(x, y, aligned_w) : 0;
	switch (base) {
	case 0x0C000000u: { /* U8U8U8U8 */
		uint32_t a = data + (tiled ? i * 4u : (stride ? y * stride : y * aligned_w * 4u) + x * 4u);
		return rgba_from(RD8(a), RD8(a + 1), RD8(a + 2), RD8(a + 3), swizzle);
	}
	case 0x95000000u: /* P8 */
	case 0x94000000u: { /* P4 */
		uint32_t idx;
		if (base == 0x95000000u) {
			idx = RD8(data + (tiled ? i : (stride ? y * stride : y * aligned_w) + x));
		} else {
			uint32_t t = tiled ? i : (stride ? y * stride * 2u : y * aligned_w) + x;
			uint8_t b = RD8(data + t / 2u);
			idx = (t & 1u) ? b >> 4 : b & 15u;
		}
		if (!palette)
			return idx * 0x01010101u;
		uint32_t p = palette + idx * 4u;
		return rgba_from(RD8(p), RD8(p + 1), RD8(p + 2), RD8(p + 3), swizzle);
	}
	case 0x05000000u: { /* U5U6U5 */
		uint32_t v = RD16(data + (tiled ? i * 2u : (stride ? y * stride : y * aligned_w * 2u) + x * 2u));
		uint32_t r = (v >> 11) * 255u / 31u, g = ((v >> 5) & 63u) * 255u / 63u, b = (v & 31u) * 255u / 31u;
		return (swizzle & 1u) ? (b | g << 8 | r << 16 | 0xFF000000u) : (r | g << 8 | b << 16 | 0xFF000000u);
	}
	case 0x01000000u: { /* U4U4U4U4 */
		uint32_t v = RD16(data + (tiled ? i * 2u : (stride ? y * stride : y * aligned_w * 2u) + x * 2u));
		uint32_t c0 = (v & 15u) * 17u, c1 = ((v >> 4) & 15u) * 17u, c2 = ((v >> 8) & 15u) * 17u, c3 = (v >> 12) * 17u;
		return rgba_from(c0, c1, c2, c3, swizzle);
	}
	case 0x00000000u: { /* U8 */
		uint32_t v = RD8(data + (tiled ? i : (stride ? y * stride : y * aligned_w) + x));
		return swizzle == 0x1 ? 0x00FFFFFFu | v << 24 : v * 0x00010101u | 0xFF000000u;
	}
	case 0x85000000u: /* UBC1 */
	case 0x86000000u: /* UBC2 */
	case 0x87000000u: { /* UBC3 */
		uint32_t bytes = base == 0x85000000u ? 8u : 16u, bx = x / 4u, by = y / 4u, bw = (w + 3u) / 4u;
		uint32_t block = data + (swizzled ? swizzle_index(bx, by, bw, (h + 3u) / 4u) : by * bw + bx) * bytes;
		int k = (int)((y % 4u) * 4u + x % 4u);
		uint32_t col = dxt_color(base == 0x85000000u ? block : block + 8u, k, base == 0x85000000u);
		if (base == 0x86000000u) {
			uint64_t ab = RD64(block);
			col = (col & 0x00FFFFFFu) | (uint32_t)(((ab >> (4 * k)) & 15u) * 17u) << 24;
		} else if (base == 0x87000000u) {
			uint32_t a0 = RD8(block), a1 = RD8(block + 1);
			uint64_t bits = RD64(block) >> 16;
			uint32_t ai = (uint32_t)(bits >> (3 * k)) & 7u, a;
			if (ai == 0) a = a0;
			else if (ai == 1) a = a1;
			else if (a0 > a1) a = ((8 - ai) * a0 + (ai - 1) * a1) / 7;
			else if (ai < 6) a = ((6 - ai) * a0 + (ai - 1) * a1) / 5;
			else a = ai == 6 ? 0 : 255;
			col = (col & 0x00FFFFFFu) | a << 24;
		}
		return col;
	}
	default: {
		static uint32_t said[16];
		bool seen = false;
		for (int k = 0; k < 16; ++k)
			if (said[k] == format) seen = true;
		if (!seen) {
			for (int k = 0; k < 16; ++k)
				if (!said[k]) { said[k] = format; break; }
			xsdk_log_write("vita: GXM: texture format 0x%08X not decoded (drawn white)", (unsigned)format);
		}
		return 0xFFFFFFFFu;
	}
	}
}

/* decoded textures: each (data, format, size, stride, palette) decoded once to host RGBA8 (R in the low byte) */
#include <stdlib.h>
#define TEX_CACHE 48
static struct {
	uint32_t key[5];
	uint32_t *rgba;
	uint32_t w, h;
	uint64_t used;
	uint32_t hash, frame; /* a sampled hash of the source data, checked once a frame */
} g_tex_cache[TEX_CACHE];
static uint32_t g_frame = 1;

void gxm_soft_new_frame(void) { ++g_frame; }

/* the source bytes of a texture (padded as laid out), for the content check */
static uint32_t tex_bytes(const uint32_t tex[4])
{
	uint32_t w = tex[2] & 0xFFFFu, h = tex[2] >> 16, base = tex[1] & 0xFF000000u, flags = tex[3] >> 16;
	uint32_t stride = tex[3] & 0xFFFFu;
	if (flags & 8u) {
		w = pow2_up(w);
		h = pow2_up(h);
	} else if (flags & 1u) {
		w = (w + 31u) & ~31u;
		h = (h + 31u) & ~31u;
	} else {
		w = (w + 7u) & ~7u;
	}
	uint32_t bpp;
	switch (base) {
	case 0x85000000u: case 0x94000000u: bpp = 4; break;
	case 0x86000000u: case 0x87000000u: case 0x95000000u: case 0x00000000u: bpp = 8; break;
	case 0x01000000u: case 0x02000000u: case 0x05000000u: bpp = 16; break;
	default: bpp = 32; break;
	}
	if (stride && !(flags & 9u))
		return stride * h;
	return w * h * bpp / 8u;
}

/* FNV over every 16th word of the data (and the palette): enough to see a texture still being loaded or rewritten */
static uint32_t tex_hash(const uint32_t tex[4], uint32_t palette)
{
	uint32_t n = tex_bytes(tex), a = tex[0], h = 2166136261u;
	if (!a || !n || !gow_guest_range_valid(a, n))
		return 0;
	const uint32_t *w = (a & 3u) ? 0 : (const uint32_t *)gow_guest_host_ptr(a, n);
	if (w) {
		for (uint32_t i = 0, nw = n / 4u; i < nw; i += 16u) {
			__builtin_prefetch(w + i + 256u);
			h = (h ^ GOW_LE32(w[i])) * 16777619u;
		}
	} else
		for (uint32_t off = 0; off + 4u <= n; off += 64u)
			h = (h ^ RD32(a + off)) * 16777619u;
	h = (h ^ RD32(a + n - 4u)) * 16777619u;
	if (palette && gow_guest_range_valid(palette, 1024))
		for (uint32_t off = 0; off < 1024u; off += 16u)
			h = (h ^ RD32(palette + off)) * 16777619u;
	return h;
}

/* one eighth of what tex_hash reads, spread over the whole texture (part 0 to 7: the words 64 x part bytes into every
 * 512), and its last word and palette: a texture long found unchanged is looked at so, an eighth a frame (texture_of,
 * gxm_gpu.c). Every texture in use was sampled whole every frame, a read in 64 bytes, nearly all of them waits for
 * memory. 0: too small for it, or not readable */
uint32_t gxm_soft_texture_part(const uint32_t tex[4], uint32_t palette, uint32_t part)
{
	uint32_t n = tex_bytes(tex), a = tex[0], h = 2166136261u + part;
	if (!a || (a & 3u) || n < 8192u || !gow_guest_range_valid(a, n))
		return 0;
	const uint32_t *w = (const uint32_t *)gow_guest_host_ptr(a, n);
	if (!w)
		return 0;
	for (uint32_t i = (part & 7u) * 16u, nw = n / 4u; i < nw; i += 128u) {
		__builtin_prefetch(w + i + 1024u);
		h = (h ^ w[i]) * 16777619u;
	}
	h = (h ^ RD32(a + n - 4u)) * 16777619u;
	if (palette && gow_guest_range_valid(palette, 1024))
		for (uint32_t off = 0; off < 1024u; off += 16u)
			h = (h ^ RD32(palette + off)) * 16777619u;
	return h ? h : 1u;
}
static uint64_t g_tex_clock;
#ifdef GOW_GXM_TRACE
#include <time.h>
static uint64_t g_decode_ns, g_decode_px;
#endif

static const uint32_t *decoded(const uint32_t tex[4], uint32_t palette)
{
	uint32_t key[5] = {tex[0], tex[1], tex[2], tex[3], palette};
	uint32_t w = tex[2] & 0xFFFFu, h = tex[2] >> 16;
	int victim = 0;
	for (int i = 0; i < TEX_CACHE; ++i) {
		if (g_tex_cache[i].rgba && !memcmp(g_tex_cache[i].key, key, sizeof key)) {
			g_tex_cache[i].used = ++g_tex_clock;
			if (g_tex_cache[i].frame == g_frame)
				return g_tex_cache[i].rgba;
			g_tex_cache[i].frame = g_frame;
			uint32_t hash = tex_hash(tex, palette);
			if (hash == g_tex_cache[i].hash)
				return g_tex_cache[i].rgba;
			/* the data changed since it was decoded (still loading, or rewritten): decode it again here */
			static unsigned said;
			if (said < 32u && !(tex[0] >= 0x21000000u && tex[0] < 0x24000000u)) { /* render targets change: quiet */
				said++;
				xsdk_log_write("vita: GXM: texture %08X (%ux%u, format %08X) changed: decoded again", (unsigned)tex[0],
					(unsigned)w, (unsigned)h, (unsigned)tex[1]);
			}
			victim = i;
			break;
		}
		if (g_tex_cache[i].used < g_tex_cache[victim].used)
			victim = i;
	}
#ifdef GOW_GXM_TRACE
	struct timespec dt0, dt1;
	clock_gettime(CLOCK_MONOTONIC, &dt0);
#endif
	/* a budget for the decoded copies (the Xbox 360's host heap is small): the least recently used go first */
	enum { TEX_BUDGET = 24u << 20 };
	uint64_t need = (uint64_t)w * h * 4u, total = need;
	for (int k = 0; k < TEX_CACHE; ++k)
		if (g_tex_cache[k].rgba && k != victim)
			total += (uint64_t)g_tex_cache[k].w * g_tex_cache[k].h * 4u;
	while (total > TEX_BUDGET) {
		int lru = -1;
		for (int k = 0; k < TEX_CACHE; ++k)
			if (g_tex_cache[k].rgba && k != victim && (lru < 0 || g_tex_cache[k].used < g_tex_cache[lru].used))
				lru = k;
		if (lru < 0)
			break;
		total -= (uint64_t)g_tex_cache[lru].w * g_tex_cache[lru].h * 4u;
		free(g_tex_cache[lru].rgba);
		g_tex_cache[lru].rgba = 0;
		g_tex_cache[lru].used = 0;
	}
	uint32_t *rgba = malloc((size_t)need);
	if (!rgba) {
		/* out of host memory: drop every other decoded texture and try once more */
		for (int k = 0; k < TEX_CACHE; ++k)
			if (k != victim && g_tex_cache[k].rgba) {
				free(g_tex_cache[k].rgba);
				g_tex_cache[k].rgba = 0;
				g_tex_cache[k].used = 0;
			}
		rgba = malloc((size_t)need);
	}
	if (!rgba) {
		static unsigned said;
		if (said++ < 8u)
			xsdk_log_write("vita: GXM: no host memory to decode a %ux%u texture (drawn white)", (unsigned)w, (unsigned)h);
		return 0;
	}
	for (uint32_t y = 0; y < h; ++y)
		for (uint32_t x = 0; x < w; ++x)
			rgba[y * w + x] = texel(tex, palette, x, y);
#ifdef GOW_GXM_TRACE
	if (getenv("GOW_DUMP_TEX")) {
		char want[256];
		snprintf(want, sizeof want, "%08X", (unsigned)tex[0]);
		if (strstr(getenv("GOW_DUMP_TEX"), want) || !strcmp(getenv("GOW_DUMP_TEX"), "ALL")) {
			char path[64];
			snprintf(path, sizeof path, "tex_%08X_%08X.ppm", (unsigned)tex[0], (unsigned)tex[1]);
			FILE *f = fopen(path, "wb");
			if (f) {
				fprintf(f, "P6 %u %u 255\n", w, h * 2u);
				for (uint32_t i = 0; i < w * h; ++i) { fputc(rgba[i] & 255, f); fputc(rgba[i] >> 8 & 255, f); fputc(rgba[i] >> 16 & 255, f); }
				for (uint32_t i = 0; i < w * h; ++i) { uint8_t a = (uint8_t)(rgba[i] >> 24); fputc(a, f); fputc(a, f); fputc(a, f); }
				fclose(f);
			}
		}
	}
#endif
	free(g_tex_cache[victim].rgba);
	memcpy(g_tex_cache[victim].key, key, sizeof key);
	g_tex_cache[victim].rgba = rgba;
	g_tex_cache[victim].w = w;
	g_tex_cache[victim].h = h;
	g_tex_cache[victim].used = ++g_tex_clock;
	g_tex_cache[victim].hash = tex_hash(tex, palette);
	g_tex_cache[victim].frame = g_frame;
#ifdef GOW_GXM_TRACE
	{
		static unsigned n;
		if (++n % 64u == 0) {
			uint64_t total = 0;
			for (int k = 0; k < TEX_CACHE; ++k)
				if (g_tex_cache[k].rgba)
					total += (uint64_t)g_tex_cache[k].w * g_tex_cache[k].h * 4u;
			fprintf(stderr, "texture cache: %llu KiB\n", (unsigned long long)(total >> 10));
		}
	}
	clock_gettime(CLOCK_MONOTONIC, &dt1);
	g_decode_ns += (uint64_t)(dt1.tv_sec - dt0.tv_sec) * 1000000000u + (uint64_t)dt1.tv_nsec - (uint64_t)dt0.tv_nsec;
	g_decode_px += (uint64_t)w * h;
#endif
	return rgba;
}

/* a texture the game rewrites in place (a render target, streamed data) would go stale here: the key holds the
 * address and layout only. The menu's textures are loaded once. */
void gxm_soft_forget_textures(void)
{
	for (int i = 0; i < TEX_CACHE; ++i) {
		free(g_tex_cache[i].rgba);
		g_tex_cache[i].rgba = 0;
		g_tex_cache[i].used = 0;
	}
}

/* a scene drew into [lo, hi): textures read from there (render to texture) are decoded again on next use */
void gxm_soft_forget_range(uint32_t lo, uint32_t hi)
{
	for (int i = 0; i < TEX_CACHE; ++i) {
		if (!g_tex_cache[i].rgba)
			continue;
		uint32_t a = g_tex_cache[i].key[0];
		if (a < hi && a + g_tex_cache[i].w * g_tex_cache[i].h * 4u > lo) {
			free(g_tex_cache[i].rgba);
			g_tex_cache[i].rgba = 0;
			g_tex_cache[i].used = 0;
		}
	}
}

/* for graphics/xenos/gxm_gpu.c: the same decoding, into its upload buffer */
static void decode_slow(const uint32_t tex[4], uint32_t palette, uint32_t *rgba)
{
	uint32_t w = tex[2] & 0xFFFFu, h = tex[2] >> 16;
	for (uint32_t y = 0; y < h; ++y)
		for (uint32_t x = 0; x < w; ++x)
			rgba[y * w + x] = texel(tex, palette, x, y);
}

static inline uint32_t le16h(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static inline uint32_t le32h(const uint8_t *p) { return le16h(p) | le16h(p + 2) << 16; }

/* texel()'s decoding a texture at a time: the texel's place split into a part for its column and one for its row
 * (swizzle_index and tile_index are sums of the two), the bytes read from host memory, a palette made once, a DXT
 * block decoded once for its 16 texels. texel() a texel at a time took the console ~30 ms for a 256x256 texture, and a
 * new enemy or effect brought several at once: the hitches in fights. false: not a case it takes (texel() does it). */
typedef struct {
	uint32_t *sx, *sy, cap;
} DecodeScratch; /* a decoding thread's (the drawing thread's and graphics/xenos/gxm_gpu.c's texture thread's) */
static DecodeScratch g_scratch, g_scratch_bg;
static bool decode_fast(const uint32_t tex[4], uint32_t palette, uint32_t *rgba, DecodeScratch *sc)
{
	uint32_t data = tex[0], format = tex[1], w = tex[2] & 0xFFFFu, h = tex[2] >> 16;
	uint32_t stride = tex[3] & 0xFFFFu, flags = tex[3] >> 16;
	uint32_t base = format & 0xFF000000u, swizzle = (format >> 12) & 0xFu;
	bool swizzled = (flags & 8u) != 0, tiled = (flags & 1u) != 0 || swizzled;
	uint32_t aligned_w = (w + 7u) & ~7u;
	bool dxt = base == 0x85000000u || base == 0x86000000u || base == 0x87000000u;
	uint32_t bpp2; /* bytes a texel, times 2 (P4: 1) */
	switch (base) {
	case 0x0C000000u: bpp2 = 8u; break;
	case 0x95000000u: bpp2 = 2u; break;
	case 0x94000000u: bpp2 = 1u; break;
	case 0x05000000u: case 0x01000000u: bpp2 = 4u; break;
	case 0x00000000u: bpp2 = 2u; break;
	default: if (!dxt) return false; bpp2 = 0u; break;
	}
	uint32_t need = w > h ? w : h;
	if (need > sc->cap) {
		free(sc->sx);
		free(sc->sy);
		sc->sx = malloc(need * 4u);
		sc->sy = malloc(need * 4u);
		sc->cap = sc->sx && sc->sy ? need : 0u;
		if (!sc->cap)
			return false;
	}
	uint32_t *sx = sc->sx, *sy = sc->sy;
	if (dxt) {
		uint32_t bytes = base == 0x85000000u ? 8u : 16u, bw = (w + 3u) / 4u, bh = (h + 3u) / 4u;
		/* the last block has the largest index (each coordinate's part of it grows with the coordinate) */
		uint32_t last = swizzled ? swizzle_index(bw - 1u, bh - 1u, bw, bh) : bh * bw - 1u;
		uint32_t size = (last + 1u) * bytes;
		if ((data >> 24) != ((data + size - 1u) >> 24) || !gow_guest_range_valid(data, size))
			return false;
		const uint8_t *src = G(data);
		for (uint32_t by = 0; by < bh; ++by)
			for (uint32_t bx = 0; bx < bw; ++bx) {
				const uint8_t *blk = src + (size_t)(swizzled ? swizzle_index(bx, by, bw, bh) : by * bw + bx) * bytes;
				const uint8_t *cb = base == 0x85000000u ? blk : blk + 8u;
				uint32_t c0 = le16h(cb), c1 = le16h(cb + 2), bits = le32h(cb + 4);
				uint32_t r0 = (c0 >> 11) * 255u / 31u, g0 = ((c0 >> 5) & 63u) * 255u / 63u, b0 = (c0 & 31u) * 255u / 31u;
				uint32_t r1 = (c1 >> 11) * 255u / 31u, g1 = ((c1 >> 5) & 63u) * 255u / 63u, b1 = (c1 & 31u) * 255u / 31u;
				uint32_t pal[4];
				pal[0] = r0 | g0 << 8 | b0 << 16 | 0xFF000000u;
				pal[1] = r1 | g1 << 8 | b1 << 16 | 0xFF000000u;
				bool alpha1 = base == 0x85000000u;
				if (c0 > c1 || !alpha1) {
					pal[2] = (2u * r0 + r1) / 3u | ((2u * g0 + g1) / 3u) << 8 | ((2u * b0 + b1) / 3u) << 16 | 0xFF000000u;
					pal[3] = (r0 + 2u * r1) / 3u | ((g0 + 2u * g1) / 3u) << 8 | ((b0 + 2u * b1) / 3u) << 16 | 0xFF000000u;
				} else {
					pal[2] = (r0 + r1) / 2u | ((g0 + g1) / 2u) << 8 | ((b0 + b1) / 2u) << 16 | 0xFF000000u;
					pal[3] = 0u;
				}
				uint64_t ab = 0;
				uint32_t a0 = 0, a1 = 0, apal[8];
				if (base == 0x86000000u) {
					ab = (uint64_t)le32h(blk) | (uint64_t)le32h(blk + 4) << 32;
				} else if (base == 0x87000000u) {
					a0 = blk[0];
					a1 = blk[1];
					ab = ((uint64_t)le32h(blk) | (uint64_t)le32h(blk + 4) << 32) >> 16;
					apal[0] = a0;
					apal[1] = a1;
					for (uint32_t ai = 2; ai < 8u; ++ai)
						apal[ai] = a0 > a1 ? ((8u - ai) * a0 + (ai - 1u) * a1) / 7u :
							ai < 6u ? ((6u - ai) * a0 + (ai - 1u) * a1) / 5u : ai == 6u ? 0u : 255u;
				}
				for (uint32_t k = 0; k < 16u; ++k) {
					uint32_t x = bx * 4u + (k & 3u), y = by * 4u + (k >> 2);
					if (x >= w || y >= h)
						continue;
					uint32_t col = pal[(bits >> (2u * k)) & 3u];
					if (base == 0x86000000u)
						col = (col & 0x00FFFFFFu) | (uint32_t)((ab >> (4u * k)) & 15u) * 17u << 24;
					else if (base == 0x87000000u)
						col = (col & 0x00FFFFFFu) | apal[(uint32_t)(ab >> (3u * k)) & 7u] << 24;
					rgba[y * w + x] = col;
				}
			}
		return true;
	}
	/* each column's and each row's part of the texel's place, in texels (linear: in bytes) */
	uint32_t maxoff;
	if (swizzled) {
		uint32_t pw = pow2_up(w), ph = pow2_up(h), m = pw < ph ? pw : ph;
		for (uint32_t x = 0; x < w; ++x) {
			uint32_t i = 0;
			for (uint32_t bit = 0; (1u << bit) < m; ++bit)
				i |= ((x >> bit) & 1u) << (2 * bit + 1);
			sx[x] = (pw > ph ? (x / m) * m * m : 0u) + i;
		}
		for (uint32_t y = 0; y < h; ++y) {
			uint32_t i = 0;
			for (uint32_t bit = 0; (1u << bit) < m; ++bit)
				i |= ((y >> bit) & 1u) << (2 * bit);
			sy[y] = (pw > ph ? 0u : (y / m) * m * m) + i;
		}
		maxoff = 0;
		for (uint32_t x = 0; x < w; ++x)
			maxoff = sx[x] > maxoff ? sx[x] : maxoff;
		uint32_t my = 0;
		for (uint32_t y = 0; y < h; ++y)
			my = sy[y] > my ? sy[y] : my;
		maxoff += my;
	} else if (tiled) {
		uint32_t tiles_x = (aligned_w + 31u) / 32u;
		for (uint32_t x = 0; x < w; ++x)
			sx[x] = (x / 32u) * 1024u + x % 32u;
		for (uint32_t y = 0; y < h; ++y)
			sy[y] = (y / 32u) * tiles_x * 1024u + (y % 32u) * 32u;
		maxoff = sx[w - 1u] + sy[h - 1u];
	} else {
		/* linear: texel() reads bytes at y * row + x * bpp (P4: t = y * row2 + x nibbles) */
		uint32_t row;
		if (base == 0x94000000u)
			row = stride ? stride * 2u : aligned_w; /* in nibbles */
		else
			row = stride ? stride : aligned_w * bpp2 / 2u;
		for (uint32_t x = 0; x < w; ++x)
			sx[x] = base == 0x94000000u ? x : x * bpp2 / 2u;
		for (uint32_t y = 0; y < h; ++y)
			sy[y] = y * row;
		maxoff = sx[w - 1u] + sy[h - 1u];
	}
	/* bytes the texture reaches: tiled offsets are in texels */
	uint32_t size;
	if (tiled)
		size = base == 0x94000000u ? maxoff / 2u + 1u : (maxoff + 1u) * bpp2 / 2u;
	else
		size = base == 0x94000000u ? maxoff / 2u + 1u : maxoff + bpp2 / 2u;
	if (!size || (data >> 24) != ((data + size - 1u) >> 24) || !gow_guest_range_valid(data, size))
		return false;
	const uint8_t *src = G(data);
	if (base == 0x95000000u || base == 0x94000000u) {
		uint32_t pal[256];
		uint32_t n = base == 0x95000000u ? 256u : 16u;
		if (palette) {
			if ((palette >> 24) != ((palette + n * 4u - 1u) >> 24) || !gow_guest_range_valid(palette, n * 4u))
				return false;
			const uint8_t *p = G(palette);
			for (uint32_t i = 0; i < n; ++i)
				pal[i] = rgba_from(p[4u * i], p[4u * i + 1u], p[4u * i + 2u], p[4u * i + 3u], swizzle);
		} else {
			for (uint32_t i = 0; i < n; ++i)
				pal[i] = i * 0x01010101u;
		}
		for (uint32_t y = 0; y < h; ++y) {
			uint32_t *out = rgba + y * w, ry = sy[y];
			if (base == 0x95000000u) {
				for (uint32_t x = 0; x < w; ++x)
					out[x] = pal[src[sx[x] + ry]];
			} else {
				for (uint32_t x = 0; x < w; ++x) {
					uint32_t t = sx[x] + ry;
					uint8_t b = src[t / 2u];
					out[x] = pal[(t & 1u) ? b >> 4 : b & 15u];
				}
			}
		}
		return true;
	}
	uint32_t mul = tiled ? bpp2 / 2u : 1u; /* tiled places are in texels */
	for (uint32_t y = 0; y < h; ++y) {
		uint32_t *out = rgba + y * w, ry = sy[y];
		for (uint32_t x = 0; x < w; ++x) {
			const uint8_t *q = src + (size_t)(sx[x] + ry) * mul;
			switch (base) {
			case 0x0C000000u:
				out[x] = rgba_from(q[0], q[1], q[2], q[3], swizzle);
				break;
			case 0x05000000u: {
				uint32_t v = le16h(q);
				uint32_t r = (v >> 11) * 255u / 31u, g = ((v >> 5) & 63u) * 255u / 63u, b = (v & 31u) * 255u / 31u;
				out[x] = (swizzle & 1u) ? (b | g << 8 | r << 16 | 0xFF000000u) : (r | g << 8 | b << 16 | 0xFF000000u);
				break;
			}
			case 0x01000000u: {
				uint32_t v = le16h(q);
				out[x] = rgba_from((v & 15u) * 17u, ((v >> 4) & 15u) * 17u, ((v >> 8) & 15u) * 17u, (v >> 12) * 17u, swizzle);
				break;
			}
			default: { /* U8 */
				uint32_t v = q[0];
				out[x] = swizzle == 0x1 ? 0x00FFFFFFu | v << 24 : v * 0x00010101u | 0xFF000000u;
				break;
			}
			}
		}
	}
	return true;
}

static int fast_state; /* the fast decode: 0 checking, 1 trusted, -1 off */
bool gxm_soft_decode_texture(const uint32_t tex[4], uint32_t palette, uint32_t *rgba)
{
	uint32_t w = tex[2] & 0xFFFFu, h = tex[2] >> 16;
	if (!tex[0] || !w || !h)
		return false;
	uint32_t base = tex[1] & 0xFF000000u, swz = (tex[1] >> 12) & 0xFu, flags = tex[3] >> 16, stride = tex[3] & 0xFFFFu;
	if (base == 0u && swz != 1u && !(flags & 9u)) {
		/* linear U8 (Bink's movie planes, rewritten every frame): a row at a time */
		uint32_t pitch = stride ? stride : (w + 7u) & ~7u;
		if (gow_guest_range_valid(tex[0], pitch * h)) {
			for (uint32_t y = 0; y < h; ++y) {
				const uint8_t *row = G(tex[0] + y * pitch);
				uint32_t *out = rgba + y * w;
				for (uint32_t x = 0; x < w; ++x)
					out[x] = row[x] * 0x00010101u | 0xFF000000u;
			}
			return true;
		}
	}
	/* the fast decode, checked against texel() on the first textures (any texel different: texel() from then on) */
	static unsigned fast_checked;
	if (fast_state >= 0 && w <= 4096u && h <= 4096u) {
		if (fast_state == 1)
			return decode_fast(tex, palette, rgba, &g_scratch) || (decode_slow(tex, palette, rgba), true);
		if (decode_fast(tex, palette, rgba, &g_scratch)) {
			/* only small ones are checked: texel() on a 512x512 one stalled ~250 ms as a level began, and on the
			 * 128x128 ones ~10 ms each as God of War II's menu opened */
			if (w * h > 64u * 64u)
				return true;
			uint32_t bad = 0, at = 0;
			for (uint32_t y = 0; y < h; ++y)
				for (uint32_t x = 0; x < w; ++x)
					if (rgba[y * w + x] != texel(tex, palette, x, y) && !bad++)
						at = y * w + x;
			if (bad) {
				__atomic_store_n(&fast_state, -1, __ATOMIC_RELEASE);
				xsdk_log_write("gow: texture decode check: format %08X %ux%u flags %X: %u texels differ (first at %u): "
					"the slow decode from now on", (unsigned)tex[1], (unsigned)w, (unsigned)h, (unsigned)(tex[3] >> 16),
					(unsigned)bad, (unsigned)at);
				decode_slow(tex, palette, rgba);
			} else if (++fast_checked >= 24u) {
				__atomic_store_n(&fast_state, 1, __ATOMIC_RELEASE);
				xsdk_log_write("gow: texture decode check: %u textures alike: the fast decode from now on", fast_checked);
			}
			return true;
		}
	}
	decode_slow(tex, palette, rgba);
	return true;
}

/* the same, on graphics/xenos/gxm_gpu.c's texture thread (scratch of its own; its textures, 128x128 and up, are
 * never among the checked ones: the fast decode unless the check turned it off) */
bool gxm_soft_decode_texture_bg(const uint32_t tex[4], uint32_t palette, uint32_t *rgba)
{
	uint32_t w = tex[2] & 0xFFFFu, h = tex[2] >> 16;
	if (!tex[0] || !w || !h || w > 4096u || h > 4096u)
		return false;
	if (__atomic_load_n(&fast_state, __ATOMIC_ACQUIRE) < 0 || !decode_fast(tex, palette, rgba, &g_scratch_bg))
		decode_slow(tex, palette, rgba);
	return true;
}

/* ---- texture packs ----
 * Replacements in the game folder (tools/make_texpack.py, from your own copy of the Android port's packs): the Xbox
 * font, xbox_font_gow1.bin / xbox_font_gow2.bin, puts the controller's buttons where the game's font has the Vita's
 * (its tutorials, quick-time events and menus write them as letters of the font). Keyed as the Android port's packs:
 * FNV-1a 64 of the width and height (u32, little-endian) and the texture's first 4096 bytes. */
static struct {
	char program[8];
	bool loaded;
	uint64_t key;
	uint32_t w, h, *rgba;
} g_pack;

#if defined(__PPC__) || defined(__powerpc__)
#define SEP_CHAR '\\'
#else
#define SEP_CHAR '/'
#endif
static pthread_mutex_t g_pack_lock = PTHREAD_MUTEX_INITIALIZER; /* the preload thread's and the Render thread's */
static void pack_load_locked(void)
{
	const char *program = gow_vita_program();
	if (g_pack.loaded && !strcmp(g_pack.program, program))
		return;
	free(g_pack.rgba);
	memset(&g_pack, 0, sizeof g_pack);
	snprintf(g_pack.program, sizeof g_pack.program, "%s", program);
	g_pack.loaded = true;
	char name[48];
	/* another language's font when its folder has one (pt-BR/: with ã and õ, tools/make_font_ptbr.py) */
	FILE *f = 0;
	if (gow_lang()) {
		snprintf(name, sizeof name, "%s%cxbox_font_%s.bin", gow_lang_code(), SEP_CHAR, program);
		f = fopen(name, "rb");
	}
	if (!f) {
		snprintf(name, sizeof name, "xbox_font_%s.bin", program);
		f = fopen(name, "rb");
	}
	xsdk_log_write("vita: font: %s%s", name, f ? "" : " (none)");
	if (!f)
		return;
	setvbuf(f, 0, _IOFBF, 64u << 10); /* (4 MB: newlib's own buffer is a trip to the USB stick every KB or so) */
	uint8_t head[20];
	if (fread(head, 1, sizeof head, f) == sizeof head && !memcmp(head, "XTEX", 4)) {
		uint32_t w = head[4] | head[5] << 8 | head[6] << 16 | (uint32_t)head[7] << 24;
		uint32_t h = head[8] | head[9] << 8 | head[10] << 16 | (uint32_t)head[11] << 24;
		uint64_t key = 0;
		for (int b = 7; b >= 0; --b)
			key = key << 8 | head[12 + b];
		uint32_t *rgba = w && h && w <= 2048u && h <= 2048u ? malloc((size_t)w * h * 4u) : 0;
		uint8_t row[2048 * 4];
		bool ok = rgba != 0;
		for (uint32_t y = 0; ok && y < h; ++y) {
			ok = fread(row, 4, w, f) == w;
			for (uint32_t x = 0; ok && x < w; ++x)
				rgba[y * w + x] = row[x * 4] | row[x * 4 + 1] << 8 | row[x * 4 + 2] << 16 | (uint32_t)row[x * 4 + 3] << 24;
		}
		/* down to 512 at most (2x2 boxes, straight alpha weighed): the 1024 font took 5.6 MB of the console's GPU pool
		 * with its levels and found none in God of War II (the text came out as white blocks) */
		while (ok && (w > 512u || h > 512u) && w >= 2u && h >= 2u) {
			uint32_t nw = w / 2u, nh = h / 2u;
			for (uint32_t y = 0; y < nh; ++y)
				for (uint32_t x = 0; x < nw; ++x) {
					uint32_t px[4] = {rgba[(2u * y) * w + 2u * x], rgba[(2u * y) * w + 2u * x + 1u],
						rgba[(2u * y + 1u) * w + 2u * x], rgba[(2u * y + 1u) * w + 2u * x + 1u]};
					uint32_t a = 0, ch[3] = {0, 0, 0};
					for (int k = 0; k < 4; ++k) {
						uint32_t pa = px[k] >> 24;
						a += pa;
						for (int j = 0; j < 3; ++j)
							ch[j] += ((px[k] >> (8 * j)) & 255u) * pa;
					}
					uint32_t o = ((a + 2u) / 4u) << 24;
					for (int j = 0; j < 3; ++j)
						o |= (a ? (ch[j] + a / 2u) / a : 0u) << (8 * j);
					rgba[y * nw + x] = o;
				}
			w = nw;
			h = nh;
		}
		if (ok) {
			g_pack.key = key;
			g_pack.w = w;
			g_pack.h = h;
			g_pack.rgba = rgba;
			xsdk_log_write("vita: texture pack %s: %ux%u for key %016llx", name, (unsigned)w, (unsigned)h,
				(unsigned long long)key);
		} else {
			free(rgba);
		}
	}
	fclose(f);
}

static void pack_load(void)
{
	pthread_mutex_lock(&g_pack_lock);
	pack_load_locked();
	pthread_mutex_unlock(&g_pack_lock);
}

#ifdef UI_XBOX
#include "ui_text.inc"
#endif

/* the font and the game's shaders read on a thread of their own from the program's start: read by the Render thread as
 * they were first drawn, they froze the game ~1 s at its first text and ~3.8 s at its first 3D scene (the console, from
 * a USB stick). A first text before the font is in waits for what is left of it; shaders come one by one from the file
 * until the pack is in. */
static void *preload_main(void *arg)
{
	(void)arg;
#if defined(__PPC__) || defined(__powerpc__)
	xsdk_thread_move(3u); /* (it starts where it was made, on the main thread's; 3 is the file threads' own) */
#endif
	pack_load();
#ifdef GOW_GPU
	char path[320];
	if (strcmp(gow_vita_program(), "eboot") && gow_hle_app0_path("shaders_x360.pack", path, sizeof path) &&
		gxm_gpu_shader_pack_open(path))
		gxm_gpu_shader_pack_fill(path);
#endif
	return 0;
}

void gxm_soft_preload(void)
{
	pthread_attr_t at;
	pthread_t t;
	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, 128u * 1024u);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&t, &at, preload_main, 0) != 0)
		xsdk_log_write("vita: preload: no thread: the font and the shaders are read as they're drawn");
	pthread_attr_destroy(&at);
}

bool gxm_soft_texture_pack(const uint32_t tex[4], const uint32_t **rgba, uint32_t *w, uint32_t *h)
{
	pack_load();
	uint32_t tw = tex[2] & 0xFFFFu, th = tex[2] >> 16;
	if (!g_pack.rgba || !tex[0] || !tw || !th || !gow_guest_range_valid(tex[0], 4096u))
		return false;
	uint64_t f = 0xCBF29CE484222325ull;
	for (int b = 0; b < 4; ++b)
		f = (f ^ (uint8_t)(tw >> (8 * b))) * 0x100000001B3ull;
	for (int b = 0; b < 4; ++b)
		f = (f ^ (uint8_t)(th >> (8 * b))) * 0x100000001B3ull;
	for (uint32_t i = 0; i < 4096u; ++i)
		f = (f ^ RD8(tex[0] + i)) * 0x100000001B3ull;
	if (f != g_pack.key)
		return false;
	*rgba = g_pack.rgba;
	*w = g_pack.w;
	*h = g_pack.h;
	return true;
}

/* ---- the Android port's HD textures (its optional pack, from your own copy: tools/build_hd_pack.py makes
 * hd_gow1.pack / hd_gow2.pack beside the XEX) ----
 * Keyed as the port keys them (texpack_key in its hle_gxm.cpp): FNV-1a 64 of the width and height and the first
 * min(4096, base level) bytes, the palette's 1024 bytes after for P8. The pack comes from the PS2's fan-made one: its
 * alpha is set against the Vita's own texture as the port does (texpack_ajustar): the Vita's alpha uniform, that
 * value; drawn otherwise (correlation of the 16x16 cells' means under 0.55, or no cut-out in the PNG where the Vita
 * has one), the Vita's alpha enlarged; the same drawing, the PNG's scaled to the Vita's mean. An empty PNG over a
 * visible texture is left out. Each is DXT5 (its alpha blocks apart from the colour's, so this costs little). */
static unsigned g_debug_value; /* (gpu_debug_update's, below: FFFFFFFC leaves the HD textures out) */
static struct {
	char program[8];
	bool tried;
	FILE *f;
	uint32_t n;
	uint8_t *index; /* n entries of 24 bytes (the pack's) */
} g_hd;

static uint32_t le32p(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static void hd_open(void)
{
	const char *program = gow_vita_program();
	if (g_hd.tried && !strcmp(g_hd.program, program))
		return;
	if (g_hd.f)
		fclose(g_hd.f);
	free(g_hd.index);
	memset(&g_hd, 0, sizeof g_hd);
	snprintf(g_hd.program, sizeof g_hd.program, "%s", program);
	g_hd.tried = true;
	char name[48];
	snprintf(name, sizeof name, "hd_%s.pack", program);
	FILE *f = fopen(name, "rb");
	if (!f)
		return;
	uint8_t h[12];
	if (fread(h, 1, 12, f) != 12 || memcmp(h, "HDPK", 4) || le32p(h + 4) != 1u) {
		fclose(f);
		return;
	}
	uint32_t n = le32p(h + 8);
	uint8_t *ix = n ? malloc((size_t)n * 24u) : 0;
	if (!ix || fread(ix, 24, n, f) != n) {
		free(ix);
		fclose(f);
		return;
	}
	g_hd.f = f;
	g_hd.n = n;
	g_hd.index = ix;
	xsdk_log_write("vita: HD textures: %u in %s", (unsigned)n, name);
}

/* the base level's bytes, as the port works them out for its key (only those under 4096 matter) */
static uint32_t base_bytes_of(const uint32_t tex[4])
{
	uint32_t w = tex[2] & 0xFFFFu, h = tex[2] >> 16, base = tex[1] & 0xFF000000u;
	switch (base) {
	case 0x0C000000u: return w * h * 4u;
	case 0x05000000u: case 0x01000000u: return w * h * 2u;
	case 0x95000000u: case 0x00000000u: return w * h;
	case 0x94000000u: return (w * h + 1u) / 2u;
	case 0x85000000u: return ((w + 3u) / 4u) * ((h + 3u) / 4u) * 8u;
	case 0x86000000u: case 0x87000000u: return ((w + 3u) / 4u) * ((h + 3u) / 4u) * 16u;
	default: return 4096u;
	}
}

/* a DXT5 alpha block (its 8 bytes in memory order) for 16 alphas */
static void dxt5_alpha(const uint8_t a[16], uint8_t out[8])
{
	uint8_t lo = 255, hi = 0;
	for (int i = 0; i < 16; ++i) {
		lo = a[i] < lo ? a[i] : lo;
		hi = a[i] > hi ? a[i] : hi;
	}
	out[0] = hi;
	out[1] = lo;
	uint64_t bits = 0;
	if (hi != lo) {
		int pal[8] = {hi, lo};
		for (int k = 1; k <= 6; ++k)
			pal[k + 1] = ((7 - k) * hi + k * lo) / 7;
		for (int i = 0; i < 16; ++i) {
			int best = 0, bd = 1 << 20;
			for (int k = 0; k < 8; ++k) {
				int d = a[i] - pal[k];
				d = d < 0 ? -d : d;
				if (d < bd) {
					bd = d;
					best = k;
				}
			}
			bits |= (uint64_t)best << (3 * i);
		}
	}
	for (int k = 0; k < 6; ++k)
		out[2 + k] = (uint8_t)(bits >> (8 * k));
}

/* the HD replacement of tex: its DXT5 levels from the one at most `cap` texels a side (16-bit words swapped as Xenos
 * reads them), w x h that level, levels of them; NULL when there is none. orig: the Vita's texture decoded
 * (0xAABBGGRR), for the alpha */
/* an HD texture pack is open (its textures are looked up on the drawing thread) */
bool gxm_soft_hd_present(void)
{
	hd_open();
	return g_hd.f != 0;
}

uint8_t *gxm_soft_hd_texture(const uint32_t tex[4], uint32_t palette, const uint32_t *orig, uint32_t cap, uint32_t *w,
	uint32_t *h, uint32_t *levels)
{
	hd_open();
	uint32_t tw = tex[2] & 0xFFFFu, th = tex[2] >> 16;
	if (!g_hd.f || !tex[0] || !tw || !th || g_debug_value == 0xFFFFFFFCu)
		return 0;
	uint32_t nb = base_bytes_of(tex);
	nb = nb < 4096u ? nb : 4096u;
	if (!nb || !gow_guest_range_valid(tex[0], nb))
		return 0;
	uint64_t k = 0xCBF29CE484222325ull;
	for (int b = 0; b < 4; ++b)
		k = (k ^ (uint8_t)(tw >> (8 * b))) * 0x100000001B3ull;
	for (int b = 0; b < 4; ++b)
		k = (k ^ (uint8_t)(th >> (8 * b))) * 0x100000001B3ull;
	for (uint32_t i = 0; i < nb; ++i)
		k = (k ^ RD8(tex[0] + i)) * 0x100000001B3ull;
	uint64_t keys[2] = {k, 0};
	int nkeys = 1;
	uint32_t pal = palette;
	if ((tex[1] & 0xFF000000u) == 0x95000000u && pal && gow_guest_range_valid(pal, 1024u)) {
		uint64_t kp = k;
		for (uint32_t i = 0; i < 1024u; ++i)
			kp = (kp ^ RD8(pal + i)) * 0x100000001B3ull;
		keys[0] = kp; /* the palette's key first, as the port tries it */
		keys[1] = k;
		nkeys = 2;
	}
	const uint8_t *e = 0;
	for (int q = 0; q < nkeys && !e; ++q) {
		uint32_t lo = 0, hi = g_hd.n;
		while (lo < hi) {
			uint32_t mid = (lo + hi) / 2u;
			const uint8_t *m = g_hd.index + (size_t)mid * 24u;
			uint64_t mk = (uint64_t)le32p(m) | (uint64_t)le32p(m + 4) << 32;
			if (mk < keys[q])
				lo = mid + 1u;
			else
				hi = mid;
		}
		if (lo < g_hd.n) {
			const uint8_t *m = g_hd.index + (size_t)lo * 24u;
			if (((uint64_t)le32p(m) | (uint64_t)le32p(m + 4) << 32) == keys[q])
				e = m;
		}
	}
	if (!e)
		return 0;
	uint32_t off = le32p(e + 8), size = le32p(e + 12), hw = e[16] | e[17] << 8, hh = e[18] | e[19] << 8;
	uint32_t fmt = e[20], nlev = e[21];
	if (fmt != 5u || !nlev || size < 256u)
		return 0;
	uint8_t *buf = malloc(size);
	if (!buf)
		return 0;
	if (fseek(g_hd.f, (long)off, SEEK_SET) != 0 || fread(buf, 1, size, g_hd.f) != size) {
		free(buf);
		return 0;
	}
	/* the alpha, as the port sets it: the 16x16 cells' means of the Vita's texture and of the PNG (its signature) */
	double so[256], mo = 0, mp = 0, ao = 0, ap = 0;
	for (int cy = 0; cy < 16; ++cy)
		for (int cx = 0; cx < 16; ++cx) {
			uint32_t x0 = (uint32_t)cx * tw / 16u, x1 = ((uint32_t)cx + 1u) * tw / 16u, y0 = (uint32_t)cy * th / 16u,
				y1 = ((uint32_t)cy + 1u) * th / 16u;
			x1 = x1 > x0 ? x1 : x0 + 1u;
			y1 = y1 > y0 ? y1 : y0 + 1u;
			double s = 0;
			uint32_t c = 0;
			for (uint32_t y = y0; y < y1 && y < th; ++y)
				for (uint32_t x = x0; x < x1 && x < tw; ++x, ++c)
					s += orig[y * tw + x] >> 24;
			so[cy * 16 + cx] = c ? s / c : 0;
		}
	for (int c = 0; c < 256; ++c) {
		ao += so[c];
		ap += buf[c];
	}
	if (ap < 0.01 * ao) {
		free(buf); /* an empty PNG over a visible texture */
		return 0;
	}
	mo = ao / 256.0;
	mp = ap / 256.0;
	double vo = 0, vp = 0, cov = 0;
	for (int c = 0; c < 256; ++c) {
		double a = so[c] - mo, b = buf[c] - mp;
		vo += a * a;
		vp += b * b;
		cov += a * b;
	}
	double sdo = sqrt(vo / 256), sdp = sqrt(vp / 256), corr = sdo > 1e-6 && sdp > 1e-6 ? cov / sqrt(vo * vp) : 0.0;
	int mode = sdo < 6.0 ? 1 : (sdp < 6.0 || corr < 0.55) ? 2 : 3;
	uint8_t *data = buf + 256;
	uint32_t lw = hw, lh = hh;
	for (uint32_t l = 0; l < nlev; ++l) {
		uint32_t bw = lw / 4u ? lw / 4u : 1u, bh = lh / 4u ? lh / 4u : 1u;
		for (uint32_t by = 0; by < bh; ++by)
			for (uint32_t bx = 0; bx < bw; ++bx) {
				uint8_t *blk = data + ((size_t)by * bw + bx) * 16u, ab[8];
				/* (the 16-bit words swapped: back to memory order to edit, swapped again after) */
				for (int i = 0; i < 8; i += 2) {
					ab[i] = blk[i + 1];
					ab[i + 1] = blk[i];
				}
				if (mode == 1) {
					uint8_t a = (uint8_t)(mo > 255.0 ? 255.0 : mo + 0.5);
					memset(ab, 0, 8);
					ab[0] = ab[1] = a;
				} else if (mode == 2) {
					/* the Vita's alpha, enlarged (nearest texel of the original for each of the block's) */
					uint8_t a16[16];
					for (int i = 0; i < 16; ++i) {
						uint32_t px = bx * 4u + (uint32_t)(i & 3), py = by * 4u + (uint32_t)(i >> 2);
						uint32_t ox = (uint32_t)((uint64_t)px * tw / (lw ? lw : 1u)), oy = (uint32_t)((uint64_t)py * th / (lh ? lh : 1u));
						ox = ox < tw ? ox : tw - 1u;
						oy = oy < th ? oy : th - 1u;
						a16[i] = (uint8_t)(orig[oy * tw + ox] >> 24);
					}
					dxt5_alpha(a16, ab);
				} else if (mp > 0.5) {
					/* the PNG's alpha scaled to the Vita's mean */
					double f = mo / mp;
					for (int i = 0; i < 2; ++i) {
						double v = ab[i] * f;
						ab[i] = (uint8_t)(v > 255.0 ? 255.0 : v + 0.5);
					}
				}
				for (int i = 0; i < 8; i += 2) {
					blk[i] = ab[i + 1];
					blk[i + 1] = ab[i];
				}
			}
		data += (size_t)bw * bh * 16u;
		lw = lw > 1u ? lw / 2u : 1u;
		lh = lh > 1u ? lh / 2u : 1u;
	}
	/* from the first level no larger than cap (the console's GPU pool): the levels above it skipped */
	data = buf + 256;
	lw = hw;
	lh = hh;
	uint32_t skip = 0;
	while (skip + 1u < nlev && (lw > cap || lh > cap)) {
		data += (size_t)(lw / 4u ? lw / 4u : 1u) * (lh / 4u ? lh / 4u : 1u) * 16u;
		lw /= 2u;
		lh /= 2u;
		++skip;
	}
	memmove(buf, data, size - (size_t)(data - buf));
	*w = lw;
	*h = lh;
	*levels = nlev - skip;
	static unsigned said;
	if (said++ < 12u)
		xsdk_log_write("vita: HD texture %016llx: %ux%u, %u levels, alpha %s", (unsigned long long)k, (unsigned)lw,
			(unsigned)lh, (unsigned)(nlev - skip), mode == 1 ? "uniform as the Vita's" : mode == 2 ? "from the Vita's" : "scaled");
	return buf;
}

uint32_t gxm_soft_texture_hash(const uint32_t tex[4], uint32_t palette) { return tex_hash(tex, palette); }

/* a Bink frame's three linear U8 planes in one texture of the luma's size: red luma, green Cr, blue Cb (the chroma
 * planes at half size, each texel used for 2x2) */
bool gxm_soft_decode_yuv(const uint32_t y[4], const uint32_t cr[4], const uint32_t cb[4], const float k[20],
	uint32_t *rgba)
{
	uint32_t w = y[2] & 0xFFFFu, h = y[2] >> 16, cw = cr[2] & 0xFFFFu, ch = cr[2] >> 16;
	uint32_t yp = (y[3] & 0xFFFFu) ? (y[3] & 0xFFFFu) : (w + 7u) & ~7u;
	uint32_t crp = (cr[3] & 0xFFFFu) ? (cr[3] & 0xFFFFu) : (cw + 7u) & ~7u;
	uint32_t cbp = (cb[3] & 0xFFFFu) ? (cb[3] & 0xFFFFu) : (cw + 7u) & ~7u;
	if (!w || !h || !cw || !ch || !gow_guest_range_valid(y[0], yp * h) || !gow_guest_range_valid(cr[0], crp * ch) ||
		!gow_guest_range_valid(cb[0], cbp * ch))
		return false;
	for (uint32_t row = 0; row < h; ++row) {
		const uint8_t *ly = G(y[0] + row * yp);
		uint32_t crow = row * ch / h;
		const uint8_t *lr = G(cr[0] + crow * crp), *lb = G(cb[0] + crow * cbp);
		uint32_t *out = rgba + row * w;
		for (uint32_t x = 0; x < w; ++x) {
			uint32_t cx = x * cw / w;
			if (!k) {
				out[x] = ly[x] | (uint32_t)lr[cx] << 8 | (uint32_t)lb[cx] << 16 | 0xFF000000u;
				continue;
			}
			/* Bink's fragment program on the CPU: rgb = consta.rgb (y yscale + cr crc + cb cbc + adj), a consta.a (the
			 * Android port's translation of it). Done on the GPU, the colours came out magenta on X360 Mobile. */
			float fy = ly[x] * (1.f / 255.f), fr = lr[cx] * (1.f / 255.f), fb = lb[cx] * (1.f / 255.f);
			uint32_t px = 0;
			for (int c = 0; c < 3; ++c) {
				float v = k[16 + c] * (fy * k[c] + fr * k[4 + c] + fb * k[8 + c] + k[12 + c]);
				v = v < 0.f ? 0.f : v > 1.f ? 1.f : v;
				px |= (uint32_t)(v * 255.f + 0.5f) << (8 * c);
			}
			float a = k[19] < 0.f ? 0.f : k[19] > 1.f ? 1.f : k[19];
			out[x] = px | (uint32_t)(a * 255.f + 0.5f) << 24;
		}
	}
	return true;
}

/* ---- rasterization ---- */
#ifdef GOW_GXM_TRACE
static uint64_t st_tri, st_tri_drawn, st_px[3], st_vtx_ns, st_tri_ns, st_vtx, st_skip[3];
#include <time.h>
static uint64_t st_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec; }
#define ST(x) x
#else
#define ST(x)
#endif
typedef struct {
	GxmSoftState *s;
	bool blend;
	uint32_t blend_info;
	float alpha_ref;
	int atest;             /* the fragment program's own alpha test on the GPU (gxm_draw.frag's w; 0 the PS2's) */
	const uint32_t *rgba;  /* the bound texture, decoded (once per draw) */
	uint32_t tw, th;
	bool clamp;
	bool bones_loaded;
	int band, nbands;      /* this thread draws the rows whose 8-row band is band (mod nbands) */
	bool depth_only;       /* colour mask none: only the depth buffer is written (a depth pre-pass) */
	/* (from here on not cleared for each draw) */
	ProgramInfo vp, fp;
	float bonef[16][16];   /* g_transforms, read once per draw */
} DrawCtx;

static uint8_t to8(float v)
{
	v = v < 0.f ? 0.f : v > 1.f ? 1.f : v;
	return (uint8_t)(v * 255.f + 0.5f);
}

static inline uint32_t div255_(uint32_t x) { return (x + 1u + (x >> 8)) >> 8; }

static inline uint32_t factor_i(uint32_t f, const uint32_t src[4], const uint32_t dst[4], int ch)
{
	switch (f) {
	case 0: return 0;
	case 1: return 255;
	case 2: return src[ch];
	case 3: return 255 - src[ch];
	case 4: return src[3];
	case 5: return 255 - src[3];
	case 6: return dst[ch];
	case 7: return 255 - dst[ch];
	case 8: return dst[3];
	case 9: return 255 - dst[3];
	default: return 255;
	}
}

static inline uint32_t blend_i(uint32_t func, uint32_t sf, uint32_t df, const uint32_t sc[4], const uint32_t dc[4], int ch)
{
	int a = (int)div255_(sc[ch] * factor_i(sf, sc, dc, ch)), b = (int)div255_(dc[ch] * factor_i(df, sc, dc, ch));
	int r;
	switch (func) {
	case 2: r = a - b; break;
	case 3: r = b - a; break;
	case 4: r = (int)(sc[ch] < dc[ch] ? sc[ch] : dc[ch]); break;
	case 5: r = (int)(sc[ch] > dc[ch] ? sc[ch] : dc[ch]); break;
	default: r = a + b; break;
	}
	return r < 0 ? 0u : r > 255 ? 255u : (uint32_t)r;
}

/* one pixel of the general path, in integers: texel (nearest) times colour, alpha test, blend, colour mask */
static void shade_pixel(DrawCtx *d, int x, int y, const float col[4], float u, float v)
{
	GxmSoftState *s = d->s;
	uint32_t sc[4] = {to8(col[0]), to8(col[1]), to8(col[2]), to8(col[3])};
	if (d->fp.textured) {
		uint32_t t = 0xFFFFFFFFu;
		if (d->rgba) {
			int tx = (int)floorf(u * (float)d->tw), ty = (int)floorf(v * (float)d->th);
			if (d->clamp) {
				tx = tx < 0 ? 0 : tx >= (int)d->tw ? (int)d->tw - 1 : tx;
				ty = ty < 0 ? 0 : ty >= (int)d->th ? (int)d->th - 1 : ty;
			} else {
				tx = ((tx % (int)d->tw) + (int)d->tw) % (int)d->tw;
				ty = ((ty % (int)d->th) + (int)d->th) % (int)d->th;
			}
			t = d->rgba[(uint32_t)ty * d->tw + (uint32_t)tx];
		}
		sc[0] = div255_(sc[0] * (t & 255u));
		sc[1] = div255_(sc[1] * ((t >> 8) & 255u));
		sc[2] = div255_(sc[2] * ((t >> 16) & 255u));
		sc[3] = div255_(sc[3] * (t >> 24));
	}
	if (d->fp.alpha_test >= 0 && (float)sc[3] <= d->alpha_ref * 255.f)
		return;
	uint8_t *p = G(s->target + ((uint32_t)y * s->target_stride + (uint32_t)x) * 4u);
	uint32_t bi = d->blend_info, mask = d->blend ? bi & 0xFu : 0xFu;
	if (d->blend) {
		uint32_t dc[4] = {p[0], p[1], p[2], p[3]};
		uint32_t cf = (bi >> 8) & 15u, af = (bi >> 12) & 15u, cs = (bi >> 16) & 15u, cd = (bi >> 20) & 15u;
		uint32_t as = (bi >> 24) & 15u, ad = (bi >> 28) & 15u;
		uint32_t out[4];
		for (int k = 0; k < 3; ++k)
			out[k] = cf ? blend_i(cf, cs, cd, sc, dc, k) : sc[k];
		out[3] = af ? blend_i(af, as, ad, sc, dc, 3) : sc[3];
		memcpy(sc, out, sizeof out);
	}
	/* mask bits: R G B A as 1 2 4 8 (SceGxmColorMask: A 1, B 2? the low nibble all set is the usual case) */
	if (mask == 0xFu) {
		p[0] = (uint8_t)sc[0];
		p[1] = (uint8_t)sc[1];
		p[2] = (uint8_t)sc[2];
		p[3] = (uint8_t)sc[3];
	} else {
		if (mask & 8u) p[0] = (uint8_t)sc[0];
		if (mask & 4u) p[1] = (uint8_t)sc[1];
		if (mask & 2u) p[2] = (uint8_t)sc[2];
		if (mask & 1u) p[3] = (uint8_t)sc[3];
	}
}

/* x / 255 for 0 <= x < 65535, exactly as the integer division */
static inline uint32_t div255(uint32_t x) { return (x + 1u + (x >> 8)) >> 8; }

/* the pixels of a row a triangle may cover: each edge value is v0 + k * dx at x0 + k; the span is widened by one on
 * each side, so the per-pixel test still decides (same coverage as testing the whole box, a fraction of the work) */
static bool row_span(const float v0[3], const float dx[3], int n, int *k0, int *k1)
{
	float lo = 0.f, hi = (float)(n - 1);
	for (int e = 0; e < 3; ++e) {
		if (dx[e] > 0.f) {
			float k = -v0[e] / dx[e];
			if (k > lo) lo = k;
		} else if (dx[e] < 0.f) {
			float k = -v0[e] / dx[e];
			if (k < hi) hi = k;
		} else if (v0[e] < 0.f) {
			return false;
		}
	}
	if (!(lo <= hi + 2.f))
		return false;
	int a = (int)floorf(lo) - 1, b = (int)ceilf(hi) + 1;
	*k0 = a < 0 ? 0 : a;
	*k1 = b > n - 1 ? n - 1 : b;
	return *k0 <= *k1;
}

static inline bool ztest_px(float *zp, float z, uint32_t func, bool write)
{
	if (!depth_pass(func, z, *zp))
		return false;
	if (write)
		*zp = z;
	return true;
}

/* blend factor pairs the fast kernel knows (src, dst): 0 replace, 1 premultiplied, 2 alpha, 3 add, 4 zero */
static int fast_mode(uint32_t src, uint32_t dst)
{
	if (src == 1u && dst == 0u) return 0;
	if (src == 1u && dst == 5u) return 1;
	if (src == 4u && dst == 5u) return 2;
	if (src == 1u && dst == 1u) return 3;
	if (src == 0u && dst == 0u) return 4;
	return -1;
}

static void triangle(DrawCtx *d, const Vtx *a, const Vtx *b, const Vtx *c)
{
	GxmSoftState *s = d->s;
	if (!(a->w > 1e-5f) || !(b->w > 1e-5f) || !(c->w > 1e-5f))
		return; /* behind the camera (no clipping here): it would cover the screen with garbage */
	float area = (b->x - a->x) * (c->y - a->y) - (c->x - a->x) * (b->y - a->y);
	if (fabsf(area) < 1e-6f)
		return;
	if (s->cull == 1 && area > 0)
		return; /* SCE_GXM_CULL_CW */
	if (s->cull == 2 && area < 0)
		return; /* SCE_GXM_CULL_CCW */
	int x0 = (int)floorf(fminf(a->x, fminf(b->x, c->x))), x1 = (int)ceilf(fmaxf(a->x, fmaxf(b->x, c->x)));
	int y0 = (int)floorf(fminf(a->y, fminf(b->y, c->y))), y1 = (int)ceilf(fmaxf(a->y, fmaxf(b->y, c->y)));
	if (x0 < (int)s->clip_x0) x0 = (int)s->clip_x0;
	if (y0 < (int)s->clip_y0) y0 = (int)s->clip_y0;
	if (x1 > (int)s->clip_x1) x1 = (int)s->clip_x1;
	if (y1 > (int)s->clip_y1) y1 = (int)s->clip_y1;
	if (x1 > (int)s->target_width) x1 = (int)s->target_width;
	if (y1 > (int)s->target_height) y1 = (int)s->target_height;
	if (x0 >= x1 || y0 >= y1)
		return;
	ST(st_tri_drawn++);
	float inv = 1.f / area;
	/* perspective-correct: interpolate attribute/w and 1/w */
	float iwa = 1.f / a->w, iwb = 1.f / b->w, iwc = 1.f / c->w;
	/* edge functions, stepped incrementally along a row */
	float e0dx = -(c->y - b->y) * inv, e1dx = -(a->y - c->y) * inv;
	float edx[3] = {e0dx, e1dx, -e0dx - e1dx};
	bool same_color = a->r == b->r && b->r == c->r && a->g == b->g && b->g == c->g && a->b == b->b &&
		b->b == c->b && a->a == b->a && b->a == c->a;
	uint32_t bi = d->blend_info;
	bool alpha_blend = d->blend && ((bi >> 8) & 15u) == 1u && ((bi >> 16) & 15u) == 4u && ((bi >> 20) & 15u) == 5u;
	/* integer paths: one colour on all vertices, no alpha test, no blending or the usual alpha blend */
	bool flat = !d->fp.textured && d->fp.alpha_test < 0 && same_color && (!d->blend || alpha_blend);
	const uint32_t *rgba = d->rgba;
	uint32_t tw = d->tw, th = d->th;
	/* the menu's common case: a textured 2D sprite (the same w everywhere): affine texture coordinates, texels from
	 * the decoded cache */
	bool sprite = rgba && tw && th && d->fp.alpha_test < 0 && (!d->blend || alpha_blend) && a->w == b->w &&
		b->w == c->w && same_color;
	uint32_t cr = to8(a->r), cg = to8(a->g), cb = to8(a->b), ca = to8(a->a);
	bool white = cr == 255u && cg == 255u && cb == 255u && ca == 255u;
	int n = x1 - x0;
	/* depth: screen z is linear on screen (barycentric), tested and written per pixel when the scene has a buffer */
	bool ztest = s->depth && s->depth_w == s->target_width && s->depth_h == s->target_height &&
		(s->depth_func != 7 || s->depth_write);
	float za = a->z, zb = b->z, zc = c->z;
	if (s->viewport_set && s->vp_zs != 0.f) {
		za = za * s->vp_zs + s->vp_zo;
		zb = zb * s->vp_zs + s->vp_zo;
		zc = zc * s->vp_zs + s->vp_zo;
	}
	uint32_t zfunc = s->depth_func;
	bool zwrite = s->depth_write;
	/* u, v in texels: linear in x along a row (u = cu + w0 (au - cu) + w1 (bu - cu)) */
	float ftw = (float)tw, fth = (float)th;
	float dUdx = (e0dx * (a->u - c->u) + e1dx * (b->u - c->u)) * ftw;
	float dVdx = (e0dx * (a->v - c->v) + e1dx * (b->v - c->v)) * fth;
	/* the general case's fast kernel: perspective-correct, nearest texel, blending as GoW uses it */
	int fast = -1, fast_a = -1;
	uint32_t cmask = d->blend ? bi & 0xFu : 0xFu;
	bool write_alpha = (cmask & 1u) != 0;
	if (d->fp.alpha_test < 0 && (!d->fp.textured || rgba) && (cmask == 0xFu || cmask == 0xEu)) {
		uint32_t cf = (bi >> 8) & 15u, af = (bi >> 12) & 15u, cs = (bi >> 16) & 15u, cd = (bi >> 20) & 15u;
		uint32_t as = (bi >> 24) & 15u, ad = (bi >> 28) & 15u;
		if (!d->blend) {
			fast = fast_a = 0;
		} else if (cf == 1u && (af == 1u || !write_alpha)) {
			fast = fast_mode(cs, cd);
			fast_a = write_alpha ? fast_mode(as, ad) : 0;
			if (fast_a < 0)
				fast = -1;
		}
	}
	float q[7][3], qd[7];
	{
		const Vtx *vv[3] = {a, b, c};
		float iw3[3] = {iwa, iwb, iwc};
		for (int i = 0; i < 3; ++i) {
			q[0][i] = iw3[i];
			q[1][i] = vv[i]->r * iw3[i];
			q[2][i] = vv[i]->g * iw3[i];
			q[3][i] = vv[i]->b * iw3[i];
			q[4][i] = vv[i]->a * iw3[i];
			q[5][i] = vv[i]->u * iw3[i];
			q[6][i] = vv[i]->v * iw3[i];
		}
		for (int k = 0; k < 7; ++k)
			qd[k] = e0dx * (q[k][0] - q[k][2]) + e1dx * (q[k][1] - q[k][2]);
	}
	bool pow2 = tw && th && !(tw & (tw - 1)) && !(th & (th - 1));
	float utw = (float)tw, vth = (float)th;
	for (int y = y0; y < y1; ++y) {
		if (d->nbands > 1 && ((y >> 3) % d->nbands) != d->band)
			continue;
		float py = (float)y + 0.5f, px = (float)x0 + 0.5f;
		float w0 = ((b->x - px) * (c->y - py) - (c->x - px) * (b->y - py)) * inv;
		float w1 = ((c->x - px) * (a->y - py) - (a->x - px) * (c->y - py)) * inv;
		float v0[3] = {w0, w1, 1.f - w0 - w1};
		int k0, k1;
		if (!row_span(v0, edx, n, &k0, &k1))
			continue;
		w0 += (float)k0 * e0dx;
		w1 += (float)k0 * e1dx;
		uint8_t *row = G(s->target + (uint32_t)y * s->target_stride * 4u);
		float *zrow = ztest ? s->depth + (uint32_t)y * s->depth_w : 0;
#define ZTEST(x_, w0_, w1_)                                                                                    \
		((!zrow || ztest_px(zrow + (x_), zc + (w0_) * (za - zc) + (w1_) * (zb - zc), zfunc, zwrite)) && !d->depth_only)
		ST(st_px[flat ? 0 : sprite ? 1 : 2] += (uint64_t)(k1 - k0 + 1));
		if (flat) {
			uint32_t ia = 255u - ca, pr = cr * ca, pg = cg * ca, pb = cb * ca, pa = ca * ca;
			for (int x = x0 + k0; x <= x0 + k1; ++x, w0 += e0dx, w1 += e1dx) {
				float w2 = 1.f - w0 - w1;
				if (w0 < 0.f || w1 < 0.f || w2 < 0.f || !ZTEST(x, w0, w1))
					continue;
				uint8_t *p = row + (uint32_t)x * 4u;
				if (!alpha_blend || ca == 255u) {
					p[0] = (uint8_t)cr;
					p[1] = (uint8_t)cg;
					p[2] = (uint8_t)cb;
					p[3] = (uint8_t)ca;
				} else if (ca) {
					p[0] = (uint8_t)div255(pr + p[0] * ia);
					p[1] = (uint8_t)div255(pg + p[1] * ia);
					p[2] = (uint8_t)div255(pb + p[2] * ia);
					p[3] = (uint8_t)div255(pa + p[3] * ia);
				}
			}
			continue;
		}
		if (sprite) {
			float U = (c->u + w0 * (a->u - c->u) + w1 * (b->u - c->u)) * ftw;
			float V = (c->v + w0 * (a->v - c->v) + w1 * (b->v - c->v)) * fth;
			for (int x = x0 + k0; x <= x0 + k1; ++x, w0 += e0dx, w1 += e1dx, U += dUdx, V += dVdx) {
				float w2 = 1.f - w0 - w1;
				if (w0 < 0.f || w1 < 0.f || w2 < 0.f || !ZTEST(x, w0, w1))
					continue;
				int tx = (int)U, ty = (int)V;
				tx = tx < 0 ? 0 : tx >= (int)tw ? (int)tw - 1 : tx;
				ty = ty < 0 ? 0 : ty >= (int)th ? (int)th - 1 : ty;
				uint32_t t = rgba[(uint32_t)ty * tw + (uint32_t)tx];
				uint32_t sr = t & 255u, sg = (t >> 8) & 255u, sb = (t >> 16) & 255u, sa = t >> 24;
				if (!white) {
					sr = div255(sr * cr);
					sg = div255(sg * cg);
					sb = div255(sb * cb);
					sa = div255(sa * ca);
				}
				uint8_t *p = row + (uint32_t)x * 4u;
				if (alpha_blend && sa != 255u) {
					if (!sa)
						continue;
					uint32_t ia = 255u - sa;
					p[0] = (uint8_t)div255(sr * sa + p[0] * ia);
					p[1] = (uint8_t)div255(sg * sa + p[1] * ia);
					p[2] = (uint8_t)div255(sb * sa + p[2] * ia);
					p[3] = (uint8_t)div255(sa * sa + p[3] * ia);
				} else {
					p[0] = (uint8_t)sr;
					p[1] = (uint8_t)sg;
					p[2] = (uint8_t)sb;
					p[3] = (uint8_t)sa;
				}
			}
			continue;
		}
		if (fast >= 0) {
			/* attribute / w and 1 / w are linear on screen: stepped along the row, one reciprocal a pixel */
			float W = q[0][2] + w0 * (q[0][0] - q[0][2]) + w1 * (q[0][1] - q[0][2]);
			float A[7];
			for (int k = 0; k < 7; ++k)
				A[k] = q[k][2] + w0 * (q[k][0] - q[k][2]) + w1 * (q[k][1] - q[k][2]);
			for (int x = x0 + k0; x <= x0 + k1; ++x, w0 += e0dx, w1 += e1dx) {
				float w2 = 1.f - w0 - w1;
				if (w0 < 0.f || w1 < 0.f || w2 < 0.f || !ZTEST(x, w0, w1)) {
					W += qd[0];
					for (int k = 1; k < 7; ++k)
						A[k] += qd[k];
					continue;
				}
				float rw = 255.f / W;
				int sr = (int)(A[1] * rw + 0.5f), sg = (int)(A[2] * rw + 0.5f), sb = (int)(A[3] * rw + 0.5f);
				int sa = (int)(A[4] * rw + 0.5f);
				sr = sr < 0 ? 0 : sr > 255 ? 255 : sr;
				sg = sg < 0 ? 0 : sg > 255 ? 255 : sg;
				sb = sb < 0 ? 0 : sb > 255 ? 255 : sb;
				sa = sa < 0 ? 0 : sa > 255 ? 255 : sa;
				if (rgba) {
					float r1 = rw * (1.f / 255.f);
					float tu = A[5] * r1 * utw, tv = A[6] * r1 * vth;
					int tx = (int)(tu + 65536.f) - 65536, ty = (int)(tv + 65536.f) - 65536;
					if (d->clamp) {
						tx = tx < 0 ? 0 : tx >= (int)tw ? (int)tw - 1 : tx;
						ty = ty < 0 ? 0 : ty >= (int)th ? (int)th - 1 : ty;
					} else if (pow2) {
						tx &= (int)tw - 1;
						ty &= (int)th - 1;
					} else {
						tx = ((tx % (int)tw) + (int)tw) % (int)tw;
						ty = ((ty % (int)th) + (int)th) % (int)th;
					}
					uint32_t t = rgba[(uint32_t)ty * tw + (uint32_t)tx];
					sr = (int)div255((uint32_t)sr * (t & 255u));
					sg = (int)div255((uint32_t)sg * ((t >> 8) & 255u));
					sb = (int)div255((uint32_t)sb * ((t >> 16) & 255u));
					sa = (int)div255((uint32_t)sa * (t >> 24));
				}
				uint8_t *px = row + (uint32_t)x * 4u;
				uint32_t o[4];
				uint32_t sv[4] = {(uint32_t)sr, (uint32_t)sg, (uint32_t)sb, (uint32_t)sa};
				uint32_t ia = 255u - (uint32_t)sa;
				for (int k = 0; k < 4; ++k) {
					uint32_t dv = px[k], v;
					switch (k < 3 ? fast : fast_a) {
					case 4: v = 0; break;                                     /* ZERO, ZERO */
					case 1: v = sv[k] + div255(dv * ia); break;               /* ONE, 1 - SRC_ALPHA */
					case 2: v = div255(sv[k] * (uint32_t)sa + dv * ia); break; /* SRC_ALPHA, 1 - SRC_ALPHA */
					case 3: v = sv[k] + dv; break;                            /* ONE, ONE */
					default: v = sv[k]; break;                                /* replace */
					}
					o[k] = v > 255u ? 255u : v;
				}
				px[0] = (uint8_t)o[0];
				px[1] = (uint8_t)o[1];
				px[2] = (uint8_t)o[2];
				if (write_alpha)
					px[3] = (uint8_t)o[3];
				W += qd[0];
				for (int k = 1; k < 7; ++k)
					A[k] += qd[k];
			}
			continue;
		}
		for (int x = x0 + k0; x <= x0 + k1; ++x, w0 += e0dx, w1 += e1dx) {
			float w2 = 1.f - w0 - w1;
			if (w0 < 0.f || w1 < 0.f || w2 < 0.f || !ZTEST(x, w0, w1))
				continue;
			float riw = 1.f / (w0 * iwa + w1 * iwb + w2 * iwc);
			float k0w = w0 * iwa * riw, k1w = w1 * iwb * riw, k2w = w2 * iwc * riw;
			float col[4] = {k0w * a->r + k1w * b->r + k2w * c->r, k0w * a->g + k1w * b->g + k2w * c->g,
				k0w * a->b + k1w * b->b + k2w * c->b, k0w * a->a + k1w * b->a + k2w * c->a};
			shade_pixel(d, x, y, col, k0w * a->u + k1w * b->u + k2w * c->u, k0w * a->v + k1w * b->v + k2w * c->v);
		}
	}
}

#undef ZTEST
/* vertex programs whose colours are in the PS2's scale (0x80 is 1.0; GoW's particles keep them so, and their
 * programs divide). Known by a value over 1.5 in any vertex, then kept: decided vertex by vertex, a particle fading
 * out (all its values small) was taken at the Vita's scale and drawn as a white, nearly opaque cloud (the blotch that
 * followed Kratos's blades). */
static uint32_t g_ps2col[256];
static bool ps2col_known(uint32_t vp)
{
	uint32_t i = (vp >> 4) * 2654435761u >> 24;
	for (int k = 0; k < 256; ++k, i = (i + 1u) & 255u) {
		if (g_ps2col[i] == vp)
			return true;
		if (!g_ps2col[i])
			return false;
	}
	return false;
}
static void ps2col_mark(uint32_t vp)
{
	uint32_t i = (vp >> 4) * 2654435761u >> 24;
	for (int k = 0; k < 255; ++k, i = (i + 1u) & 255u) {
		if (g_ps2col[i] == vp)
			return;
		if (!g_ps2col[i]) {
			g_ps2col[i] = vp;
			xsdk_log_write("vita: vertex program %08X: colours in the PS2 scale", (unsigned)vp);
			return;
		}
	}
}

/* GoW's unlit programs with input.vertexcolor (a normalized byte at the PS2's scale), as the Android port's
 * translations of them compute: rgb = min(2, K M c + E), a = min(1, c.a A + e), with M g_materialcolor (1 if absent),
 * E g_emissive (0), A g_specular.w (1), e g_emissive.w (0) and K 2, or 1 for the programs of vcolor_k1.inc.
 * t: M.rgb, E.rgb, A, e, K */
static void vcolor_terms(const ProgramInfo *pi, uint32_t U, float t[9])
{
	for (int j = 0; j < 3; ++j) {
		t[j] = pi->material >= 0 && U ? f32_of(RD32(U + (uint32_t)(pi->material + j) * 4u)) : 1.f;
		t[3 + j] = pi->emissive >= 0 && U ? f32_of(RD32(U + (uint32_t)(pi->emissive + j) * 4u)) : 0.f;
	}
	t[6] = pi->specular >= 0 && U ? f32_of(RD32(U + (uint32_t)(pi->specular + 3) * 4u)) : 1.f;
	t[7] = pi->emissive >= 0 && U ? f32_of(RD32(U + (uint32_t)(pi->emissive + 3) * 4u)) : 0.f;
	t[8] = pi->vcolor_k1 ? 1.f : 2.f;
	for (int k = 0; k < 8; ++k)
		if (!(fabsf(t[k]) < 1e9f))
			t[k] = k < 3 || k == 6 ? 1.f : 0.f;
}

static bool vertex_compute(DrawCtx *d, uint32_t vp, uint32_t index, const float m[16], const float ucol[4], Vtx *o)
{
	GxmSoftState *s = d->s;
	uint32_t stream, offset, format, comps;
	float p[4] = {0, 0, 0, 1}, col[4] = {1, 1, 1, 1}, uv[4] = {0, 0, 0, 0};
	uint32_t nstreams = RD32(vp + 8);
	if (!attr_of(vp, d->vp.pos_reg, &stream, &offset, &format, &comps) || stream >= nstreams || !s->streams[stream])
		return false;
	uint32_t stride = RD16(vp + 16 + 16u * 8u + stream * 4u);
	fetch(s->streams[stream] + index * stride + offset, format, comps, p);
	if (comps < 4)
		p[3] = 1.f;
	bool flat_z = comps < 3; /* x, y only: a screen pass (clears); its z is the far plane */
	if (attr_of(vp, d->vp.color_reg, &stream, &offset, &format, &comps) && stream < nstreams && s->streams[stream]) {
		stride = RD16(vp + 16 + 16u * 8u + stream * 4u);
		fetch(s->streams[stream] + index * stride + offset, format, comps, col);
		if (comps < 4)
			col[3] = 1.f;
	}
	if (attr_of(vp, d->vp.uv_reg, &stream, &offset, &format, &comps) && stream < nstreams && s->streams[stream]) {
		stride = RD16(vp + 16 + 16u * 8u + stream * 4u);
		fetch(s->streams[stream] + index * stride + offset, format, comps, uv);
	}
	/* colours in the PS2's scale (0x80 is 1.0; GoW's particles keep them so, and their vertex programs divide) */
	bool ps2 = ps2col_known(vp);
	if (!ps2 && (col[0] > 1.5f || col[1] > 1.5f || col[2] > 1.5f || col[3] > 1.5f)) {
		ps2col_mark(vp);
		ps2 = true;
	}
	if (ps2) {
		/* most of GoW's programs reading input.color (the Android port's translations): rgb / 128, alpha / 255 */
		for (int k = 0; k < 3; ++k)
			col[k] *= 1.f / 128.f;
		col[3] *= 1.f / 255.f;
	}
	if (d->vp.vcolor_x2 && !ps2) {
		float t[9];
		vcolor_terms(&d->vp, s->vertex_uniforms, t);
		for (int k = 0; k < 3; ++k)
			col[k] = fminf(t[8] * t[k] * col[k] + t[3 + k], 2.f);
		col[3] = fminf(col[3] * t[6] + t[7], 1.f);
	} else {
		for (int k = 0; k < 4; ++k)
			col[k] *= ucol[k];
	}
	float cx = p[0], cy = p[1], cz = p[2], cw = p[3];
	if (d->vp.bones >= 0 && s->vertex_uniforms) {
		/* GoW's vertex programs: up to two bones (weights w, 1 - w), then the projection, all as row vectors */
		float bi[4] = {0, 0, 0, 0}, w = 1.f;
		if (attr_of(vp, d->vp.bone_idx_reg, &stream, &offset, &format, &comps) && stream < nstreams && s->streams[stream]) {
			stride = RD16(vp + 16 + 16u * 8u + stream * 4u);
			fetch(s->streams[stream] + index * stride + offset, format, comps, bi);
			w = p[3];
		}
		float v[4] = {0, 0, 0, 0}, in[4] = {p[0], p[1], p[2], 1.f};
		for (int b = 0; b < 2; ++b) {
			float wb = b ? 1.f - w : w;
			if (wb == 0.f)
				continue;
			const float *B = d->bonef[(uint32_t)bi[b] & 15u];
			if ((uint32_t)bi[b] > 15u) {
				static uint32_t said;
				if (said++ < 12u)
					xsdk_log_write("vita: GXM: bone index %u over 15 (vertex program %08X, weight %.3f)", (unsigned)bi[b],
						(unsigned)RD32(vp), wb);
			}
			for (int j = 0; j < 4; ++j)
				v[j] += wb * (in[0] * B[j] + in[1] * B[4 + j] + in[2] * B[8 + j] + in[3] * B[12 + j]);
		}
		float out[4] = {v[0], v[1], v[2], v[3]};
		if (m)
			for (int j = 0; j < 4; ++j)
				out[j] = v[0] * m[j] + v[1] * m[4 + j] + v[2] * m[8 + j] + v[3] * m[12 + j];
		cx = out[0];
		cy = out[1];
		cz = out[2];
		cw = out[3];
		if (d->vp.uv_xform >= 0) {
			uint32_t U = s->vertex_uniforms + (uint32_t)d->vp.uv_xform * 4u;
			float u = uv[0], vv = uv[1];
			uv[0] = u * f32_of(RD32(U)) + vv * f32_of(RD32(U + 4)) + f32_of(RD32(U + 8));
			uv[1] = u * f32_of(RD32(U + 12)) + vv * f32_of(RD32(U + 16)) + f32_of(RD32(U + 20));
		}
		m = 0;
	}
	if (m) {
		/* row-major rows: out[i] = dot(row i, p) */
		cx = m[0] * p[0] + m[1] * p[1] + m[2] * p[2] + m[3] * p[3];
		cy = m[4] * p[0] + m[5] * p[1] + m[6] * p[2] + m[7] * p[3];
		cz = m[8] * p[0] + m[9] * p[1] + m[10] * p[2] + m[11] * p[3];
		cw = m[12] * p[0] + m[13] * p[1] + m[14] * p[2] + m[15] * p[3];
	}
	if (fabsf(cw) < 1e-8f)
		cw = 1e-8f;
	float nx = cx / cw, ny = cy / cw;
	float xs = s->viewport_set ? s->vp_xs : (float)s->target_width * 0.5f;
	float xo = (s->viewport_set ? s->vp_xo : (float)s->target_width * 0.5f) + g_safe_dx;
	float ys = s->viewport_set ? s->vp_ys : -(float)s->target_height * 0.5f;
	float yo = (s->viewport_set ? s->vp_yo : (float)s->target_height * 0.5f) + g_safe_dy;
	o->x = nx * xs + xo;
	o->y = ny * ys + yo;
	bool flat = flat_z && !m && d->vp.bones < 0;
	o->z = flat ? 1.f : cz / cw;
	o->w = cw;
	{
		/* the GPU's form: the viewport applied without the divide, so Xenos clips and interpolates in perspective */
		bool vz = s->viewport_set && s->vp_zs != 0.f;
		float zs = vz ? s->vp_zs : 1.f, zo = vz ? s->vp_zo : 0.f;
		o->X = cx * xs + xo * cw;
		o->Y = cy * ys + yo * cw;
		if (flat) {
			float wz = zs + zo;
			o->Z = (wz > 0.999999f ? 0.999999f : wz < 0.f ? 0.f : wz) * cw;
		} else {
			o->Z = cz * zs + zo * cw;
		}
	}
	/* a fragment program with no parameters writes the vertex colour; with a source factor of ONE (GoW's additive and
	 * premultiplied particles) it is the colour times its alpha, which fades the particle out at its edges */
	if (d->fp.nparams == 0 && d->blend && ((d->blend_info >> 16) & 15u) == 1u) {
		col[0] *= col[3];
		col[1] *= col[3];
		col[2] *= col[3];
	}
	o->r = col[0];
	o->g = col[1];
	o->b = col[2];
	o->a = col[3];
	o->u = uv[0];
	o->v = uv[1];
	return true;
}

/* each vertex of a draw is transformed once: triangles share vertices (about three uses each in a mesh) */
enum { VCACHE = 65536 };
static Vtx g_vcache[VCACHE];
static uint32_t g_vstamp[VCACHE], g_vgen;
static bool g_vok[VCACHE];

static bool vertex(DrawCtx *d, uint32_t vp, uint32_t index, const float m[16], const float ucol[4], Vtx *o)
{
	if (index >= VCACHE)
		return vertex_compute(d, vp, index, m, ucol, o);
	if (g_vstamp[index] != g_vgen) {
		g_vstamp[index] = g_vgen;
		g_vok[index] = vertex_compute(d, vp, index, m, ucol, &g_vcache[index]);
	}
	*o = g_vcache[index];
	return g_vok[index];
}

#if defined(GOW_SOFT_UI) && !defined(GOW_GPU)
#include "soft_ui.inc"
#endif

/* ---- lines ----
 * A line of the game's (SCE_GXM_PRIMITIVE_LINES: the gods' portals and the like) as a strip of a pixel's width, four
 * corners a, a, b, b wound so that the draw's culling keeps it; false when it's behind the camera. They weren't drawn at
 * all: the log's draws left out by reason 2 */
static Vtx line_at_w(const Vtx *a, const Vtx *b, float w)
{
	Vtx o;
	float k = (w - a->w) / (b->w - a->w), *po = (float *)&o;
	const float *pa = (const float *)a, *pb = (const float *)b;
	for (unsigned i = 0; i < sizeof(Vtx) / sizeof(float); ++i)
		po[i] = pa[i] + (pb[i] - pa[i]) * k;
	o.x = o.X / o.w;
	o.y = o.Y / o.w;
	o.z = o.Z / o.w;
	return o;
}

static bool line_strip(const DrawCtx *d, Vtx a, Vtx b, Vtx q[4])
{
	const float near_w = 1.f;
	if (a.w < near_w && b.w < near_w)
		return false;
	if (a.w < near_w)
		a = line_at_w(&a, &b, near_w);
	else if (b.w < near_w)
		b = line_at_w(&b, &a, near_w);
	float dx = b.x - a.x, dy = b.y - a.y, len = sqrtf(dx * dx + dy * dy);
	if (!(len > 1e-3f && len < 1e6f))
		return false;
	/* (as wide as a line of the Vita's 960 wide frame, at least a pixel) */
	float half = 0.5f * fmaxf(1.f, (float)d->s->target_width / 960.f);
	float nx = -dy / len * half, ny = dx / len * half;
	if (d->s->cull == 2u) { /* the strip's area is negative with the normal as it is: turned round when that's culled */
		nx = -nx;
		ny = -ny;
	}
	for (int k = 0; k < 4; ++k) {
		float f = k & 1 ? 1.f : -1.f;
		q[k] = k < 2 ? a : b;
		q[k].x += nx * f;
		q[k].y += ny * f;
		q[k].X += nx * f * q[k].w;
		q[k].Y += ny * f * q[k].w;
	}
	return true;
}

/* ---- Xbox 360 button icons in place of the PlayStation ones ----
 * GoW draws a button icon as three small meshes in one spot: a dark disc, a gloss layer (textured), then the white
 * symbol, whose index count tells which one it is. The disc and gloss are held back; at the symbol, an Xbox button
 * (coloured disc, white letter) is drawn in their place. A symbol not known yet keeps its own look and is logged. */
static const uint8_t g_glyph5x7[4][7] = {
	{0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, /* A */
	{0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}, /* B */
	{0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}, /* X */
	{0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}, /* Y */
};
static const uint32_t g_button_rgb[4] = {0x2EB82E, 0xD82A2A, 0x2A6FE0, 0xE8B60C}; /* A green, B red, X blue, Y yellow */

static struct {
	bool held;
	float x0, y0, x1, y1;
	uint32_t target;
} g_icon;

static void put_px(GxmSoftState *s, int x, int y, uint32_t rgb, uint32_t a)
{
	if (x < (int)s->clip_x0 || y < (int)s->clip_y0 || x >= (int)s->clip_x1 || y >= (int)s->clip_y1 ||
		x >= (int)s->target_width || y >= (int)s->target_height || !a)
		return;
	uint8_t *p = G(s->target + ((uint32_t)y * s->target_stride + (uint32_t)x) * 4u);
	uint32_t ia = 255u - a, c[3] = {rgb >> 16 & 255u, rgb >> 8 & 255u, rgb & 255u};
	for (int k = 0; k < 3; ++k)
		p[k] = (uint8_t)div255(c[k] * a + p[k] * ia);
}

/* the same button as an image, size x size, 0xAABBGGRR, for the GPU path (graphics/xenos/gxm_gpu.c) */
void gxm_soft_button_image(int button, uint32_t *rgba, int size)
{
	float c = (float)size * 0.5f, r = (float)size * 0.5f - 1.f, rim = r * 0.14f;
	float cell = r * 1.2f / 7.f, lx = c - cell * 2.5f, ly = c - cell * 3.5f;
	for (int y = 0; y < size; ++y)
		for (int x = 0; x < size; ++x) {
			float dx = (float)x + 0.5f - c, dy = (float)y + 0.5f - c, dd = sqrtf(dx * dx + dy * dy);
			float cover = fminf(fmaxf(r - dd + 0.5f, 0.f), 1.f);
			uint32_t rgb = button < 0 || dd > r - rim ? 0x101010u : g_button_rgb[button];
			if (button >= 0) {
				int gx = (int)floorf(((float)x + 0.5f - lx) / cell), gy = (int)floorf(((float)y + 0.5f - ly) / cell);
				if (gx >= 0 && gx < 5 && gy >= 0 && gy < 7 && (g_glyph5x7[button][gy] & (0x10u >> gx)))
					rgb = 0xFFFFFFu;
			}
			uint32_t a = (uint32_t)(cover * 255.f + 0.5f);
			rgba[y * size + x] = a << 24 | (rgb & 255u) << 16 | (rgb & 0xFF00u) | (rgb >> 16 & 255u);
		}
}

#ifdef UI_XBOX
/* the title screens' way back to the collection (hle_sys.c gow_hle_return_offered): "X = Collection Menu" to the right
 * of "A = Select", drawn with that A, while in the frame before it was the only button (the difficulty and the saves
 * have a Y too, the options no A) */
static void title_return(GxmSoftState *s, float x0, float y0, float x1, float y1, int button, float alpha,
	const GxmGpuDraw *st)
{
	static uint32_t frame;
	static bool a, other, alone;
	const float w = (float)s->target_width, h = (float)s->target_height, cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f;
	if (frame != g_frame) {
		alone = a && !other && g_frame - frame <= 2u;
		a = other = false;
		frame = g_frame;
	}
	if (button != 0 || cx > w * 0.12f || cy < h * 0.84f) {
		other = true;
		return;
	}
	if (a || w < 600.f || !gow_hle_title_screen())
		return;
	a = true;
	if (!alone || other)
		return;
	const float x = cx + w * 0.29f, lh = h * 0.088f; /* the label's letters as high as the game's */
	gxm_gpu_button(x - (x1 - x0) * 0.5f, y0, x + (x1 - x0) * 0.5f, y1, 2, alpha, st);
	gxm_gpu_return_label(x + w * 0.02f, cy - lh * 0.55f, x + w * 0.42f, cy + lh * 0.45f, gow_lang(), alpha, st);
	gow_hle_return_offered();
	static bool said;
	if (!said)
		xsdk_log_write("vita: GXM: the title screen: X = the collection's menu offered, beside the A at %.0f,%.0f", cx, cy);
	said = true;
}
#endif

static void draw_xbox_button(GxmSoftState *s, float x0, float y0, float x1, float y1, int button, float alpha)
{
#ifdef UI_XBOX
	if (UI_ON()) {
		GxmGpuDraw st = {.clip_x0 = s->clip_x0, .clip_y0 = s->clip_y0, .clip_x1 = s->clip_x1, .clip_y1 = s->clip_y1};
		gxm_gpu_button(x0, y0, x1, y1, button, alpha, &st);
		title_return(s, x0, y0, x1, y1, button, alpha, &st);
		return;
	}
#endif
	float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f;
	float r = ((x1 - x0) + (y1 - y0)) * 0.25f;
	if (r < 3.f)
		r = 3.f;
	uint32_t a = (uint32_t)(fminf(fmaxf(alpha, 0.f), 1.f) * 255.f + 0.5f);
	for (int y = (int)floorf(cy - r - 1); y <= (int)ceilf(cy + r + 1); ++y)
		for (int x = (int)floorf(cx - r - 1); x <= (int)ceilf(cx + r + 1); ++x) {
			float dx = (float)x + 0.5f - cx, dy = (float)y + 0.5f - cy, dd = sqrtf(dx * dx + dy * dy);
			float cover = fminf(fmaxf(r - dd + 0.5f, 0.f), 1.f);
			if (cover <= 0.f)
				continue;
			/* dark rim, coloured face; -1: the game's own grey disc */
			uint32_t rgb = button < 0 ? 0x101010u : dd > r - 1.5f ? 0x101010u : g_button_rgb[button];
			put_px(s, x, y, rgb, (uint32_t)((float)a * cover));
		}
	if (button < 0)
		return;
	/* the letter: 5x7 cells scaled to about 60% of the disc's height */
	float cell = r * 1.2f / 7.f;
	float lx = cx - cell * 2.5f, ly = cy - cell * 3.5f;
	for (int gy = 0; gy < 7; ++gy)
		for (int gx = 0; gx < 5; ++gx) {
			if (!(g_glyph5x7[button][gy] & (0x10u >> gx)))
				continue;
			for (int y = (int)floorf(ly + gy * cell); y < (int)ceilf(ly + (gy + 1) * cell); ++y)
				for (int x = (int)floorf(lx + gx * cell); x < (int)ceilf(lx + (gx + 1) * cell); ++x)
					put_px(s, x, y, 0xFFFFFFu, a);
		}
}

/* the symbol's index count -> Xbox button (0 A, 1 B, 2 X, 3 Y); -1 not known (GoW I and II share the models) */
static int button_of_symbol(uint32_t count)
{
	switch (count) {
	case 30: return 0; /* cross -> A */
	case 27: return 3; /* triangle -> Y */
	case 24: return 2; /* square (an outline of four quads) -> X */
	case 36: return 2; /* square, as the tutorials draw it ("[] LIGHT ATTACK") -> X */
	case 288: return 1; /* circle (a ring, on its own in the Moves list) -> B */
	default: return -1;
	}
}

/* the symbol's Xbox button: by its DualShock colour when it has one (the PS TV's prompts: the cross blue, the triangle
 * green, the circle red, the square pink; the same shape may come in different index counts: the Hydra's triangle
 * is 36 indices, as the tutorials' square, and showed as X), else by its index count (the white symbols) */
static int button_of_colour(uint32_t count, const float c[4])
{
	float r = c[0], g = c[1], b = c[2], hi = fmaxf(r, fmaxf(g, b)), lo = fminf(r, fminf(g, b));
	if (hi > 0.3f && hi - lo > 0.2f * hi) {
		if (b >= hi * 0.99f && b > r + 0.15f && b > g + 0.15f)
			return 0; /* blue: the cross -> A */
		if (g >= hi * 0.99f && g > r + 0.2f)
			return 3; /* green: the triangle -> Y */
		if (r >= hi * 0.99f && b > g + 0.1f)
			return 2; /* pink: the square -> X */
		if (r >= hi * 0.99f && g < r * 0.6f && b < r * 0.6f)
			/* red to orange: the circle -> B; but GoW II's tutorial draws the square ("[] LIGHT ATTACK") in red too,
			 * and the circle is always a ring of many more indices */
			return count == 36 || count == 24 ? 2 : 1;
	}
	return button_of_symbol(count);
}

#ifdef UI_XBOX
/* ---- the controls screen (Pause > Options > Controls) redrawn for the Xbox 360 pad ----
 * The game draws a PS Vita (flat-coloured meshes over a 4x4 white texture), leader lines and labels in its font. The
 * screen is known by the Vita's body (a mesh of thousands of indices in its tan colour); while it shows, those draws
 * are left out above the "Y = Back" line and the controls image (tools/make_xbox_ui.py: the Xbox controller with the
 * game's actions) is drawn in their place, over the game's own backdrop (the dark overlay and the red omega). */
static struct {
	uint32_t seen, drawn, target, dark; /* dark: the frame the dark overlay over the whole screen was drawn in */
} g_ctl;

static bool ctl_box(DrawCtx *d, uint32_t vp, uint32_t index_type, uint32_t indices, uint32_t count, const float *mp,
	const float ucol[4], float *lx, float *ly, float *hx, float *hy)
{
	bool u32 = index_type == 0x01000000u;
	*lx = *ly = 1e9f;
	*hx = *hy = -1e9f;
	for (uint32_t i = 0; i < count && i < 12u; ++i) {
		Vtx t;
		uint32_t ix = u32 ? RD32(indices + i * 4u) : RD16(indices + i * 2u);
		if (!vertex(d, vp, ix, mp, ucol, &t))
			return false;
		*lx = fminf(*lx, t.x); *hx = fmaxf(*hx, t.x); *ly = fminf(*ly, t.y); *hy = fmaxf(*hy, t.y);
	}
	return true;
}

/* true: the draw belongs to the game's controls picture and is left out */
static bool controls_screen(DrawCtx *d, uint32_t vp, uint32_t index_type, uint32_t indices, uint32_t count,
	const float *mp, const float ucol[4])
{
	GxmSoftState *s = d->s;
	uint32_t frame = gxm_gpu_frame();
	uint32_t tw = s->textures[0][2] & 0xFFFFu, th = s->textures[0][2] >> 16;
	bool flat = d->fp.textured && tw == 4u && th == 4u && !d->vp.model;
	if (flat && count >= 4000u && fabsf(ucol[0] - 0.55f) < 0.03f && fabsf(ucol[1] - 0.40f) < 0.03f &&
		fabsf(ucol[2] - 0.30f) < 0.03f) {
		if (frame - g_ctl.seen > 2u)
			xsdk_log_write("vita: the controls screen: drawn for the Xbox 360 pad");
		g_ctl.seen = frame;
		g_ctl.target = s->target;
	}
	if (frame - g_ctl.seen > 2u || s->target != g_ctl.target || d->vp.model)
		return false;
	float lx, ly, hx, hy;
	bool box = count <= 96u && ctl_box(d, vp, index_type, indices, count, mp, ucol, &lx, &ly, &hx, &hy);
	float bottom = (float)s->target_height * 0.86f; /* the "Y = Back" line stays */
	bool drop = false;
	if (flat) {
		/* the Vita and the lines; not the dark overlay over the whole screen nor the faint omega (alpha < 1) */
		bool whole = box && hx - lx > (float)s->target_width * 0.9f;
		if (whole)
			g_ctl.dark = frame;
		/* the button icons' discs at the bottom stay */
		drop = ucol[3] > 0.95f && !whole && !(box && ly >= bottom);
	} else if (d->fp.textured && count == 6u && box) {
		/* labels (the font's letters) and the icons on the Vita; the corner art (wide, at the edges) stays */
		drop = hy < bottom && hx - lx < 64.f && hy - ly < 64.f;
	}
	else if (d->fp.textured && count == 90u && tw == 64u && th == 64u && box)
		drop = hy < bottom && hx - lx < 64.f && hy - ly < 64.f; /* the Vita's two sticks: grey balls over the picture */
	/* drawn once a frame, after the dark overlay (drawn before it, the image was covered) */
	if (drop && g_ctl.drawn != frame && g_ctl.dark == frame) {
		g_ctl.drawn = frame;
		GxmGpuDraw st = {.clip_x0 = s->clip_x0, .clip_y0 = s->clip_y0, .clip_x1 = s->clip_x1, .clip_y1 = s->clip_y1};
		gxm_gpu_controls(0.f, 0.f, (float)s->target_width, (float)s->target_height, gow_lang(), &st);
	}
	return drop;
}
#endif

#ifdef UI_XBOX
/* ---- the Vita's L / R keys, and the PS TV's L1 / R1 / L2 / R2, as the Xbox LB / RB / LT / RT ----
 * GoW draws the key as a dark rounded box (69 indices over the 4x4 white texture), a grey bevel (63 indices, a 64x8
 * texture) and its label in the font on top: the Vita's "L" / "R" in a box under 48x24, the PS TV's "R2" (the chest's,
 * GoW I) and the like in a wider one (62x27). The box and bevel are held back; the label's letters, each with its
 * shadow, are read by their place in the font (key_of_uv: L or R; digit_of_uv: 1 or 2) and the Xbox button is drawn
 * when the label ends (the next draw that is not one of its letters). A label not read stays as the game draws it. */
static struct {
	bool big;             /* the PS TV's wide key (62x27) */
	bool tap;             /* the key pressed again and again (R2ButtonPress) */
	bool held, label;     /* held: a box (and bevel) taken; label: its letters being read */
	int letter, digit;    /* letter: 0 L, 1 R, -1 not read yet; digit: 0 none, 1, 2 */
	float x0, y0, x1, y1, alpha, u, v;
	uint32_t target;
	GxmGpuDraw st;
} g_key, g_key_seen; /* g_key_seen: the last key taken, at g_key_seen_frame */
static uint32_t g_key_seen_frame;
static int g_key_seen_letter = -1; /* the letter last read on it */

/* a quick time event's B drawn on a key's place (GoW II's gates: the R1 key, then the circle to press again and again
 * on it): the key and the white disc under it are left out while it shows, the B alone pulsing (the user: "leave just
 * the B pulsing instead of over the PlayStation's icons") */
/* (17 December, the console: the key still came back over the B between the circle's pulses, the game drawing the
 * circle not every frame; the user: "leave just the B") the B on a key's place holds 40 frames after the last circle,
 * and the key drawn meanwhile becomes that same B (cx, cy, r: the last one drawn), once a frame */
static struct { float x0, y0, x1, y1, cx, cy, r; uint32_t frame, target, drawn; } g_key_qte;
static bool key_qte_at(uint32_t target, float x0, float y0, float x1, float y1)
{
	return g_key_qte.frame && g_frame - g_key_qte.frame <= 40u && g_key_qte.target == target && x0 < g_key_qte.x1 + 20.f &&
		x1 > g_key_qte.x0 - 20.f && y0 < g_key_qte.y1 + 20.f && y1 > g_key_qte.y0 - 20.f;
}

static int key_of_uv(float u, float v)
{
	/* (21 December, the console's photo: an RT over the "KRATOS" of a dialogue in Athens) 0.37-0.46, 0.68-0.77 had been
	 * an R: it is the font's K. Every key in the logs so far was labelled at 0.338 0.270 (R) or 0.129 0.807 (L) */
	static const float rect[5][5] = {
		{0.07f, 0.76f, 0.15f, 0.86f, 0}, {0.25f, 0.92f, 0.33f, 1.00f, 0}, /* L */
		{0.24f, 0.22f, 0.34f, 0.32f, 1}, /* R */
		{0.49f, 0.68f, 0.57f, 0.77f, 1}, {0.34f, 0.92f, 0.42f, 1.00f, 0}, /* the font's other R and L */
	};
	for (int k = 0; k < 5; ++k)
		if (u >= rect[k][0] && v >= rect[k][1] && u <= rect[k][2] && v <= rect[k][3])
			return (int)rect[k][4];
	return -1;
}

/* the font's "1" and "2" (the row "EL4689JS2571I"): 1 or 2, else 0 */
static int digit_of_uv(float u, float v)
{
	if (v < 0.76f || v > 0.87f)
		return 0;
	return u >= 0.62f && u <= 0.69f ? 2 : u >= 0.83f && u <= 0.875f ? 1 : 0;
}

/* the "T" of a key's "RT" or "LT", as God of War's translations write its R2 and L2 (13x12 text keys: R at 0.338 0.270,
 * T at 0.721 0.725) */
static bool key_t_of_uv(float u, float v)
{
	return u >= 0.69f && u <= 0.75f && v >= 0.69f && v <= 0.76f;
}

/* the key read: LB / RB in the box's place, LT / RT (square) on it. why: "" from the next draw, "at the scene's end"
 * when the key was the scene's last draw (drawn at the next draw, it went into the next frame, under its picture: the
 * user: the prompts to open doors and use things don't show) */
uint64_t gow_hle_now_us(void);
static float qte_press_key(float per_second)
{
	float at = fmodf((float)((double)(gow_hle_now_us() % 60000000ull) * 1e-6 * (double)per_second), 1.f);
	return at < 0.5f ? sinf(at * 2.f * 3.14159265f) : 0.f;
}

static void key_emit(GxmSoftState *s, const char *why)
{
	bool label = g_key.label;
	g_key.held = g_key.label = false;
	if (!label && !g_key.big) {
		static unsigned said;
		if (said++ < 8u)
			xsdk_log_write("vita: GXM: a key's box %.0fx%.0f at %.0f,%.0f without a label read (left out)%s",
				g_key.x1 - g_key.x0, g_key.y1 - g_key.y0, g_key.x0, g_key.y0, why);
		return;
	}
	/* GoW II on a PS TV labels the chests' key "L" (the Vita's), and R2 opens them (the user: "the LB is in fact the
	 * RT that opens the chests") */
	static int gow2 = -1;
	if (gow2 < 0)
		gow2 = !strcmp(gow_vita_program(), "gow2");
	bool chest = gow2 && gow_hle_pstv() && g_key.letter == 0 && !g_key.digit;
	bool name = g_key.big && !chest && !g_key.digit; /* "RT" in letters (God of War's translations), or none read */
	if (name && g_key.letter < 0)
		g_key.letter = 1;
	static unsigned said;
	if (said++ < 12u)
		xsdk_log_write("vita: GXM: key %.0fx%.0f at %.0f,%.0f, label at uv %.3f, %.3f: %s%s%s", g_key.x1 - g_key.x0,
			g_key.y1 - g_key.y0, g_key.x0, g_key.y0, g_key.u, g_key.v,
			g_key.letter < 0 ? "a digit alone (left out)" : chest ? "R" : g_key.letter ? "R" : "L",
			g_key.letter < 0 ? "" : chest || name || g_key.digit == 2 ? "T" : "B", chest ? " (GoW II's chest key)" : why);
	if (g_key.letter < 0 || g_key.target != s->target)
		return;
	if (key_qte_at(s->target, g_key.x0, g_key.y0, g_key.x1, g_key.y1)) {
		if (g_key_qte.drawn != g_frame) { /* the B pressed on it shows alone, and stays between the circle's pulses */
			float press = qte_press_key(1.8f), r = g_key_qte.r * (1.f - 0.18f * press);
			gxm_gpu_icon(g_key_qte.cx, g_key_qte.cy + r * 0.12f * press, r, r, 0, 1, 1.f, 0.f, &g_key.st);
			g_key_qte.drawn = g_frame;
		}
		return;
	}
	if (name) {
		/* the chests', doors' and altars' key in God of War: the name alone (the user: "leave just the name RT instead of
		 * the icon"), box and letters in one image. The game's own letters, each over its shadow over the box, came out
		 * dark in a frame in five on X360 Mobile, which draws overlapping pieces out of order; the user took the key for
		 * missing. A little larger than the game's, its left side kept */
		float h = (g_key.y1 - g_key.y0) * 1.3f, cy = (g_key.y0 + g_key.y1) * 0.5f;
		gxm_gpu_name(g_key.x0, cy - h * 0.5f, g_key.x0 + h * 2.f, cy + h * 0.5f, g_key.letter, g_key.alpha, &g_key.st);
		return;
	}
	if (g_key.tap) { /* the game's own press: its box goes from about half as high as wide to a sixth */
		float w = g_key.x1 - g_key.x0, half = w * 0.55f;
		float press = 1.f - fminf(fmaxf(((g_key.y1 - g_key.y0) / w - 0.15f) / 0.35f, 0.f), 1.f);
		float ry = half * (1.f - 0.22f * press);
		gxm_gpu_icon((g_key.x0 + g_key.x1) * 0.5f, g_key.y1 - ry * 0.9f, half, ry, 1, g_key.letter, 0.85f, 0.f, &g_key.st);
		return;
	}
	float cx = (g_key.x0 + g_key.x1) * 0.5f, cy = (g_key.y0 + g_key.y1) * 0.5f, h = g_key.y1 - g_key.y0;
	if (h > 22.f)
		h = 22.f; /* the PS TV's wider key: the button as large as the Vita's */
	/* (17 December) the user: "in GoW II's subtitles and dialogues an RT shows over the text": the trigger was drawn
	 * 28 to 44 pixels high on a key 12 to 27 high, over the lines above and below it. Now as high as the key and a
	 * third (18 to 36 pixels), and said in the log with its place */
	float tk = (g_key.y1 - g_key.y0) * 0.65f;
	tk = tk < 9.f ? 9.f : tk > 18.f ? 18.f : tk;
	if (chest || g_key.digit == 2) {
		static unsigned said_t;
		if (said_t++ < 40u)
			xsdk_log_write("vita: GXM: RT on a key %.0fx%.0f at %.0f,%.0f (%s), %.0f high", g_key.x1 - g_key.x0,
				g_key.y1 - g_key.y0, g_key.x0, g_key.y0, chest ? "GoW II's L" : "a 2", tk * 2.f);
	}
	if (!gow2 && !g_key.big && g_key.digit == 2) {
		/* God of War's messages: the key its doors and chests show (the user: "use the same RT icon as on the doors") */
		float hh = fminf((g_key.y1 - g_key.y0) * 0.75f, 13.f);
		gxm_gpu_name(cx - hh * 2.f, cy - hh, cx + hh * 2.f, cy + hh, g_key.letter, g_key.alpha, &g_key.st);
		return;
	}
	if (chest) {
		gxm_gpu_trigger(cx - tk, cy - tk, cx + tk, cy + tk, 1, g_key.alpha, &g_key.st);
	} else if (g_key.digit == 2)
		gxm_gpu_trigger(cx - tk, cy - tk, cx + tk, cy + tk, g_key.letter, g_key.alpha, &g_key.st);
	else {
		if (g_key.digit && !g_key.big)
			h *= 0.85f; /* (two of them side by side in a message touched) */
		gxm_gpu_key(cx - h, cy - h * 0.5f, cx + h, cy + h * 0.5f, g_key.letter, g_key.alpha, &g_key.st);
	}
}

/* ---- GoW II's "L1 + R1" (the HUD's clip "L1-R1": the keys to press together or in turns) as LB + RB ----
 * The clip, as drawn each frame: a red plate (147 indices, a 64x64 texture, 180x36), then for each key, R1 first, its
 * dark side (51 indices, 55x8, not while the key is pressed), its face in two halves (39 and 42 indices, 64x8), and its
 * label in the font, the digit and then the letter, each after its shadow; the "+" last. The halves move up and down as
 * the keys are pressed. On the plate, the sides, faces and labels are left out and the Xbox button is drawn on the face
 * at the label's letter, so it moves with the key. */
static struct {
	uint32_t frame, target;
	float x0, y0, x1, y1;     /* the plate */
	float kx0, ky0, kx1, ky1; /* the face of the key being drawn */
	bool face;
	int digit;
} g_pair;

static bool replace_key_pair(DrawCtx *d, uint32_t vp, uint32_t index_type, uint32_t indices, uint32_t count,
	const float *mp, const float ucol[4])
{
	GxmSoftState *s = d->s;
	static int gow2 = -1;
	if (gow2 < 0)
		gow2 = !strcmp(gow_vita_program(), "gow2");
	if (!gow2 || d->vp.model || !d->fp.textured)
		return false;
	bool plate = count == 147u, on = g_pair.frame == g_frame && g_pair.target == s->target;
	if (!plate && !(on && (count == 51u || count == 39u || count == 42u || count == 6u)))
		return false;
	uint32_t tw = s->textures[0][2] & 0xFFFFu, th = s->textures[0][2] >> 16;
	if (plate && (tw != 64u || th != 64u))
		return false;
	bool u32 = index_type == 0x01000000u;
	float lx = 1e9f, ly = 1e9f, hx = -1e9f, hy = -1e9f, su = 0.f, sv = 0.f;
	for (uint32_t i = 0; i < count; ++i) {
		Vtx t;
		if (!vertex(d, vp, u32 ? RD32(indices + i * 4u) : RD16(indices + i * 2u), mp, ucol, &t))
			return false;
		lx = fminf(lx, t.x); hx = fmaxf(hx, t.x); ly = fminf(ly, t.y); hy = fmaxf(hy, t.y);
		su += t.u;
		sv += t.v;
	}
	float w = hx - lx, h = hy - ly, cx = (lx + hx) * 0.5f, cy = (ly + hy) * 0.5f;
	if (plate) {
		if (w > h * 3.5f && w < h * 7.f && w > (float)s->target_width * 0.1f && w < (float)s->target_width * 0.5f) {
			g_pair.frame = g_frame;
			g_pair.target = s->target;
			g_pair.x0 = lx; g_pair.y0 = ly; g_pair.x1 = hx; g_pair.y1 = hy;
			g_pair.face = false;
		}
		return false; /* (drawn) */
	}
	if (cx < g_pair.x0 || cx > g_pair.x1 || cy < g_pair.y0 - 6.f || cy > g_pair.y1 + 6.f)
		return false;
	if (count == 51u)
		return tw <= 8u && th <= 8u;
	if (count == 39u || count == 42u) {
		if (tw != 64u || th != 8u)
			return false;
		if (count == 39u || !g_pair.face) { /* the right half, first */
			g_pair.kx0 = lx; g_pair.ky0 = ly; g_pair.kx1 = hx; g_pair.ky1 = hy;
			g_pair.face = true;
			g_pair.digit = 0;
		} else {
			g_pair.kx0 = fminf(g_pair.kx0, lx); g_pair.kx1 = fmaxf(g_pair.kx1, hx);
			g_pair.ky0 = fminf(g_pair.ky0, ly); g_pair.ky1 = fmaxf(g_pair.ky1, hy);
		}
		return true;
	}
	if (!g_pair.face || tw < 128u || cx < g_pair.kx0 || cx > g_pair.kx1)
		return false;
	int letter = key_of_uv(su / 6.f, sv / 6.f), digit = digit_of_uv(su / 6.f, sv / 6.f);
	if (letter < 0 && !digit)
		return false;
	if (digit) {
		g_pair.digit = digit;
		return true;
	}
	if (ucol[0] + ucol[1] + ucol[2] < 0.9f)
		return true; /* the letter's shadow */
	float mx = (g_pair.kx0 + g_pair.kx1) * 0.5f, my = (g_pair.ky0 + g_pair.ky1) * 0.5f, kw = g_pair.kx1 - g_pair.kx0;
	GxmGpuDraw st = {.clip_x0 = s->clip_x0, .clip_y0 = s->clip_y0, .clip_x1 = s->clip_x1, .clip_y1 = s->clip_y1};
	static unsigned said;
	if (said++ < 4u)
		xsdk_log_write("vita: GXM: \"L1 + R1\" key %.0fx%.0f at %.0f,%.0f as %s", kw, g_pair.ky1 - g_pair.ky0, g_pair.kx0,
			g_pair.ky0, g_pair.digit == 2 ? letter ? "RT" : "LT" : letter ? "RB" : "LB");
	if (g_pair.digit == 2)
		gxm_gpu_trigger(mx - kw * 0.3f, my - kw * 0.3f, mx + kw * 0.3f, my + kw * 0.3f, letter, ucol[3], &st);
	else { /* (gxm_gpu_key draws a box h high at 1.6 h + 4, twice as wide: here as wide as the key) */
		float kh = kw * 0.27f;
		gxm_gpu_key(mx - kh, my - kh * 0.5f, mx + kh, my + kh * 0.5f, letter, ucol[3], &st);
	}
	g_pair.face = false;
	return true;
}

/* ---- GoW II's "L3 + R3" (the HUD's clip "L3-R3": Rage of the Titans, the Kraken) as LS + RS ----
 * The clip, as drawn each frame: for each key a ball (a 64x64 texture, about 59x45, in three layers: 40%, a dark 20%,
 * 65%), its label in the font (the letter and the "3", each after its shadow), and the "+" between them. A ball whose
 * letter (L or R) and "3" were read on it becomes the Xbox stick (LS, RS: the user: "L3+R3 shows in the Kraken fight,
 * replace it with LS+RS as the Xbox has it") from the next frame on, its layers and label left out; the "+" stays */
static struct {
	float cx, cy, w, h;
	int stick, letter;       /* stick: 2 LS, 3 RS once read; letter: the letter read on it this frame, -1 none */
	bool three;              /* its "3" read this frame */
	uint32_t frame, target, drawn;
} g_sticks[4];

static bool replace_stick_pair(DrawCtx *d, uint32_t vp, uint32_t index_type, uint32_t indices, uint32_t count,
	const float *mp, const float ucol[4])
{
	GxmSoftState *s = d->s;
	static int gow2 = -1;
	if (gow2 < 0)
		gow2 = !strcmp(gow_vita_program(), "gow2");
	if (!gow2 || count != 6u || d->vp.model || !d->fp.textured)
		return false;
	uint32_t tw = s->textures[0][2] & 0xFFFFu, th = s->textures[0][2] >> 16;
	bool ball = tw == 64u && th == 64u, glyph = tw == 256u && th == 256u;
	if (!ball && !glyph)
		return false;
	if (glyph) { /* (only near a ball of this frame) */
		bool near = false;
		for (int k = 0; k < 4 && !near; ++k)
			near = g_sticks[k].frame == g_frame && g_sticks[k].target == s->target;
		if (!near)
			return false;
	}
	bool u32 = index_type == 0x01000000u;
	float lx = 1e9f, ly = 1e9f, hx = -1e9f, hy = -1e9f, su = 0.f, sv = 0.f;
	for (uint32_t i = 0; i < count; ++i) {
		Vtx t;
		if (!vertex(d, vp, u32 ? RD32(indices + i * 4u) : RD16(indices + i * 2u), mp, ucol, &t))
			return false;
		lx = fminf(lx, t.x); hx = fmaxf(hx, t.x); ly = fminf(ly, t.y); hy = fmaxf(hy, t.y);
		su += t.u;
		sv += t.v;
	}
	float w = hx - lx, h = hy - ly, cx = (lx + hx) * 0.5f, cy = (ly + hy) * 0.5f;
	if (ball) {
		bool grey = fabsf(ucol[0] - ucol[1]) < 0.02f && fabsf(ucol[1] - ucol[2]) < 0.02f && ucol[0] > 0.7f;
		/* (a HUD clip's: 2D and on bones, as the game's animated prompts; no particle) */
		if (!grey || !d->vp.skinned || w < 30.f || w > 130.f || h < w * 0.6f || h > w * 0.95f)
			return false;
		int k, free_k = -1, old_k = 0;
		for (k = 0; k < 4; ++k) {
			if (g_sticks[k].target == s->target && g_frame - g_sticks[k].frame <= 30u && fabsf(g_sticks[k].cx - cx) < 15.f &&
				fabsf(g_sticks[k].cy - cy) < 15.f && fabsf(g_sticks[k].w - w) < w * 0.3f)
				break;
			if (free_k < 0 && (!g_sticks[k].frame || g_frame - g_sticks[k].frame > 30u))
				free_k = k;
			if ((!g_sticks[k].stick && g_sticks[old_k].stick) || (!g_sticks[k].stick == !g_sticks[old_k].stick &&
				g_sticks[k].frame < g_sticks[old_k].frame))
				old_k = k; /* (one not read first) */
		}
		if (k == 4) {
			k = free_k >= 0 ? free_k : old_k;
			g_sticks[k].stick = 0;
		}
		if (g_sticks[k].frame != g_frame) {
			g_sticks[k].letter = -1;
			g_sticks[k].three = false;
		}
		g_sticks[k].cx = cx; g_sticks[k].cy = cy; g_sticks[k].w = w; g_sticks[k].h = h;
		g_sticks[k].frame = g_frame;
		g_sticks[k].target = s->target;
		/* the other key's ball, beside a ball read (the same size and height, one to three widths away): the other stick,
		 * its label or not (the PC's picture of the clip had the "R3" not drawn) */
		for (int j = 0; j < 4 && !g_sticks[k].stick; ++j)
			if (j != k && g_sticks[j].stick && g_sticks[j].target == s->target && g_frame - g_sticks[j].frame <= 2u &&
				fabsf(g_sticks[j].cy - cy) < 10.f && fabsf(g_sticks[j].w - w) < w * 0.2f && fabsf(g_sticks[j].cx - cx) > w &&
				fabsf(g_sticks[j].cx - cx) < w * 3.f)
				g_sticks[k].stick = g_sticks[j].stick == 2 ? 3 : 2;
		if (!g_sticks[k].stick)
			return false; /* (drawn: not read yet) */
		if (g_sticks[k].drawn != g_frame) { /* at its first layer (40%: as opaque as the game's three) */
			g_sticks[k].drawn = g_frame;
			float r = h * 0.62f;
			GxmGpuDraw st = {.clip_x0 = s->clip_x0, .clip_y0 = s->clip_y0, .clip_x1 = s->clip_x1, .clip_y1 = s->clip_y1};
			gxm_gpu_trigger(cx - r, cy - r, cx + r, cy + r, g_sticks[k].stick, fminf(ucol[3] * 2.5f, 1.f), &st);
		}
		return true;
	}
	for (int k = 0; k < 4; ++k) {
		if (g_sticks[k].frame != g_frame || g_sticks[k].target != s->target || cx < g_sticks[k].cx - g_sticks[k].w * 0.5f ||
			cx > g_sticks[k].cx + g_sticks[k].w * 0.5f || cy < g_sticks[k].cy - g_sticks[k].h * 0.5f ||
			cy > g_sticks[k].cy + g_sticks[k].h * 0.5f)
			continue;
		float u = su / 6.f, v = sv / 6.f;
		int letter = key_of_uv(u, v);
		bool three = fabsf(u - 0.531f) < 0.03f && fabsf(v - 0.555f) < 0.04f; /* the font's "3" */
		if (letter >= 0)
			g_sticks[k].letter = letter;
		g_sticks[k].three |= three;
		if (!g_sticks[k].stick && g_sticks[k].letter >= 0 && g_sticks[k].three) {
			g_sticks[k].stick = 2 + g_sticks[k].letter;
			static unsigned said;
			if (said++ < 6u)
				xsdk_log_write("vita: GXM: \"%c3\" ball %.0fx%.0f at %.0f,%.0f as %s", g_sticks[k].letter ? 'R' : 'L',
					g_sticks[k].w, g_sticks[k].h, g_sticks[k].cx - g_sticks[k].w * 0.5f, g_sticks[k].cy - g_sticks[k].h * 0.5f,
					g_sticks[k].letter ? "RS" : "LS");
		}
		return g_sticks[k].stick != 0; /* the label, once the stick shows */
	}
	return false;
}

/* true when the draw is part of a key and was replaced */
static bool replace_key_icon(DrawCtx *d, uint32_t vp, uint32_t index_type, uint32_t indices, uint32_t count,
	const float *mp, const float ucol[4])
{
	GxmSoftState *s = d->s;
	if (!d->fp.textured || d->vp.model || !(count == 69u || count == 63u || count == 51u ||
		(count == 81u && (g_key.held || (g_key_seen.tap && g_frame - g_key_seen_frame < 60u))) ||
		(count == 6u && (g_key.held || g_frame - g_key_seen_frame < 60u)))) {
		if (g_key.held)
			key_emit(s, "");
		return false;
	}
	bool u32 = index_type == 0x01000000u;
	float lx = 1e9f, ly = 1e9f, hx = -1e9f, hy = -1e9f, su = 0.f, sv = 0.f;
	for (uint32_t i = 0; i < count; ++i) {
		Vtx t;
		uint32_t ix = u32 ? RD32(indices + i * 4u) : RD16(indices + i * 2u);
		if (!vertex(d, vp, ix, mp, ucol, &t)) {
			if (g_key.held)
				key_emit(s, "");
			return false;
		}
		lx = fminf(lx, t.x); hx = fmaxf(hx, t.x); ly = fminf(ly, t.y); hy = fmaxf(hy, t.y);
		su += t.u;
		sv += t.v;
	}
	uint32_t tw = s->textures[0][2] & 0xFFFFu, th = s->textures[0][2] >> 16;
	/* (the wide key's "R" has a leg and a shadow 4 pixels under the box: not taken for its label, the key stayed as the
	 * PlayStation's) */
	/* a key pressed again and again: at a press the game draws its box another way, and the label ("R2") alone was
	 * left on the screen (the user's video: "RT" and "R2" in turns). A label where a key was taken a moment ago is
	 * that key's */
	/* (the console, pressing RT again and again: "R2" still came back now and then, the label alone more than 20 frames
	 * after the last box at rest. The window is 60 frames, and each label or lit box taken here starts it again) */
	/* (16 December, the end of the game: the pressed key's "R2" in the gold font with its shadow, a few pixels off the
	 * box at rest, 4-6 frames after it, was left as drawn ("at a key's place, not taken"). A key's letter or digit is
	 * taken 8 pixels around the box) */
	int glyph_key = -1, glyph_digit = 0;
	if (count == 6u && tw >= 128u) {
		glyph_key = key_of_uv(su / (float)count, sv / (float)count);
		glyph_digit = digit_of_uv(su / (float)count, sv / (float)count);
	}
	bool key_glyph = glyph_key >= 0 || glyph_digit;
	float near = key_glyph ? 8.f : 3.f;
	float mu = su / (float)count, mv = sv / (float)count;
	/* the font's space (a pixel at uv 0.916 0.928). (It had been taken for an L: by a key in a message it made an "LT" or
	 * an "RT" over the text.) It neither labels a key nor ends it */
	if (count == 6u && tw >= 128u && mu >= 0.895f && mv >= 0.905f && mu <= 0.94f && mv <= 0.955f && hx - lx < 4.f && hy - ly < 4.f)
		return false;
	/* (20 December, the console: "the RT shows in the weapons' and magics' upgrade menu, over the orbs' count") GoW II's
	 * count lies where its key does (62x27 at 58,328): opened within the 60 frames, any of its digits was the key's label,
	 * and no letter read on a wide key is an "RT"; each frame's started the 60 again. Only an L or an R brings the key back
	 * (its digit or "T" follows it), and in God of War, whose count is elsewhere, the 1 or the 2 too */
	/* (21 December, the console: "LT shows in God of War's upgrade menu") the "L" of a weapon's "Lv 1" lies just under the
	 * door key's place (13x9 at 95,356, the key 62x27 at 58,328) and brought it back as an L: a key's own letter has its
	 * middle in the box, and is the one it had */
	static int gow1 = -1;
	if (gow1 < 0)
		gow1 = !strcmp(gow_vita_program(), "gow1");
	const float mid_x = (lx + hx) * 0.5f, mid_y = (ly + hy) * 0.5f;
	/* a letter in a word: the glyph drawn just before it (its shadow aside) lies at its left on the same line (touching
	 * it: the dialogues' letters overlap a few pixels), its middle left of the key's box. A key's label follows its box, or its own shadow */
	static struct { float lx, ly, hx, hy; uint32_t frame, target; } prev_glyph;
	bool in_word = false;
	if (count == 6u && tw >= 128u) {
		in_word = prev_glyph.frame == g_frame && prev_glyph.target == s->target && fabsf(prev_glyph.ly - ly) < 4.f &&
			prev_glyph.lx < lx - 4.f && prev_glyph.hx < hx - 2.f && prev_glyph.hx >= lx - 8.f && prev_glyph.hx - prev_glyph.lx > 4.f &&
			(prev_glyph.lx + prev_glyph.hx) * 0.5f < g_key_seen.x0 + 4.f;
		prev_glyph.lx = lx; prev_glyph.ly = ly; prev_glyph.hx = hx; prev_glyph.hy = hy;
		prev_glyph.frame = g_frame;
		prev_glyph.target = s->target;
	}
	const bool its_own = !in_word && mid_x >= g_key_seen.x0 && mid_x <= g_key_seen.x1 && mid_y >= g_key_seen.y0 && mid_y <= g_key_seen.y1 &&
		(glyph_key < 0 || g_key_seen_letter < 0 || glyph_key == g_key_seen_letter);
	if (count == 6u && its_own && (glyph_key >= 0 || (gow1 && glyph_digit)) && !g_key.held && tw >= 128u && g_frame - g_key_seen_frame < 60u && g_key_seen.target == s->target &&
		lx >= g_key_seen.x0 - near && hx <= g_key_seen.x1 + near && ly >= g_key_seen.y0 - near &&
		hy <= g_key_seen.y1 + (g_key_seen.big ? 8.f : 3.f) + (key_glyph ? 5.f : 0.f)) {
		g_key = g_key_seen;
		g_key.label = false;
		g_key.letter = -1;
		g_key.digit = 0;
		static unsigned said;
		if (said++ < 6u)
			xsdk_log_write("vita: GXM: a key's label without its box at %.0f,%.0f: the key seen %u frames ago", lx, ly,
				(unsigned)(g_frame - g_key_seen_frame));
		g_key_seen_frame = g_frame;
	}
	/* a key pressed again and again (God of War's doors past the second hydra), at the press: the game leaves out its side
	 * (51 indices) and draws an orange glow (81 indices, 76x30 and 81x32 on the face's 69x27) and then the face. The glow
	 * was not the key's, and ended it; without a side the face and the label stayed the PlayStation's: "R2" under the RT */
	if (count == 81u && tw == 64u && th == 8u) {
		const bool held = g_key.held && g_key.tap;
		const float rx0 = held ? g_key.x0 : g_key_seen.x0, rx1 = held ? g_key.x1 : g_key_seen.x1, rw = rx1 - rx0;
		const bool same = (held || (!g_key.held && g_key_seen.tap && g_frame - g_key_seen_frame < 60u)) &&
			(held ? g_key.target : g_key_seen.target) == s->target && fabsf((lx + hx) - (rx0 + rx1)) < 12.f && hx - lx > rw * 0.9f &&
			hx - lx < rw * 1.4f && hy > g_key_seen.y0 - rw * 0.5f && ly < g_key_seen.y1 + 8.f;
		if (same && hx - lx > rw + 4.f)
			return true; /* the glow */
		if (same && !held) {
			g_key = g_key_seen;
			g_key.held = true;
			g_key.label = false;
			g_key.letter = -1;
			g_key.digit = 0;
			g_key.alpha = ucol[3];
			g_key.st = (GxmGpuDraw){.clip_x0 = s->clip_x0, .clip_y0 = s->clip_y0, .clip_x1 = s->clip_x1, .clip_y1 = s->clip_y1};
			g_key.y0 = ly;
			g_key.y1 = hy;
			g_key_seen_frame = g_frame;
			return true;
		}
	}
	float below = g_key.big ? 8.f : 3.f;
	bool in_box = g_key.held && g_key.target == s->target && lx >= g_key.x0 - near && hx <= g_key.x1 + near &&
		ly >= g_key.y0 - near && hy <= g_key.y1 + below + (key_glyph ? 5.f : 0.f);
	if ((count == 63u || count == 81u) && tw == 64u && th == 8u && g_key.held && !g_key.label &&
		(in_box || (g_key.tap && lx >= g_key.x0 - 3.f && hx <= g_key.x1 + 3.f))) {
		if (g_key.tap) { /* the pressed key's face, over its side */
			g_key.y0 = fminf(g_key.y0, ly);
			g_key.y1 = fmaxf(g_key.y1, hy);
		}
		return true;
	}
	if (count == 6u && in_box && tw >= 128u) {
		float u = su / (float)count, v = sv / (float)count;
		int letter = key_of_uv(u, v), digit = digit_of_uv(u, v);
		/* (the wide key's label: the letter, then "1" or "2" (the game's) or "T" (God of War's translations)) */
		if (!g_key.label && !g_key.big && letter < 0 && !digit) {
			/* not a key's label: the box is lost, the text drawn */
			static unsigned said;
			if (said++ < 8u)
				xsdk_log_write("vita: GXM: a key with a label at uv %.3f, %.3f not known (left as drawn): key %.0fx%.0f at "
					"%.0f,%.0f, texture %ux%u", u, v, g_key.x1 - g_key.x0, g_key.y1 - g_key.y0, g_key.x0, g_key.y0,
					(unsigned)tw, (unsigned)th);
			g_key.held = false;
			return false;
		}
		if (!g_key.label) {
			g_key.label = true;
			g_key.letter = -1;
			g_key.digit = 0;
			g_key.u = u;
			g_key.v = v;
			g_key.alpha = ucol[3];
			g_key.st = (GxmGpuDraw){.clip_x0 = s->clip_x0, .clip_y0 = s->clip_y0, .clip_x1 = s->clip_x1,
				.clip_y1 = s->clip_y1};
		}
		if (g_key.letter < 0 && letter >= 0)
			g_key.letter = g_key_seen_letter = letter;
		if (digit)
			g_key.digit = digit;
		/* (21 December, the user: "the caption says LB opens chests") a message's key, "RT" in letters, had no digit read and
		 * came out as the RB */
		else if (!g_key.big && key_t_of_uv(u, v))
			g_key.digit = 2;
		if (ucol[3] > g_key.alpha)
			g_key.alpha = ucol[3];
		return true;
	}
	if (g_key.held)
		key_emit(s, "");
	bool grey = fabsf(ucol[0] - ucol[1]) < 0.02f && fabsf(ucol[1] - ucol[2]) < 0.02f;
	float w = hx - lx, h = hy - ly;
	/* the Vita's key under 48x24. The PS TV's wider one (the chests', doors' and altars', 62x27) keeps its box; its
	 * label "R2" or "R1" becomes the Xbox button, "RT" (God of War's translations) the name alone (key_emit) */
	bool tap = count == 51u && ucol[0] > 0.05f && ucol[3] < 0.95f && w > h && w < 128.f;
	/* a key pressed lights up: its box lighter than at rest, where a key was a moment ago (left as the PlayStation's
	 * key, its "R2" showed at each press) */
	bool lit = !tap && count == 69u && tw == 4u && th == 4u && grey && ucol[0] >= 0.2f && g_frame - g_key_seen_frame < 60u &&
		g_key_seen.target == s->target && fabsf(lx - g_key_seen.x0) < 8.f && fabsf(ly - g_key_seen.y0) < 8.f &&
		fabsf(hx - g_key_seen.x1) < 8.f && fabsf(hy - g_key_seen.y1) < 8.f;
	if (lit) {
		static unsigned said;
		if (said++ < 6u)
			xsdk_log_write("vita: GXM: a key's box lit (%.2f) %.0fx%.0f at %.0f,%.0f: kept as the key", ucol[0], w, h, lx, ly);
	}
	/* (17 December, the console: GoW II's "L1 + R1" hint presses its keys, their boxes squashed to 55x8 with the
	 * letters above: taken for keys without a label and left out, the letters then read as the door's RB key's
	 * ("LT" and "L1" in turns, the user's video). A key's box is 10 pixels high at least) */
	if (tw == 4u && th == 4u && grey && (ucol[0] < 0.2f || lit) && w > 0.f && ((count == 69u && w < 100.f && h < 48.f && h >= 10.f) || tap)) {
		g_key.held = true;
		g_key.big = !tap && (w >= 48.f || h >= 24.f);
		g_key.tap = tap;
		g_key.label = false;
		g_key.letter = -1;
		g_key.digit = 0;
		g_key.alpha = ucol[3];
		g_key.st = (GxmGpuDraw){.clip_x0 = s->clip_x0, .clip_y0 = s->clip_y0, .clip_x1 = s->clip_x1, .clip_y1 = s->clip_y1};
		g_key.x0 = lx; g_key.y0 = ly; g_key.x1 = hx; g_key.y1 = hy;
		g_key.target = s->target;
		g_key_seen = g_key;
		g_key_seen_frame = g_frame;
		return true;
	}
	/* diagnostics: what else is drawn where a key was a moment ago (a pressed key's other look, if "R2" comes back) */
	if (g_frame - g_key_seen_frame < 60u && g_key_seen.target == s->target && lx >= g_key_seen.x0 - 8.f &&
		hx <= g_key_seen.x1 + 8.f && ly >= g_key_seen.y0 - 8.f && hy <= g_key_seen.y1 + 10.f) {
		static unsigned said;
		if (said++ < 12u)
			xsdk_log_write("vita: GXM: at a key's place, not taken: %u indices %.0fx%.0f at %.0f,%.0f, texture %ux%u, colour "
				"%.2f %.2f %.2f %.2f, %u frames after the key", (unsigned)count, w, h, lx, ly, (unsigned)tw, (unsigned)th,
				ucol[0], ucol[1], ucol[2], ucol[3], (unsigned)(g_frame - g_key_seen_frame));
	}
	return false;
}
#endif

#ifdef UI_XBOX
/* ---- GoW II's menu header ("L1 POWER UP R1") as LB / RB ----
 * GoW II draws the header as two halves of a 128x64 texture (136x58 on a 720x408 target, the balls in the art) and the
 * labels in the font on the balls: each letter's shadow, then the letter ("L", then "1"). The letters on the halves'
 * outer ends (a ball's place) are held back and the Xbox shoulder button drawn there, on the label's middle. */
static struct {
	float x0[2], y0[2], x1[2], y1[2];
	uint32_t at[2], target;
	bool seen[2];
} g_hdr;

static bool replace_header_label(DrawCtx *d, uint32_t vp, uint32_t index_type, uint32_t indices, uint32_t count,
	const float *mp, const float ucol[4])
{
	GxmSoftState *s = d->s;
	if (count != 6u || !d->fp.textured || d->vp.model)
		return false;
	uint32_t tw = s->textures[0][2] & 0xFFFFu, th = s->textures[0][2] >> 16;
	bool half = tw == 128u && th == 64u, font = tw == 256u && th == 256u;
	if (!half && !(font && ((g_hdr.seen[0] && g_vgen - g_hdr.at[0] < 3000u) ||
		(g_hdr.seen[1] && g_vgen - g_hdr.at[1] < 3000u))))
		return false;
	bool u32 = index_type == 0x01000000u;
	float lx = 1e9f, ly = 1e9f, hx = -1e9f, hy = -1e9f, su = 0.f, sv = 0.f;
	for (uint32_t i = 0; i < count; ++i) {
		Vtx t;
		uint32_t ix = u32 ? RD32(indices + i * 4u) : RD16(indices + i * 2u);
		if (!vertex(d, vp, ix, mp, ucol, &t))
			return false;
		lx = fminf(lx, t.x); hx = fmaxf(hx, t.x); ly = fminf(ly, t.y); hy = fmaxf(hy, t.y);
		su += t.u;
		sv += t.v;
	}
	float W = (float)s->target_width, H = (float)s->target_height;
	if (half) {
		/* the halves: white, wide, at the top; the left one first */
		if (ucol[0] > 0.9f && ucol[1] > 0.9f && ucol[2] > 0.9f && hy < H * 0.25f && hx - lx > W * 0.12f &&
			hx - lx < W * 0.3f) {
			int k = g_hdr.seen[0] && g_vgen - g_hdr.at[0] < 64u && lx > g_hdr.x0[0] ? 1 : 0;
			g_hdr.x0[k] = lx; g_hdr.y0[k] = ly; g_hdr.x1[k] = hx; g_hdr.y1[k] = hy;
			g_hdr.at[k] = g_vgen;
			g_hdr.seen[k] = true;
			g_hdr.target = s->target;
			if (k == 0)
				g_hdr.seen[1] = false;
		}
		return false;
	}
	if (s->target != g_hdr.target)
		return false;
	float u = su / 6.f, v = sv / 6.f;
	int letter = key_of_uv(u, v), digit = digit_of_uv(u, v);
	if (letter < 0 && !digit)
		return false;
	/* on a ball: the outer 30% of the left half, or of the right one */
	bool on = false;
	for (int k = 0; k < 2 && !on; ++k) {
		if (!g_hdr.seen[k] || g_vgen - g_hdr.at[k] >= 3000u)
			continue;
		float w = g_hdr.x1[k] - g_hdr.x0[k];
		bool inside = lx >= g_hdr.x0[k] - 2.f && hx <= g_hdr.x1[k] + 2.f && ly >= g_hdr.y0[k] - 2.f &&
			hy <= g_hdr.y1[k] + 2.f;
		bool left = !g_hdr.seen[1] || g_hdr.x0[k] <= g_hdr.x0[1 - k];
		on = inside && (left ? hx <= g_hdr.x0[k] + w * 0.35f : lx >= g_hdr.x1[k] - w * 0.35f);
	}
	if (!on)
		return false;
	/* the shadow (dark) and the digit: dropped; the letter itself: the button, on the label (letter and digit) */
	if (letter >= 0 && ucol[0] + ucol[1] + ucol[2] > 0.9f) {
		float cx = (lx + hx + 10.f * W / 720.f) * 0.5f, cy = (ly + hy) * 0.5f, h = 11.f * H / 408.f;
		static unsigned said;
		if (said++ < 4u)
			xsdk_log_write("vita: GXM: GoW II header label at %.0f,%.0f: %s", lx, ly, letter ? "RB" : "LB");
		GxmGpuDraw st = {.clip_x0 = s->clip_x0, .clip_y0 = s->clip_y0, .clip_x1 = s->clip_x1, .clip_y1 = s->clip_y1};
		gxm_gpu_key(cx - h, cy - h * 0.5f, cx + h, cy + h * 0.5f, letter, ucol[3], &st);
	}
	return true;
}
#endif

#ifdef UI_XBOX
/* ---- the menu headers' L / R balls ("L POWER-UP R") as LB / RB ----
 * GoW draws each ball as a quad of a 64x64 texture (the ball and its spike, about 75x34 on a 720x408 target, white),
 * then a letter of its font on it and the letter's shadow. The letter and shadow are held back and the Xbox shoulder
 * button is drawn on the ball in their place; the letter's place in the font tells L or R (key_of_uv). */
static struct {
	bool held, after;
	float x0, y0, x1, y1;
	uint32_t target;
} g_ball;

static bool replace_header_ball(DrawCtx *d, uint32_t vp, uint32_t index_type, uint32_t indices, uint32_t count,
	const float *mp, const float ucol[4])
{
	GxmSoftState *s = d->s;
	uint32_t tw = s->textures[0][2] & 0xFFFFu, th = s->textures[0][2] >> 16;
	bool ball = tw == 64u && th == 64u, letter = tw == 256u && th == 256u && (g_ball.held || g_ball.after);
	if (count != 6u || !d->fp.textured || d->vp.model || !(ball || letter)) {
		g_ball.held = g_ball.after = false;
		return false;
	}
	bool u32 = index_type == 0x01000000u;
	float lx = 1e9f, ly = 1e9f, hx = -1e9f, hy = -1e9f, su = 0.f, sv = 0.f;
	for (uint32_t i = 0; i < count; ++i) {
		Vtx t;
		uint32_t ix = u32 ? RD32(indices + i * 4u) : RD16(indices + i * 2u);
		if (!vertex(d, vp, ix, mp, ucol, &t))
			return false;
		lx = fminf(lx, t.x); hx = fmaxf(hx, t.x); ly = fminf(ly, t.y); hy = fmaxf(hy, t.y);
		su += t.u;
		sv += t.v;
	}
	float th_ = (float)s->target_height, bw = hx - lx, bh = hy - ly;
	bool in_box = g_ball.target == s->target && lx >= g_ball.x0 - 2.f && hx <= g_ball.x1 + 2.f &&
		ly >= g_ball.y0 - 2.f && hy <= g_ball.y1 + 2.f;
	if (g_ball.after) {
		/* the letter's shadow, and the rest of the label: the PS TV's "L1" / "R1" draw a "1" after the letter (and
		 * its shadow), which stayed over the Xbox button */
		if (in_box && tw == 256u && th == 256u)
			return true;
		g_ball.after = false;
	}
	if (g_ball.held && in_box && tw == 256u && th == 256u) {
		g_ball.held = false;
		int key = key_of_uv(su / 6.f, sv / 6.f);
		static unsigned said;
		if (said++ < 8u)
			xsdk_log_write("vita: GXM: header ball letter at uv %.3f, %.3f: %s", su / 6.f, sv / 6.f,
				key < 0 ? "not known (left)" : key ? "RB" : "LB");
		if (key < 0)
			return false;
		/* the shoulder button (2:1) on the ball, centred on the letter: about 0.7 of the ball's height (gxm_gpu_key
		 * draws a box h high at 1.6 h + 4) */
		/* on the letter (its right edge, the PS TV's "L1"'s middle, put LB over the menu's title) */
		float cx = (lx + hx) * 0.5f, cy = (ly + hy) * 0.5f, h = (g_ball.y1 - g_ball.y0) * 0.31f;
		GxmGpuDraw st = {.clip_x0 = s->clip_x0, .clip_y0 = s->clip_y0, .clip_x1 = s->clip_x1, .clip_y1 = s->clip_y1};
		gxm_gpu_key(cx - h, cy - h * 0.5f, cx + h, cy + h * 0.5f, key, ucol[3], &st);
		g_ball.after = true;
		return true;
	}
	g_ball.held = false;
	if (tw == 64u && th == 64u && ucol[0] > 0.9f && ucol[1] > 0.9f && ucol[2] > 0.9f && th_ > 0.f && hy < th_ * 0.2f &&
		bw > bh * 1.6f && bw < bh * 2.8f && bh > th_ * 0.05f && bh < th_ * 0.14f) {
		g_ball.held = true;
		g_ball.x0 = lx; g_ball.y0 = ly; g_ball.x1 = hx; g_ball.y1 = hy;
		g_ball.target = s->target;
	}
	return false;
}
#endif

/* ---- the title-safe area ----
 * GoW II's PS TV menus put their button prompts ("A = Select   Y = Back") on the screen's very edge, bottom left: the
 * Vita's screen shows all of it, a television's overscan cut the A button (the user: "the start screen cuts the A
 * button"). A draw lying wholly in that strip (its middle in the lowest seventh, the left half) moves into the title-safe area, as an
 * Xbox 360 game's prompts sit: 4.5% of the width right, 3.5% of the height up. GoW I keeps its prompts inside. */
static void safe_area(DrawCtx *d, uint32_t vp, uint32_t index_type, uint32_t indices, uint32_t count, const float *mp,
	const float ucol[4])
{
	GxmSoftState *s = d->s;
	g_safe_dx = g_safe_dy = 0.f;
	static int gow2 = -1;
	if (gow2 < 0)
		gow2 = !strcmp(gow_vita_program(), "gow2");
	float W = (float)s->target_width, H = (float)s->target_height;
	/* the prompts are 2D (letters, the button's disc and symbol): never a model. Every model's box, worked out on the
	 * CPU, cost GoW II 130 ms a frame in combat (5 fps) */
	if (!gow2 || d->vp.model || count > 300u || count < 3u || W < 600.f || H < 300.f)
		return;
	bool u32 = index_type == 0x01000000u;
	float lx = 1e9f, ly = 1e9f, hx = -1e9f, hy = -1e9f;
	{
		/* the first vertex outside the strip: not a prompt */
		Vtx t;
		if (!vertex_compute(d, vp, u32 ? RD32(indices) : RD16(indices), mp, ucol, &t) || t.y < H * 0.80f ||
			t.x > W * 0.62f)
			return;
	}
	for (uint32_t i = 0; i < count; ++i) {
		Vtx t;
		uint32_t ix = u32 ? RD32(indices + i * 4u) : RD16(indices + i * 2u);
		if (!vertex_compute(d, vp, ix, mp, ucol, &t))
			return;
		lx = fminf(lx, t.x); hx = fmaxf(hx, t.x); ly = fminf(ly, t.y); hy = fmaxf(hy, t.y);
	}
	/* by the middle of the draw: a line's button (taller) and its letters move together (by the top, the power-up
	 * menu's "= Voltar" moved and its button, reaching higher, stayed, over the letters) */
	if (!((ly + hy) * 0.5f >= H * 0.86f && ly >= H * 0.80f && hy <= H + 2.f && lx >= -2.f && lx < W * 0.5f &&
		hx <= W * 0.62f))
		return;
	/* only on a screen whose prompts touch the edge (the start screen's, from 23 px): the power-up menu's ("Y = Voltar",
	 * from the middle) is inside, and moving its buttons and not its letters put the buttons over the letters. The
	 * draws of the frame before the edge's count (the prompts come in the same order each frame) */
	/* (17 December) the user: "when I upgrade a weapon or a magic, the menu's texts and icons distort and move": an
	 * upgrade's flash or flying pieces touching the left edge counted as the start screen's prompts, and the menu's
	 * lower-left pieces moved, some and not others. Now only a piece of a prompt's size marks the edge (a button's
	 * disc or a word: under 15% of the width, 12% of the height). (The first try, 12% and 8%, left out GoW II's
	 * "L1 + R1" hint, its pieces 73x33 and 78x35 on the edge: some of it moved and some not, its letters off their
	 * boxes, and the L was read as another key's label: "LT" and the PlayStation's "L1" in turns, the user's video) */
	static uint32_t edge_at;
	static bool edge_seen;
	if (lx < W * 0.05f && hx - lx < W * 0.15f && hy - ly < H * 0.12f) {
		edge_at = g_vgen;
		edge_seen = true;
	} else if (lx < W * 0.05f) {
		static unsigned said_big;
		if (said_big++ < 8u)
			xsdk_log_write("vita: GXM: a piece %.0fx%.0f at %.0f,%.0f on the left edge, bottom: not a prompt (nothing moved for it)",
				hx - lx, hy - ly, lx, ly);
	}
	if (!edge_seen || g_vgen - edge_at > 4000u)
		return;
	g_safe_dx = W * 0.045f;
	g_safe_dy = -H * 0.035f;
	static unsigned said;
	if (said++ < 4u)
		xsdk_log_write("vita: GXM: prompt at %.0f,%.0f-%.0f,%.0f moved into the title-safe area", lx, ly, hx, hy);
}

/* diagnostics: each kind of small flat model piece (a PlayStation symbol's shape) said once in the log, with its colour,
 * size and place, so that the symbols of the PS TV's prompts (quick time events, "R1" to open) can be told apart */
static void symbol_seen(DrawCtx *d, uint32_t count, float lx, float ly, float hx, float hy, const float ucol[4], bool flat,
	bool in_disc)
{
	static uint32_t seen[96];
	static unsigned n;
	if (!flat || n >= 96u || count > 300u)
		return;
	uint32_t key = count << 12 | (uint32_t)(ucol[0] * 7.f + 0.5f) << 8 | (uint32_t)(ucol[1] * 7.f + 0.5f) << 4 |
		(uint32_t)(ucol[2] * 7.f + 0.5f);
	for (unsigned k = 0; k < n; ++k)
		if (seen[k] == key)
			return;
	seen[n++] = key;
	xsdk_log_write("vita: GXM: flat piece %u indices, %.0fx%.0f at %.0f,%.0f, colour %.2f %.2f %.2f %.2f, %s, %s",
		(unsigned)count, hx - lx, hy - ly, lx, ly, ucol[0], ucol[1], ucol[2], ucol[3],
		button_of_symbol(count) >= 0 ? "a known symbol" : "not a known symbol", in_disc ? "on a disc" : "alone");
	(void)d;
}

/* God of War's Rage of the Gods meter, bottom right: its blue and green pieces (27 and 30 indices, as the triangle and
 * the cross) are no prompts */
static bool in_rage_corner(const GxmSoftState *s, float cx, float cy)
{
	static int gow1 = -1;
	if (gow1 < 0)
		gow1 = !strcmp(gow_vita_program(), "gow1");
	return gow1 && s->clip_x1 > 200u && s->clip_y1 > 200u && cx > (float)s->clip_x1 * 0.8f && cy > (float)s->clip_y1 * 0.7f;
}

#ifdef UI_XBOX
/* ---- the quick time events' prompts (PS TV), as animated Xbox buttons seen through ----
 * GoW II draws a quick time event's symbol large over the scene (about 60x44 on a 720x408 target) in layers of flat
 * pieces, each frame, shrinking as it pulses: the square pink (36 and 24 indices), the cross blue (87, a black 51,
 * blue 48s), the triangle green (36, a black 36, 33s); the circle red. Each layer had become an opaque Xbox button (the
 * user: "the QTE buttons cover too much") or stayed a PlayStation symbol. Now the first coloured layer draws one Xbox
 * button, 60% opaque, at its place and size (the game's pulse kept), and the layers after it on the same spot in
 * that frame are left out. Every button faces the player and is pressed in and out (a ring of dots went round it: the
 * user took it for a loading sign, and it's gone; the B turned round as the game's circle does, and no longer does: the
 * user, of the prompts to press again and again: "fix the buttons that keep turning").
 * God of War's clips (the HUD's XButtonGreek, CircleButtonGreek, ...: their symbols in one layer each, the cross 78
 * indices, the circle 204, the triangle and the square 36) lie on a stone disc, a 64x64 picture at 50%, whose size the
 * button takes. (GoW II's lie on one too, white, and its circle has three layers: 204, a black 228, 207 indices.)
 * Its XButtonPress ("tap the circle": the ring of 288 indices in orange, pressed flat and back) is a B
 * pressed as the ring is. The analog stick (WiggleStick: a head of 96 indices with 57 inside, grey to red as it leans,
 * and a stem) and the arrows to turn it (gold: 198, 102, GoW II's 9 to 84) are no PlayStation signs: left as they are
 * (the stick had been taken for an R2 key and became an RT). The R2 key pressed again and again (R2ButtonPress) is
 * replace_key_icon's. */
uint64_t gow_hle_now_us(void);

static struct {
	bool on;
	float x0, y0, x1, y1, r;
	uint32_t frame, target;
} g_qte;

static struct { /* the stone disc drawn last */
	float x0, y0, x1, y1;
	bool gow2; /* GoW II's: a white 64x64 picture, so said of any such; only its size is used */
	uint32_t frame, target;
} g_stone;

/* a layer's colour: 0 A (blue), 1 B (red), 2 X (pink), 3 Y (green); 4 dark (a shadow layer); -1 other */
static int qte_colour(const float c[4]);
/* (20 December, the console's photos: the prompt to press the circle again and again still had its disc behind the B
 * and a red smear on both sides) true for a plate (64x64) or a quarter of the glow (128x128) of GoW II's prompt whose
 * button shows: the glow's four quarters meet at the prompt's middle and grow outwards, so their own middles leave its
 * place, and the title-safe area moved the lower right one away (g_safe_dx: taken back here). A prompt's plates come
 * before its button: in the first two frames they are left out, as nothing tells yet which button follows */
static bool qte_plate(GxmSoftState *s, uint32_t count, uint32_t tw, uint32_t th, float lx, float ly, float hx, float hy)
{
	static struct { uint32_t frame, first, target; } plate;
	static int gow2 = -1;
	if (gow2 < 0)
		gow2 = !strcmp(gow_vita_program(), "gow2");
	const bool disc = tw == 64u && th == 64u, glow = tw == 128u && th == 128u;
	if (!gow2 || count != 6u || !(disc || glow) || hx - lx < 24.f || hx - lx > 170.f || hy - ly < 12.f || hy - ly > 90.f)
		return false;
	lx -= g_safe_dx; hx -= g_safe_dx;
	ly -= g_safe_dy; hy -= g_safe_dy;
	const float cx = (g_qte.x0 + g_qte.x1) * 0.5f, cy = (g_qte.y0 + g_qte.y1) * 0.5f;
	if (g_qte.on && g_qte.target == s->target && g_frame - g_qte.frame <= 45u && cx > lx - 14.f && cx < hx + 14.f &&
		cy > ly - 14.f && cy < hy + 14.f)
		return true;
	if (!disc)
		return false;
	if (plate.target != s->target || g_frame - plate.frame > 3u)
		plate.first = g_frame;
	plate.target = s->target;
	plate.frame = g_frame;
	return g_frame - plate.first < 2u;
}

static int qte_colour(const float c[4])
{
	float r = c[0], g = c[1], b = c[2], hi = fmaxf(r, fmaxf(g, b)), lo = fminf(r, fminf(g, b));
	if (hi < 0.15f)
		return 4;
	if (hi - lo < 0.25f * hi)
		return -1; /* grey, white */
	if (b >= hi * 0.99f && b > r + 0.15f && b > g + 0.1f)
		return 0;
	if (g >= hi * 0.99f && g > r + 0.2f)
		return 3;
	if (r >= hi * 0.99f && b > g + 0.1f)
		return 2;
	if (r >= hi * 0.99f && g < r * 0.6f && b < r * 0.6f)
		return 1;
	return -1; /* gold (the menus' letters), ... */
}

/* a button pressed in and out, so many times a second: down and back (0 to 1 to 0) in the first half, then at rest */
static float qte_press(float per_second)
{
	float at = fmodf((float)((double)(gow_hle_now_us() % 60000000ull) * 1e-6 * (double)per_second), 1.f);
	return at < 0.5f ? sinf(at * 2.f * 3.14159265f) : 0.f;
}

/* true when the flat piece was part of a quick time event's prompt and was replaced */
static bool replace_qte(GxmSoftState *s, uint32_t count, float lx, float ly, float hx, float hy, const float ucol[4])
{
	float bw = hx - lx, bh = hy - ly, cx = (lx + hx) * 0.5f, cy = (ly + hy) * 0.5f;
	GxmGpuDraw st = {.clip_x0 = s->clip_x0, .clip_y0 = s->clip_y0, .clip_x1 = s->clip_x1, .clip_y1 = s->clip_y1};
	float big = fmaxf(bw, bh);
	/* the circle: orange-red and a ring of many indices; other red pieces are gauges filling up (the rage meter bottom
	 * right, an upgrade's while its button is held: 90 indices at most), which had a B drawn over them */
	int button = qte_colour(ucol);
	bool ring_shape = count >= 100u, tapped = button == 1 && count == 288u;
	/* the analog stick to move (a gate, a door: after its key): a head of 96 indices and a stem of 57, grey to red as it
	 * leans, with an arrow beside it or a gold one round it. On a key's place it was taken for the circle and became a
	 * B (17 December, the user: "a door in Euryale's scenery still has a problem with the B"; the console's log has the
	 * head going from 69x28 to 47x47, 33 pixels to the right over a stem that stays). The stick shows as the game draws
	 * it, and a B held on that place ends */
	static struct { float cx, cy; uint32_t frame, target; } stick;
	if ((count == 96u || count == 57u) && ucol[3] > 0.3f && ucol[0] > 0.4f && ucol[0] < 0.66f && ucol[0] >= ucol[1] - 0.01f &&
		fabsf(ucol[1] - ucol[2]) < 0.03f) {
		static unsigned said;
		if (said++ < 8u)
			xsdk_log_write("vita: GXM: the analog stick's piece %.0fx%.0f at %.0f,%.0f (%u indices): left as drawn%s", bw, bh, lx,
				ly, (unsigned)count, key_qte_at(s->target, lx, ly, hx, hy) ? ", the B on the key ends" : "");
		if (key_qte_at(s->target, lx - 20.f, ly - 10.f, hx + 20.f, hy + 10.f))
			g_key_qte.frame = 0;
		if (g_qte.target == s->target && cx >= g_qte.x0 - 40.f && cx <= g_qte.x1 + 40.f && cy >= g_qte.y0 - 30.f &&
			cy <= g_qte.y1 + 30.f)
			g_qte.on = false;
		stick.cx = cx;
		stick.cy = cy;
		stick.frame = g_frame;
		stick.target = s->target;
		return false;
	}
	/* (its arrow, pale green, and the gold ring of a stick to turn) */
	if (stick.frame && g_frame - stick.frame <= 6u && stick.target == s->target && ucol[1] > 0.5f &&
		fabsf(cx - stick.cx) < 70.f && fabsf(cy - stick.cy) < 45.f)
		return false;
	bool on_stone = g_stone.frame == g_frame && g_stone.target == s->target && cx > g_stone.x0 && cx < g_stone.x1 &&
		cy > g_stone.y0 && cy < g_stone.y1 && bw < (g_stone.x1 - g_stone.x0) * 1.1f;
	/* (17 December, the console: "the B shows over the old circle button with its old animations; leave just the B
	 * pulsing as over the enemies") the circle's layers were left out only after the B in the same frame and within
	 * the prompt's size: those drawn before it in a frame (its inner layers, 207 and 228 indices), the rings growing
	 * out past 160 pixels and the long flashes stayed. Now every flat piece on the prompt's place is left out, in its
	 * frame and the 3 after (in those the first red ring becomes the B, its size kept), and on a key's B's place as
	 * long as that B shows */
	/* (the console, the next day: a mid-screen QTE's X, 36 indices, was itself taken for a layer of the old circle
	 * in the 3 frames after its own: shown a frame in four, blinking. Any button's prompt shape is a prompt) */
	bool ring_now = button >= 0 && button <= 3 && (button == 1) == ring_shape && ucol[3] >= 0.05f;
	bool on_qte = g_qte.on && g_qte.target == s->target && g_frame - g_qte.frame <= 3u && cx >= g_qte.x0 - 8.f &&
		cx <= g_qte.x1 + 8.f && cy >= g_qte.y0 - 8.f && cy <= g_qte.y1 + 8.f && big < 320.f;
	if (on_qte && (g_qte.frame == g_frame || !ring_now))
		return true; /* a layer or animation of the old circle, under or over the B */
	if (g_key_qte.target == s->target && g_key_qte.frame && g_frame - g_key_qte.frame <= 40u && big < 320.f &&
		cx >= g_key_qte.x0 - 40.f && cx <= g_key_qte.x1 + 40.f && cy >= g_key_qte.y0 - 25.f && cy <= g_key_qte.y1 + 25.f &&
		(g_key_qte.drawn == g_frame || !ring_now))
		return true; /* (a key's B: the circle's layers and the key's pieces near it left out) */
	if (big < ((on_stone && !g_stone.gow2) || tapped ? 10.f : 30.f) || big > 160.f || (!tapped && (bw > bh * 1.9f || bh > bw * 1.9f)))
		return false;
	if (button < 0 || button > 3 || ucol[3] < 0.05f || (button == 1) != ring_shape)
		return false;
	/* God of War's prompts lie on the stone disc (but the red ring of a button to press again and again): the blue and
	 * pink flat pieces of the Rage of the Gods were taken for an A and an X (the user: "in the rage, A and X buttons
	 * show up") */
	static int gow2 = -1;
	if (gow2 < 0)
		gow2 = !strcmp(gow_vita_program(), "gow2");
	/* (nor the Rage of the Gods' meter, bottom right, on a disc of its own: the user's picture showed two green A's
	 * there) */
	if (in_rage_corner(s, cx, cy)) {
		static unsigned off;
		if (off++ < 6u)
			xsdk_log_write("vita: GXM: a %c-coloured piece %.0fx%.0f at %.0f,%.0f (%u indices) in the rage meter's corner: not a prompt",
				"ABXY"[button], bw, bh, lx, ly, (unsigned)count);
		return false;
	}
	if (!gow2 && !on_stone && button != 1) {
		static unsigned off;
		if (off++ < 6u)
			xsdk_log_write("vita: GXM: a %c-coloured piece %.0fx%.0f at %.0f,%.0f (%u indices) off the stone: not a prompt",
				"ABXY"[button], bw, bh, lx, ly, (unsigned)count);
		return false;
	}
	float r = bh * 0.62f, press = qte_press(1.8f);
	if (on_stone)
		r = (g_stone.y1 - g_stone.y0) * (g_stone.gow2 ? 0.4f : 0.5f);
	/* the B as large as a moment ago: the circle's own pulse (or another of its layers becoming the B) doesn't make
	 * it grow and shrink; it pulses as over the enemies (qte_press) */
	if (on_qte && g_qte.r > 2.f)
		r = g_qte.r + (r - g_qte.r) * 0.05f;
	g_qte.on = true;
	g_qte.x0 = lx; g_qte.y0 = ly; g_qte.x1 = hx; g_qte.y1 = hy;
	g_qte.frame = g_frame;
	g_qte.target = s->target;
	g_qte.r = r;
	if (tapped) { /* the game's own press: the ring at rest is about 1.4 as wide as high, pressed over twice */
		r = bw * 0.5f;
		press = 1.f - fminf(fmaxf((bh / bw - 0.35f) / 0.35f, 0.f), 1.f);
	}
	r *= 1.f - 0.18f * press;
	cy += r * 0.12f * press;
	/* on a key's place (a gate's R1, the circle pressed on it): opaque, and the key left out (key_qte_at) */
	bool on_key = g_frame - g_key_seen_frame < 60u && g_key_seen.target == s->target && cx >= g_key_seen.x0 - 12.f &&
		cx <= g_key_seen.x1 + 12.f && cy >= g_key_seen.y0 - 12.f && cy <= g_key_seen.y1 + 12.f;
	if (on_key || key_qte_at(s->target, lx, ly, hx, hy)) {
		g_key_qte.x0 = lx; g_key_qte.y0 = ly; g_key_qte.x1 = hx; g_key_qte.y1 = hy;
		g_key_qte.frame = g_frame;
		g_key_qte.target = s->target;
		on_key = true;
		if (g_key_qte.drawn == g_frame)
			return true; /* the B drawn already this frame (for the key) */
		g_key_qte.cx = cx; g_key_qte.cy = cy - r * 0.12f * press; g_key_qte.r = r / (1.f - 0.18f * press);
		g_key_qte.drawn = g_frame;
	}
	gxm_gpu_icon(cx, cy, r, r, 0, button, on_key ? fminf(ucol[3] * 1.2f, 1.f) : ucol[3] * 0.6f, 0.f, &st);
	static unsigned said;
	if (said++ < 6u)
		xsdk_log_write("vita: GXM: quick time event's prompt %.0fx%.0f at %.0f,%.0f (%u indices) as %c, seen through",
			bw, bh, lx, ly, (unsigned)count, "ABXY"[button]);
	return true;
}
#endif

#ifdef UI_XBOX
/* ---- the circle floating in the scene (Minigamecircle), as a B ----
 * Over an enemy that can be finished, and at the start of some quick time events (God of War's ship), both games hang a
 * model in the scene: a dark disc (276 indices, 279 in GoW II) with the PlayStation's circle on it, an orange ring (the
 * model's last 48 triangles, vertices 98 to 145), turning round. The ring becomes a B as high as it is on the screen
 * (its height stays as it turns), facing the player and pressed in and out (it turned as the ring does: the user: "fix
 * the buttons that keep turning"). The disc, whose edge went on turning behind the B, is left out: the same vertices
 * (0 to 97) as a ring seen in the last frames. The ring is drawn before the rest of the
 * scene, which would cover the B (it leaves no depth): it's kept, and drawn before the HUD or at the scene's end. */
enum { MAX_FLOATING = 6 };
static struct {
	uint32_t n, target;
	struct { float cx, cy, r, z; GxmGpuDraw st; } at[MAX_FLOATING];
} g_floating;
static struct { uint32_t vertices, frame; } g_disc[MAX_FLOATING]; /* the rings' vertex buffers, when last drawn */

static void floating_emit(GxmSoftState *s)
{
	if (g_floating.target == s->target)
		for (uint32_t i = 0; i < g_floating.n; ++i) {
			float press = qte_press(2.5f), r = g_floating.at[i].r * (1.f - 0.18f * press);
			gxm_gpu_icon(g_floating.at[i].cx, g_floating.at[i].cy + r * 0.12f * press, r, r, 0, 1, 0.9f,
				g_floating.at[i].z, &g_floating.at[i].st);
		}
	g_floating.n = 0;
}

/* true when the draw was the floating circle's ring and was replaced */
static bool replace_floating_circle(DrawCtx *d, uint32_t vp, uint32_t index_type, uint32_t indices, uint32_t count,
	const float *mp, const float ucol[4])
{
	GxmSoftState *s = d->s;
	if ((count != 144u && count != 276u && count != 279u) || index_type == 0x01000000u || !d->vp.model)
		return false;
	uint32_t k0 = 0;
	for (uint32_t i = 0; i < MAX_FLOATING; ++i) {
		if (g_disc[i].vertices == s->streams[0]) {
			k0 = i;
			break;
		}
		if (g_disc[i].frame < g_disc[k0].frame)
			k0 = i; /* the one seen longest ago */
	}
	if (count != 144u) { /* the disc */
		if (g_disc[k0].vertices != s->streams[0] || g_frame - g_disc[k0].frame > 8u)
			return false;
		for (uint32_t i = 0; i < count; ++i)
			if (RD16(indices + i * 2u) > 97u)
				return false;
		return true;
	}
	for (uint32_t i = 0; i < count; ++i) /* two closed bands of 24 vertices: 98 99 100, 99 100 101 ... 121 98 99, 122 123 ... */
		if (RD16(indices + i * 2u) != 98u + i / 72u * 24u + (i / 3u % 24u + i % 3u) % 24u)
			return false;
	g_disc[k0].vertices = s->streams[0];
	g_disc[k0].frame = g_frame;
	float lx = 1e9f, ly = 1e9f, hx = -1e9f, hy = -1e9f, z = 1.f;
	for (uint32_t k = 98; k < 146u; ++k) {
		Vtx t;
		if (!vertex(d, vp, k, mp, ucol, &t))
			return false;
		if (t.w < 0.01f)
			return true; /* behind the camera */
		/* the nearest point's depth, 15 units (a hand) nearer: in front of the disc, behind walls */
		z = fminf(z, t.w > 30.f ? 1.f - (1.f - t.Z / t.w) * t.w / (t.w - 15.f) : -1.f);
		lx = fminf(lx, t.x); hx = fmaxf(hx, t.x); ly = fminf(ly, t.y); hy = fmaxf(hy, t.y);
	}
	float cx = (lx + hx) * 0.5f, cy = (ly + hy) * 0.5f, r = fmaxf(hx - lx, hy - ly) * 0.62f;
	static unsigned said;
	if (said++ < 4u)
		xsdk_log_write("vita: GXM: the circle floating in the scene, %.0fx%.0f at %.0f,%.0f: as B", hx - lx, hy - ly, lx, ly);
	if (g_floating.target != s->target)
		g_floating.n = 0;
	g_floating.target = s->target;
	for (uint32_t i = 0; i < g_floating.n; ++i)
		if (fabsf(g_floating.at[i].cx - cx) < 4.f && fabsf(g_floating.at[i].cy - cy) < 4.f)
			return true; /* the model's second pass */
	if (g_floating.n < MAX_FLOATING && r > 2.f) {
		g_floating.at[g_floating.n].cx = cx;
		g_floating.at[g_floating.n].cy = cy;
		g_floating.at[g_floating.n].r = r;
		g_floating.at[g_floating.n].z = z;
		g_floating.at[g_floating.n++].st = (GxmGpuDraw){.clip_x0 = s->clip_x0, .clip_y0 = s->clip_y0,
			.clip_x1 = s->clip_x1, .clip_y1 = s->clip_y1, .depth_test = s->has_depth};
	}
	return true;
}
#endif

/* sceGxmEndScene: a key still held (the scene's last draws) drawn now, in its scene */
void gxm_soft_end_scene(GxmSoftState *s)
{
#ifdef UI_XBOX
	if (g_key.held && UI_ON())
		key_emit(s, " (at the scene's end)");
	if (g_floating.n)
		floating_emit(s);
#else
	(void)s;
#endif
}

#if defined(GOW_SOFT_UI) && !defined(GOW_GPU)
/* the tests' "pieces" file: the small 2D draws of the next frame, said in the log in their order */
static void ui_piece(DrawCtx *d, uint32_t vp, uint32_t index_type, uint32_t indices, uint32_t count, const float *mp,
	const float ucol[4])
{
	static uint32_t frame, on, all, n;
	if (frame != g_frame) {
		frame = g_frame;
		on = remove("pieces") == 0;
		all = remove("draws") == 0;
		n = 0;
	}
	++n;
	if (all) { /* "draws": every draw of the frame */
		float lx = 1e9f, ly = 1e9f, hx = -1e9f, hy = -1e9f, c[4] = {0.f};
		uint32_t k = count < 3000u ? count : 3000u;
		for (uint32_t i = 0; i < k; ++i) {
			Vtx t;
			if (!vertex(d, vp, index_type == 0x01000000u ? RD32(indices + i * 4u) : RD16(indices + i * 2u), mp, ucol, &t))
				continue;
			lx = fminf(lx, t.x); hx = fmaxf(hx, t.x); ly = fminf(ly, t.y); hy = fmaxf(hy, t.y);
			c[0] += t.r / (float)k; c[1] += t.g / (float)k; c[2] += t.b / (float)k; c[3] += t.a / (float)k;
		}
		xsdk_log_write("draw #%u %08X/%08X target %08X %u idx %.0f,%.0f-%.0f,%.0f ucol %.2f %.2f %.2f %.2f vcol %.2f %.2f %.2f %.2f tex %08X %ux%u "
			"blend %08X depth %u/%d model %d tf %d fog %d ds %d", (unsigned)n, (unsigned)d->s->vertex_program, (unsigned)d->s->fragment_program,
			(unsigned)d->s->target, (unsigned)count, lx, ly, hx, hy, ucol[0], ucol[1], ucol[2], ucol[3], c[0], c[1], c[2], c[3],
			(unsigned)d->s->textures[0][1], (unsigned)d->tw, (unsigned)d->th, (unsigned)d->blend_info, (unsigned)(d->s->depth_func >> 22),
			d->s->depth_write, d->vp.model, d->fp.textured, d->fp.fog, d->fp.depth_sampler);
	}
	if (!on || count > 2000u || d->vp.bone_idx_reg >= 0)
		return;
	float lx = 1e9f, ly = 1e9f, hx = -1e9f, hy = -1e9f, su = 0.f, sv = 0.f;
	for (uint32_t i = 0; i < count; ++i) {
		Vtx t;
		if (!vertex(d, vp, index_type == 0x01000000u ? RD32(indices + i * 4u) : RD16(indices + i * 2u), mp, ucol, &t))
			return;
		lx = fminf(lx, t.x); hx = fmaxf(hx, t.x); ly = fminf(ly, t.y); hy = fmaxf(hy, t.y);
		su += t.u; sv += t.v;
	}
	if (hx - lx < 200.f && hy - ly < 200.f)
		xsdk_log_write("piece %u idx %.0fx%.0f at %.0f,%.0f col %.2f %.2f %.2f %.2f tex %ux%u uv %.3f,%.3f skinned %d model %d",
			(unsigned)count, hx - lx, hy - ly, lx, ly, ucol[0], ucol[1], ucol[2], ucol[3], (unsigned)d->tw, (unsigned)d->th,
			su / (float)count, sv / (float)count, d->vp.skinned, d->vp.model);
}
#endif

/* true when the draw is part of a PlayStation button icon and was replaced */
static bool replace_button_icon(DrawCtx *d, uint32_t vp, uint32_t index_type, uint32_t indices, uint32_t count,
	const float *mp, const float ucol[4])
{
	GxmSoftState *s = d->s;
	if (!d->vp.skinned || d->vp.bone_idx_reg >= 0 || (count > 96 && count != 288u && count != 204u && count != 207u && count != 228u))
		return false;
	bool u32 = index_type == 0x01000000u;
	float lx = 1e9f, ly = 1e9f, hx = -1e9f, hy = -1e9f;
	for (uint32_t i = 0; i < count; ++i) {
		Vtx t;
		uint32_t ix = u32 ? RD32(indices + i * 4u) : RD16(indices + i * 2u);
		if (!vertex(d, vp, ix, mp, ucol, &t))
			return false;
		lx = fminf(lx, t.x); hx = fmaxf(hx, t.x); ly = fminf(ly, t.y); hy = fmaxf(hy, t.y);
	}
	bool flat = !d->fp.textured || (d->tw <= 8u && d->th <= 8u);
#ifdef UI_XBOX
	if (count == 6u && d->tw == 64u && d->th == 64u && fabsf(ucol[0] - 0.3f) < 0.02f && fabsf(ucol[1] - 0.3f) < 0.02f &&
		fabsf(ucol[2] - 0.3f) < 0.02f && ucol[3] < 0.55f) { /* the stone disc under God of War's prompts */
		g_stone.x0 = lx; g_stone.y0 = ly; g_stone.x1 = hx; g_stone.y1 = hy;
		g_stone.frame = g_frame;
		g_stone.target = s->target;
		g_stone.gow2 = false;
		return false;
	}
	if (count == 6u && d->tw == 64u && d->th == 64u && fminf(ucol[0], fminf(ucol[1], fminf(ucol[2], ucol[3]))) > 0.95f &&
		hx - lx > 40.f && hx - lx < 160.f && hy - ly > 24.f && hy - ly < 160.f) {
		g_stone.x0 = lx; g_stone.y0 = ly; g_stone.x1 = hx; g_stone.y1 = hy;
		g_stone.frame = g_frame;
		g_stone.target = s->target;
		g_stone.gow2 = true;
		if (key_qte_at(s->target, lx, ly, hx, hy))
			return true; /* (under the B on a key's place: the B alone) */
		return UI_ON() && qte_plate(s, count, d->tw, d->th, lx, ly, hx, hy);
	}
	if (UI_ON() && !flat && !d->vp.model && qte_plate(s, count, d->tw, d->th, lx, ly, hx, hy))
		return true;
#endif
	if (hx - lx < 160.f && hy - ly < 160.f && hx - lx > 4.f)
		symbol_seen(d, count, lx, ly, hx, hy, ucol, flat, g_icon.held && g_icon.target == s->target);
	/* up to 128 pixels: the prompts over the enemies (quick time events) are larger than the menus' (under 48); a
	 * symbol or disc is about as wide as high (a white bar of the HUD, 71x8, is not one) */
	float bw = hx - lx, bh = hy - ly;
	bool squarish = bw > 4.f && bh > 4.f && bw < bh * 1.7f && bh < bw * 1.7f;
#ifdef UI_XBOX
	/* (17 December) the old circle's animations, textured: GoW II's prompt bottom left (the phone, the palace: the
	 * circle's red glow in four quads of 48x22, a 128x128 texture, and three plates of about 105x49, a 64x64 one,
	 * grey, dark and white) stayed around the B. Left out where the B shows (the prompt's place in its frame and the 3
	 * after, a key's B as long as it holds) */
	if (UI_ON() && !flat && !d->vp.model && hx - lx < 170.f && hy - ly < 90.f) {
		float mx = (lx + hx) * 0.5f, my = (ly + hy) * 0.5f;
		bool at_b = (g_qte.on && g_qte.target == s->target && g_frame - g_qte.frame <= 3u && mx >= g_qte.x0 - 8.f &&
			mx <= g_qte.x1 + 8.f && my >= g_qte.y0 - 8.f && my <= g_qte.y1 + 8.f) ||
			(g_key_qte.frame && g_key_qte.target == s->target && g_frame - g_key_qte.frame <= 40u &&
			 mx >= g_key_qte.x0 - 20.f && mx <= g_key_qte.x1 + 20.f && my >= g_key_qte.y0 - 12.f && my <= g_key_qte.y1 + 12.f);
		if (at_b) {
			static unsigned said;
			if (said++ < 12u)
				xsdk_log_write("vita: GXM: the old circle's piece on the B left out: %u indices %.0fx%.0f at %.0f,%.0f, texture "
					"%ux%u, colour %.2f %.2f %.2f %.2f", (unsigned)count, hx - lx, hy - ly, lx, ly, (unsigned)d->tw,
					(unsigned)d->th, ucol[0], ucol[1], ucol[2], ucol[3]);
			return true;
		}
	}
	if (UI_ON() && flat && !(g_icon.held && g_icon.target == s->target && lx >= g_icon.x0 - 2.f &&
		hx <= g_icon.x1 + 2.f && ly >= g_icon.y0 - 2.f && hy <= g_icon.y1 + 2.f) &&
		replace_qte(s, count, lx, ly, hx, hy, ucol))
		return true;
	if (count == 207u || count == 228u)
		return false; /* the circle's inner layers: no other sign's */
#endif
	if (!(bw < 128.f && bh < 128.f && bw > 4.f) || (!(bw < 48.f && bh < 48.f) && !(squarish && flat)))
		return false;
	bool grey = ucol[0] < 0.12f && fabsf(ucol[0] - ucol[1]) < 0.01f && fabsf(ucol[1] - ucol[2]) < 0.01f;
	/* the symbols are white (0.8 in some menus), neutral */
	bool white = ucol[0] > 0.7f && fabsf(ucol[0] - ucol[1]) < 0.02f && fabsf(ucol[1] - ucol[2]) < 0.02f;
	bool same_spot = g_icon.held && g_icon.target == s->target && fabsf(lx - g_icon.x0) < 4.f && fabsf(hy - g_icon.y1) < 4.f;
	if (count == 90 && grey && (flat || (bw < 48.f && bh < 48.f))) {
		g_icon.held = true; /* the disc */
		g_icon.x0 = lx; g_icon.y0 = ly; g_icon.x1 = hx; g_icon.y1 = hy;
		g_icon.target = s->target;
		return true;
	}
	/* the gloss: a real texture (the disc and the symbol use a 4x4 white one); white in GoW II, grey in GoW I */
	if (count == 90 && same_spot && (d->rgba || (GPU_ON() && d->fp.textured)) && d->tw > 8u)
		return true;
	if (white && !g_icon.held && count <= 96u && button_of_symbol(count) < 0 && hx - lx < 30.f && hy - ly < 30.f) {
		static uint32_t said[16];
		bool seen = false;
		for (int k = 0; k < 16; ++k)
			seen |= said[k] == count;
		if (!seen) {
			for (int k = 0; k < 16; ++k)
				if (!said[k]) { said[k] = count; break; }
			xsdk_log_write("vita: GXM: lone white symbol, %u indices, %.0fx%.0f at %.0f,%.0f, textured %d (texture %ux%u format %08X, "
				"blend %08X on %d, fp %08X vp %08X, colour %.2f %.2f %.2f %.2f)", (unsigned)count, hx - lx, hy - ly, lx, ly,
				d->fp.textured, d->tw, d->th, (unsigned)s->textures[0][1], (unsigned)d->blend_info, d->blend,
				(unsigned)s->fragment_program, (unsigned)s->vertex_program, ucol[0], ucol[1], ucol[2], ucol[3]);
		}
	}
	/* in the PS TV's mode (gow_hle_pstv) the symbols come in their DualShock colours on a dark disc: the cross blue
	 * (0.6 0.6 1), the triangle green (0 0.6 0.33), ... */
	float cmax = fmaxf(ucol[0], fmaxf(ucol[1], ucol[2])), cmin = fminf(ucol[0], fminf(ucol[1], ucol[2]));
	/* also dimmed (0.48 0.48 0.80, 0.00 0.48 0.27: under a message box), so by the colours' spread, not brightness */
	bool coloured = cmax > 0.3f && cmax - cmin > 0.35f * cmax;
	/* a symbol on its own (no disc under it: the power-up menu's triangle): the Xbox button in its place */
	/* a disc held from another draw (a grey 90-index mesh elsewhere on the screen) does not cover a symbol away from it */
	bool in_disc = g_icon.held && g_icon.target == s->target && lx >= g_icon.x0 - 2.f && hx <= g_icon.x1 + 2.f &&
		ly >= g_icon.y0 - 2.f && hy <= g_icon.y1 + 2.f;
	/* the symbols are flat (flat above): no texture, or the 4x4 white one. The combat's sparks and trails (small white or coloured
	 * meshes of 24, 36 or 288 indices with textures of their own) were drawn as X and B buttons on Kratos */
	/* (nor a gauge filling up in red: see replace_qte; a red square, the tutorials', is under 24 pixels) */
	bool gauge = count != 288u && ucol[1] < ucol[0] * 0.6f && ucol[2] < ucol[0] * 0.6f && ucol[2] <= ucol[1] + 0.1f &&
		fmaxf(bw, bh) >= 24.f;
	/* (the console, after replace_qte left them: the rage meter's pieces still became a green A and a blue X here) */
	if (!in_disc && in_rage_corner(s, (lx + hx) * 0.5f, (ly + hy) * 0.5f)) {
		static unsigned said;
		if (said++ < 4u)
			xsdk_log_write("vita: GXM: a %u-index piece %.0fx%.0f at %.0f,%.0f in the rage meter's corner: left as drawn",
				(unsigned)count, bw, bh, lx, ly);
		return false;
	}
	if ((white || coloured) && flat && !in_disc && !gauge && (count <= 36u || count == 288u) && button_of_symbol(count) >= 0 &&
		((hx - lx < 24.f && hy - ly < 24.f) || (squarish && hx - lx < 96.f && hy - ly < 96.f))) {
		/* (21 December, the user: "the gorgons' quick time event shows a Y when it asks to turn the stick") the gold
		 * arrow of a stick to turn draws itself bit by bit, 9 indices, 21, 27, 45 ... 204 (the console's log): on its way it
		 * has the triangle's 27, or another symbol's 24, 30 or 36. No symbol is gold */
		if (ucol[0] > 0.5f && ucol[1] > ucol[0] * 0.7f && ucol[1] < ucol[0] * 0.95f && ucol[2] < ucol[0] * 0.6f) {
			static unsigned said;
			if (said++ < 12u)
				xsdk_log_write("vita: GXM: the turning arrow's piece %.0fx%.0f at %.0f,%.0f (%u indices, a %c's count): left as drawn",
					bw, bh, lx, ly, (unsigned)count, "ABXY"[button_of_symbol(count)]);
			return false;
		}
		/* (22 December, the user: "GoW I's upgrade menu still shows a B on the weapon's line of orbs") the red marker
		 * beside the chosen weapon's orb (24 and 27 indices, 29x22) pulses while the orbs go in, under 24 pixels at
		 * times, and the triangle's 27 in red was taken for the circle. The circle is always the 288-index ring */
		int button = button_of_colour(count, ucol);
		if (button == 1 && count != 288u) {
			static unsigned said;
			if (said++ < 4u)
				xsdk_log_write("vita: GXM: a red %u-index piece %.0fx%.0f at %.0f,%.0f (not the circle's ring): left as drawn",
					(unsigned)count, bw, bh, lx, ly);
			return false;
		}
		float cx = (lx + hx) * 0.5f, cy = (ly + hy) * 0.5f, r = fmaxf(hx - lx, hy - ly) * 0.6f;
		draw_xbox_button(s, cx - r, cy - r, cx + r, cy + r, button, ucol[3]);
		return true;
	}
	if ((white || coloured) && in_disc) {
		int button = button_of_symbol(count) >= 0 ? button_of_colour(count, ucol) : -1;
		g_icon.held = false;
		if (button < 0) {
			static uint32_t said[8];
			bool seen = false;
			for (int k = 0; k < 8; ++k)
				seen |= said[k] == count;
			if (!seen) {
				for (int k = 0; k < 8; ++k)
					if (!said[k]) { said[k] = count; break; }
				xsdk_log_write("vita: GXM: button icon with %u indices not mapped yet", (unsigned)count);
			}
			/* its own disc again, then the symbol as the game draws it */
			draw_xbox_button(s, g_icon.x0, g_icon.y0, g_icon.x1, g_icon.y1, -1, ucol[3]);
			return false;
		}
		draw_xbox_button(s, g_icon.x0, g_icon.y0, g_icon.x1, g_icon.y1, button, ucol[3]);
		return true;
	}
	return false;
}

/* ---- diagnostics: the small 2D pieces of the HUD (to find the Vita's touch prompts) ----
 * With uidump.txt beside the XEX: each new small draw (under 96 indices, a box under 96 pixels) is said once in the
 * log (indices, box, colour, uv, texture) and its texture written as ui_<hash>_<w>x<h>.tga (straight RGBA). */
static void ui_dump(DrawCtx *d, uint32_t vp, uint32_t index_type, uint32_t indices, uint32_t count, const float *mp,
	const float ucol[4])
{
	static int on = -1;
	static uint32_t seen[1024][2];
	static unsigned nseen, files;
	if (on < 0) {
		FILE *f = fopen("uidump.txt", "rb");
		on = f != 0;
		if (f)
			fclose(f);
		if (on)
			xsdk_log_write("vita: GXM: uidump.txt found: the HUD's small pieces said in the log and written out");
	}
	if (!on || count > 4096u || nseen >= 1024u)
		return;
	GxmSoftState *s = d->s;
	bool u32 = index_type == 0x01000000u;
	float lx = 1e9f, ly = 1e9f, hx = -1e9f, hy = -1e9f, lu = 1e9f, lv = 1e9f, hu = -1e9f, hv = -1e9f;
	for (uint32_t i = 0; i < count; ++i) {
		Vtx t;
		uint32_t ix = u32 ? RD32(indices + i * 4u) : RD16(indices + i * 2u);
		if (!vertex(d, vp, ix, mp, ucol, &t))
			return;
		lx = fminf(lx, t.x); hx = fmaxf(hx, t.x); ly = fminf(ly, t.y); hy = fmaxf(hy, t.y);
		lu = fminf(lu, t.u); hu = fmaxf(hu, t.u); lv = fminf(lv, t.v); hv = fmaxf(hv, t.v);
		/* a large draw: on only while its first vertices stay in the bottom-left corner */
		if (count > 96u && i == 11u && !(lx >= 0.f && hx < (float)d->s->target_width * 0.3f &&
			ly > (float)d->s->target_height * 0.6f))
			return;
	}
	/* small pieces anywhere; in the bottom-left corner (the Vita's touch prompts) any size and count */
	bool corner = lx >= 0.f && hx < (float)s->target_width * 0.3f && ly > (float)s->target_height * 0.6f &&
		hy <= (float)s->target_height;
	if (!corner && !(count <= 96u && hx - lx < 96.f && hy - ly < 96.f && hx - lx > 3.f && hy - ly > 3.f))
		return;
	uint32_t tw = s->textures[0][2] & 0xFFFFu, th = s->textures[0][2] >> 16;
	uint32_t hash = d->fp.textured ? gxm_soft_texture_hash(s->textures[0], s->texture_palette[0]) : 0u;
	for (unsigned k = 0; k < nseen; ++k)
		if (seen[k][0] == hash && seen[k][1] == count)
			return;
	seen[nseen][0] = hash;
	seen[nseen][1] = count;
	++nseen;
	xsdk_log_write("vita: GXM: ui piece%s %u indices, %.0fx%.0f at %.0f,%.0f, colour %.2f %.2f %.2f %.2f, model %d skinned %d, "
		"texture %08x %ux%u uv %.3f,%.3f-%.3f,%.3f", corner ? " (corner)" : "", (unsigned)count, hx - lx, hy - ly, lx, ly, ucol[0], ucol[1], ucol[2],
		ucol[3], d->vp.model, d->vp.skinned, (unsigned)hash, (unsigned)tw, (unsigned)th, lu, lv, hu, hv);
	if (!hash || tw <= 8u || th <= 8u || tw > 512u || th > 512u || files >= 200u)
		return;
	bool written = false;
	for (unsigned k = 0; k + 1u < nseen; ++k)
		written |= seen[k][0] == hash;
	if (written)
		return;
	uint32_t *rgba = malloc((size_t)tw * th * 4u);
	if (!rgba)
		return;
	if (gxm_soft_decode_texture(s->textures[0], s->texture_palette[0], rgba)) {
		char name[64];
		snprintf(name, sizeof name, "ui_%08x_%ux%u.tga", (unsigned)hash, (unsigned)tw, (unsigned)th);
		FILE *f = fopen(name, "wb");
		if (f) {
			uint8_t head[18] = {0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, (uint8_t)tw, (uint8_t)(tw >> 8), (uint8_t)th,
				(uint8_t)(th >> 8), 32, 0x28};
			fwrite(head, 1, sizeof head, f);
			for (uint32_t i = 0; i < tw * th; ++i) {
				uint32_t p = rgba[i];
				uint8_t px[4] = {(uint8_t)(p >> 16), (uint8_t)(p >> 8), (uint8_t)p, (uint8_t)(p >> 24)};
				fwrite(px, 1, 4, f);
			}
			fclose(f);
			++files;
		}
	}
	free(rgba);
}

/* the triangles of a draw, for the rows of d->band; the vertices are already transformed (the cache), so the threads
 * only read shared state, and each writes its own rows */
static void raster_draw(DrawCtx *dp, uint32_t vp, uint32_t primitive, uint32_t index_type, uint32_t indices, uint32_t count,
	const float *mp, const float *ucol)
{
	DrawCtx d_ = *dp;
	DrawCtx *const d = &d_;
	bool u32 = index_type == 0x01000000u;
#define IDX(i) (u32 ? RD32(indices + (i) * 4u) : RD16(indices + (i) * 2u))
	Vtx t[3];
	/* SceGxmPrimitiveType lives in the top bits: triangles 0, lines 0x04000000, points 0x08000000,
	 * strip 0x0C000000, fan 0x10000000, edges 0x14000000 */
	switch (primitive >> 26) {
	case 0: /* triangles */
		for (uint32_t i = 0; i + 2 < count; i += 3)
			if (vertex(d, vp, IDX(i), mp, ucol, &t[0]) && vertex(d, vp, IDX(i + 1), mp, ucol, &t[1]) &&
				vertex(d, vp, IDX(i + 2), mp, ucol, &t[2]))
				triangle(d, &t[0], &t[1], &t[2]);
		break;
	case 1: /* lines */
		for (uint32_t i = 0; i + 1 < count; i += 2) {
			Vtx q[4];
			if (vertex(d, vp, IDX(i), mp, ucol, &t[0]) && vertex(d, vp, IDX(i + 1), mp, ucol, &t[1]) &&
				line_strip(d, t[0], t[1], q)) {
				triangle(d, &q[0], &q[1], &q[2]);
				triangle(d, &q[2], &q[1], &q[3]);
			}
		}
		break;
	case 3: /* strip */
		for (uint32_t i = 0; i + 2 < count; ++i)
			if (vertex(d, vp, IDX(i), mp, ucol, &t[0]) && vertex(d, vp, IDX(i + 1), mp, ucol, &t[1]) &&
				vertex(d, vp, IDX(i + 2), mp, ucol, &t[2])) {
				if (i & 1)
					triangle(d, &t[1], &t[0], &t[2]);
				else
					triangle(d, &t[0], &t[1], &t[2]);
			}
		break;
	case 4: /* fan */
		if (vertex(d, vp, IDX(0), mp, ucol, &t[0]))
			for (uint32_t i = 1; i + 1 < count; ++i)
				if (vertex(d, vp, IDX(i), mp, ucol, &t[1]) && vertex(d, vp, IDX(i + 1), mp, ucol, &t[2]))
					triangle(d, &t[0], &t[1], &t[2]);
		break;
	default: {
		static bool said;
		if (!said) {
			said = true;
			xsdk_log_write("vita: GXM: primitive %u not drawn", (unsigned)primitive);
		}
		break;
	}
	}
#undef IDX
}

/* worker threads: each takes one band of every large draw */
/* on the Xbox 360 build (and in X360 Mobile) the extra threads gained nothing and are suspected in lost text: one */
#if defined(__PPC__) || defined(__powerpc__)
enum { RASTER_THREADS = 1 };
#else
enum { RASTER_THREADS = 4 };
#endif
static struct {
	pthread_mutex_t lock;
	pthread_cond_t go, done;
	uint64_t gen;
	int pending;
	DrawCtx *d;
	uint32_t vp, primitive, index_type, indices, count;
	const float *mp, *ucol;
	bool started;
} g_pool = {.lock = PTHREAD_MUTEX_INITIALIZER, .go = PTHREAD_COND_INITIALIZER, .done = PTHREAD_COND_INITIALIZER};

static void *raster_worker(void *arg)
{
	int band = (int)(intptr_t)arg;
	uint64_t seen = 0;
	for (;;) {
		pthread_mutex_lock(&g_pool.lock);
		while (g_pool.gen == seen)
			pthread_cond_wait(&g_pool.go, &g_pool.lock);
		seen = g_pool.gen;
		pthread_mutex_unlock(&g_pool.lock);
		DrawCtx d = *g_pool.d;
		d.band = band;
		d.nbands = RASTER_THREADS;
		raster_draw(&d, g_pool.vp, g_pool.primitive, g_pool.index_type, g_pool.indices, g_pool.count, g_pool.mp,
			g_pool.ucol);
		pthread_mutex_lock(&g_pool.lock);
		if (--g_pool.pending == 0)
			pthread_cond_signal(&g_pool.done);
		pthread_mutex_unlock(&g_pool.lock);
	}
	return 0;
}

static void raster_all(DrawCtx *d, uint32_t vp, uint32_t primitive, uint32_t index_type, uint32_t indices, uint32_t count,
	const float *mp, const float *ucol)
{
	/* transform every vertex first (the cache), on this thread */
	bool u32 = index_type == 0x01000000u;
	for (uint32_t i = 0; i < count; ++i) {
		Vtx t;
		vertex(d, vp, u32 ? RD32(indices + i * 4u) : RD16(indices + i * 2u), mp, ucol, &t);
	}
	if (!g_pool.started && RASTER_THREADS > 1) {
		g_pool.started = true;
		for (int i = 1; i < RASTER_THREADS; ++i) {
			pthread_t t;
			pthread_attr_t at;
			pthread_attr_init(&at);
			pthread_attr_setstacksize(&at, 256u << 10);
			if (pthread_create(&t, &at, raster_worker, (void *)(intptr_t)i) != 0)
				g_pool.started = false;
			pthread_attr_destroy(&at);
		}
		if (!g_pool.started)
			xsdk_log_write("vita: GXM: raster threads not started; drawing on one thread");
		g_pool.started = true;
	}
	/* small draws (a few triangles of text) aren't worth waking the others for */
	if (RASTER_THREADS == 1 || (count < 6 && primitive >> 26 == 0)) {
		d->band = 0;
		d->nbands = 1;
		raster_draw(d, vp, primitive, index_type, indices, count, mp, ucol);
		return;
	}
	pthread_mutex_lock(&g_pool.lock);
	g_pool.d = d;
	g_pool.vp = vp;
	g_pool.primitive = primitive;
	g_pool.index_type = index_type;
	g_pool.indices = indices;
	g_pool.count = count;
	g_pool.mp = mp;
	g_pool.ucol = ucol;
	g_pool.pending = RASTER_THREADS - 1;
	g_pool.gen++;
	pthread_cond_broadcast(&g_pool.go);
	pthread_mutex_unlock(&g_pool.lock);
	d->band = 0;
	d->nbands = RASTER_THREADS;
	raster_draw(d, vp, primitive, index_type, indices, count, mp, ucol);
	pthread_mutex_lock(&g_pool.lock);
	while (g_pool.pending > 0)
		pthread_cond_wait(&g_pool.done, &g_pool.lock);
	pthread_mutex_unlock(&g_pool.lock);
}

unsigned gxm_gpu_debug; /* the diagnostic switches (gpu_debug.txt); 0 on the x86 build */
/* gpu_debug.txt's whole values, not switches (every bit is one): FFFFFFFF nothing drawn, FFFFFFFE the lit models'
 * normals as colours, FFFFFFFD the game's own shaders left out; 0 none */
static unsigned g_debug_value;

/* GoW's fog, drawn on the GPU (gxm_gpu.c): the factor pass (the depth sampled) and its layers (sfogsampler). On
 * unless gpu_debug.txt's 0x200000. It was off for a while: the depth resolved for it every scene lost X360 Mobile's GPU
 * after a few minutes then; with the GPU fixes since (bones read every draw, the pool's eviction), 20 minutes of the
 * ship with it lost nothing */
static bool fog_pass(const DrawCtx *d)
{
	return GPU_ON() && d->fp.depth_sampler && d->vp.fog_params >= 0 && !(gxm_gpu_debug & 0x200000u);
}

static bool fog_layer(const DrawCtx *d)
{
	return GPU_ON() && d->fp.fog && d->vp.fog_offset >= 0 && !(gxm_gpu_debug & 0x200000u);
}
#ifdef GOW_GPU
/* a diagnostic switch the pad cycles (Back + LB, platform/xbox360/adaptation.c): 1 no premultiply, 2 meshes through
 * the CPU-transform path, 4 leave out the models' second pass (depth LESS, no write) */
/* gpu_debug.txt beside the game's files: hex switch values, one after another for 60 frames each (logged), so one
 * recording of the screen shows each */
/* the debug tool's modes (graphics/xenos/gxm_gpu.c's overlay, Back + RB / Back + X on the pad): each a gpu_debug value
 * and what it shows; picked on the pad, it stands in for gpu_debug.txt */
static const struct {
	unsigned value;
	const char *name;
} k_debug_modes[] = {
	{0u, "normal"},
	{0xFFFFFFFDu, "shaders do jogo desligados (caminho emulado)"},
	{0x200000u, "neblina desligada"},
	{0xFFFFFFFFu, "nada desenhado (limite da CPU do jogo)"},
	{0xFFFFFFFEu, "normais dos modelos iluminados como cor"},
	{0x100000u, "sem mipmaps"},
	{0x8u, "sem desenhos aditivos (particulas, brilhos)"},
	{0x4u, "sem segundas passadas (profundidade LESS)"},
	{0x2u, "tudo pelo caminho de CPU"},
	{0x200u, "magenta onde a superficie foi restaurada"},
	{0x8000000u, "modelos com textura branca"},
	{0x80000u, "luz plana (so ambiente)"},
	{0xFFFFFFFCu, "texturas HD desligadas"},
};
static int g_pad_mode = -1; /* -1: gpu_debug.txt decides */
static uint64_t g_native_total; /* draws by the game's own shaders so far */

int gxm_soft_debug_mode_count(void) { return (int)(sizeof k_debug_modes / sizeof k_debug_modes[0]); }
int gxm_soft_debug_mode(void) { return g_pad_mode < 0 ? 0 : g_pad_mode; }
const char *gxm_soft_debug_mode_name(int i)
{
	return i >= 0 && i < gxm_soft_debug_mode_count() ? k_debug_modes[i].name : "?";
}
void gxm_soft_debug_select(int i)
{
	int n = gxm_soft_debug_mode_count();
	g_pad_mode = ((i % n) + n) % n;
	xsdk_log_write("vita: debug: mode %d/%d %X: %s", g_pad_mode + 1, n, k_debug_modes[g_pad_mode].value,
		k_debug_modes[g_pad_mode].name);
}
/* the draw path's time and draws so far (ns, count; reset by gxm_soft_stats every few seconds) and the game's own
 * shaders' draws (never reset) */
void gxm_soft_counters(uint64_t *draw_ns, uint64_t *draws, uint64_t *native);

static void gpu_debug_update(void)
{
	if (g_pad_mode >= 0) {
		unsigned v = k_debug_modes[g_pad_mode].value;
		g_debug_value = v >= 0xFFFFFFFCu ? v : 0u;
		gxm_gpu_debug = g_debug_value ? 0u : v;
		return;
	}
	static int count = -1;
	static unsigned modes[16], last = ~0u, read_at;
	static bool had_file;
	/* Only look again when the file was there at the start: on the console
	 * each look at a missing file costs 30-45 ms (a stutter every 10 s). */
	if (had_file && gxm_gpu_frame() - read_at >= 300u) {
		read_at = gxm_gpu_frame();
		count = -1; /* the file again now and then: it can be changed while the game runs */
		last = ~0u;
	}
	if (count < 0) {
		char t[256];
		count = 0;
		if (gow_hle_app0_text("gpu_debug.txt", t, sizeof t)) {
			had_file = true;
			char *e = t;
			while (count < 16) {
				char *q = e;
				unsigned long v = strtoul(q, &e, 16);
				if (e == q)
					break;
				modes[count++] = (unsigned)v;
			}
			static int said_count = -1;
			if (said_count != count)
				xsdk_log_write("vita: gpu_debug.txt: %d modes", count);
			said_count = count;
		}
	}
	if (!count) {
		gxm_gpu_debug = 0;
		g_debug_value = 0;
		return;
	}
	unsigned k = (gxm_gpu_frame() / 60u) % (unsigned)count;
	if (k != last) {
		last = k;
		gxm_gpu_debug = modes[k];
		g_debug_value = gxm_gpu_debug >= 0xFFFFFFFCu ? gxm_gpu_debug : 0u;
		if (g_debug_value)
			gxm_gpu_debug = 0;
		xsdk_log_write("vita: gpu debug mode %X (frame %u)", gxm_gpu_debug, (unsigned)gxm_gpu_frame());
	}
}
/* where the console's time goes in a draw (printed with graphics/xenos/gxm_gpu.c's frame stats) */
#include <time.h>
static struct {
	uint32_t vp, verts, rebuilds;
} g_rb[16]; /* vertex buffer rebuilds by vertex program (gxp), for the stats */
static uint64_t g_rb_verts, g_rb_bytes;
static uint64_t g_t_ns[8], g_t_n[8]; /* 0 whole draw, 1 index check, 2 index convert, 3 vertex check, 4 vertex
                                          convert, 5 fallback (CPU transform), 6 the draw's setup (before the GPU
                                          path), 7 the mesh's state and submission */
static inline uint64_t tns(void) { return gow_clock_ns(); }
/* a draw's steps are timed in one draw of seven, counted seven times (the whole draw, step 0, in every one) */
enum { TIMED_EVERY = 7 };
static bool g_timed;
void gxm_soft_counters(uint64_t *draw_ns, uint64_t *draws, uint64_t *native)
{
	*draw_ns = g_t_ns[0];
	*draws = g_t_n[0];
	*native = g_native_total;
}

void gxm_soft_stats(char *out, unsigned size, double frames)
{
	snprintf(out, size, "draw %.1f ms (%.0f), idx check %.1f (%.0f) conv %.1f (%.0f), vtx check %.1f (%.0f) conv %.1f (%.0f), "
		"cpu path %.1f (%.0f), setup %.1f, mesh submit %.1f", g_t_ns[0] / 1e6 / frames, g_t_n[0] / frames,
		g_t_ns[1] / 1e6 / frames, g_t_n[1] / frames, g_t_ns[2] / 1e6 / frames, g_t_n[2] / frames, g_t_ns[3] / 1e6 / frames,
		g_t_n[3] / frames, g_t_ns[4] / 1e6 / frames, g_t_n[4] / frames, g_t_ns[5] / 1e6 / frames, g_t_n[5] / frames,
		g_t_ns[6] / 1e6 / frames, g_t_ns[7] / 1e6 / frames);
	memset(g_t_ns, 0, sizeof g_t_ns);
	memset(g_t_n, 0, sizeof g_t_n);
	size_t len = strlen(out);
	len += (size_t)snprintf(out + len, size - len, "; %.0f vertices converted (%.0f KB):", g_rb_verts / frames, g_rb_bytes / frames / 1024.0);
	for (int i = 0; i < 16 && g_rb[i].vp && len < size - 40u; ++i)
		len += (size_t)snprintf(out + len, size - len, " %08X %.0fv/%.1f", (unsigned)g_rb[i].vp, g_rb[i].verts / frames,
			g_rb[i].rebuilds / frames);
	memset(g_rb, 0, sizeof g_rb);
	g_rb_verts = g_rb_bytes = 0;
}
#define TSTART(k) uint64_t t_##k = (k) == 0 || g_timed ? tns() : 0u
#define TEND(k) (g_t_ns[k] += (k) == 0 ? tns() - t_##k : g_timed ? (tns() - t_##k) * TIMED_EVERY : 0u, g_t_n[k]++)

/* ---- the GPU path: the draw's triangles, transformed here, rasterized by Xenos (graphics/xenos/gxm_gpu.c) ---- */
enum { GPU_BATCH_V = 32768, GPU_BATCH_I = 65535 / 3 * 3 };
static GxmGpuVertex g_gv[GPU_BATCH_V];
static uint32_t g_gi[GPU_BATCH_I];
static uint32_t g_slot[VCACHE], g_slot_gen[VCACHE], g_slot_g;

typedef struct {
	DrawCtx *d;
	GxmGpuDraw dr;
	uint32_t nv, ni;
} GpuBatch;

static void gpu_flush(GpuBatch *b)
{
	if (b->ni)
		gxm_gpu_draw(&b->dr, g_gv, b->nv, g_gi, b->ni);
	b->nv = b->ni = 0;
	if (++g_slot_g == 0) {
		memset(g_slot_gen, 0, sizeof g_slot_gen);
		g_slot_g = 1;
	}
}

static inline uint32_t gpu_pack(float v)
{
	return to8(v);
}

static void gpu_corner(GpuBatch *b, uint32_t index, const Vtx *t)
{
	uint32_t slot;
	if (index < VCACHE && g_slot_gen[index] == g_slot_g) {
		slot = g_slot[index];
	} else {
		slot = b->nv++;
		GxmGpuVertex *o = &g_gv[slot];
		o->x = t->X;
		o->y = t->Y;
		o->z = t->Z;
		o->w = t->w;
		o->rgba = gpu_pack(t->r) | gpu_pack(t->g) << 8 | gpu_pack(t->b) << 16 | gpu_pack(t->a) << 24;
		o->u = t->u;
		o->v = t->v;
		if (index < VCACHE) {
			g_slot[index] = slot;
			g_slot_gen[index] = g_slot_g;
		}
	}
	g_gi[b->ni++] = slot;
}

static void gpu_triangle(GpuBatch *b, const uint32_t ix[3], const Vtx *t0, const Vtx *t1, const Vtx *t2)
{
	GxmSoftState *s = b->d->s;
	/* a vertex with no finite position (a broken or unloaded mesh) would hang a GPU (it lost X360 Mobile's device) */
	const Vtx *tv[3] = {t0, t1, t2};
	for (int k = 0; k < 3; ++k) {
		float m = fabsf(tv[k]->X) + fabsf(tv[k]->Y) + fabsf(tv[k]->Z) + fabsf(tv[k]->w);
		if (!(m < 1e18f) || !(fabsf(tv[k]->u) + fabsf(tv[k]->v) < 1e9f))
			return;
	}
	if (t0->w > 1e-5f && t1->w > 1e-5f && t2->w > 1e-5f) {
		/* in front of the camera: culled as the CPU path does (screen area, y down) */
		float area = (t1->x - t0->x) * (t2->y - t0->y) - (t2->x - t0->x) * (t1->y - t0->y);
		if (!(fabsf(area) >= 1e-6f))
			return;
		if ((s->cull == 1 && area > 0) || (s->cull == 2 && area < 0))
			return;
	} else if (t0->w <= 0.f && t1->w <= 0.f && t2->w <= 0.f) {
		return; /* wholly behind */
	}
	if (b->nv + 3u > GPU_BATCH_V || b->ni + 3u > GPU_BATCH_I)
		gpu_flush(b);
	gpu_corner(b, ix[0], t0);
	gpu_corner(b, ix[1], t1);
	gpu_corner(b, ix[2], t2);
}


static void gpu_state(DrawCtx *d, GxmGpuDraw *dr)
{
	GxmSoftState *s = d->s;
	dr->textured = d->fp.textured;
	memcpy(dr->tex, s->textures[0], sizeof dr->tex);
	dr->palette = s->texture_palette[0];
	dr->clamp = d->clamp;
	dr->blend = d->blend;
	dr->blend_info = d->blend_info;
	/* a model's solid pass (it writes depth) blended ONE, 1 - SA: its texture's alpha is gloss, not cover, and GoW's
	 * shader writes it opaque; blended by that alpha, enemies came out see-through */
	/* (not the gloss programs, whose alpha is the texture's cover, nor a model's translucent second pass) */
	if (d->blend && d->vp.model && s->depth_write && ((d->blend_info >> 16) & 15u) == 1u &&
		((d->blend_info >> 20) & 15u) == 5u && !(gxm_gpu_debug & 0x2000u) && d->fp.fkind != 1 && d->atest != 2 &&
		!(d->vp.light_dir >= 0 && !d->vp.vcolor_x2))
		dr->blend = false;
	dr->depth_only = d->depth_only;
	dr->alpha_ref = d->fp.alpha_test >= 0 ? d->alpha_ref : -1.f;
	dr->fkind = d->fp.fkind;
	dr->atest = d->fp.alpha_test >= 0 ? d->atest : 0;
	if (d->fp.yuv[0] && d->fp.yuv[1] && d->fp.yuv[2] && d->fp.yuv[3] && s->fragment_uniforms) {
		/* a Bink movie frame: the three planes, and the constants that make colour of them */
		dr->yuv = true;
		{
			/* the planes' bytes near their middle, once a while into a movie: is the colour in the data? */
			static unsigned seen;
			if (++seen == 120u) {
				uint32_t avg[3] = {0, 0, 0}, lo[3] = {255, 255, 255}, hi[3] = {0, 0, 0};
				const uint32_t *t3[3] = {s->textures[0], s->textures[1], s->textures[2]};
				for (int k = 0; k < 3; ++k) {
					uint32_t w = t3[k][2] & 0xFFFFu, h = t3[k][2] >> 16, st = t3[k][3] & 0xFFFFu;
					uint32_t row = t3[k][0] + (h / 2u) * (st ? st : w);
					for (uint32_t x = 0; x < 64u && x < w; ++x) {
						uint32_t b = RD8(row + w / 4u + x);
						avg[k] += b;
						lo[k] = b < lo[k] ? b : lo[k];
						hi[k] = b > hi[k] ? b : hi[k];
					}
				}
				xsdk_log_write("vita: Bink planes mid-row: y %u (%u..%u), cr %u (%u..%u), cb %u (%u..%u)", avg[0] / 64u, lo[0],
					hi[0], avg[1] / 64u, lo[1], hi[1], avg[2] / 64u, lo[2], hi[2]);
			}
		}
		memcpy(dr->yuv_tex[0], s->textures[1], sizeof dr->yuv_tex[0]);
		memcpy(dr->yuv_tex[1], s->textures[2], sizeof dr->yuv_tex[1]);
		for (int k = 0; k < 5; ++k)
			for (int j = 0; j < 4; ++j)
				dr->yuv_c[k * 4 + j] = d->fp.yuv[k] ? f32_of(RD32(s->fragment_uniforms +
					((uint32_t)d->fp.yuv[k] - 1u + (uint32_t)j) * 4u)) : (k == 4 ? 1.f : 0.f);
		if (gxm_gpu_debug & 0x80000u) {
			/* diagnostics: the packed planes as they are (red luma, green Cr, blue Cb) */
			static const float raw[20] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 1, 1, 1};
			memcpy(dr->yuv_c, raw, sizeof raw);
		}
		if (gxm_gpu_debug & 0x100000u) {
			/* diagnostics: only adj (0.5, 0.25, 0.75): a flat colour if it reaches the shader */
			static const float flat[20] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0.5f, 0.25f, 0.75f, 0, 1, 1, 1, 1};
			memcpy(dr->yuv_c, flat, sizeof flat);
		}
		{
			static unsigned said;
			if (said++ % 300u == 0u && said < 3000u)
				xsdk_log_write("vita: Bink constants: yscale %.3f %.3f %.3f crc %.3f %.3f %.3f cbc %.3f %.3f %.3f adj %.3f %.3f %.3f "
					"consta %.3f %.3f %.3f %.3f", dr->yuv_c[0], dr->yuv_c[1], dr->yuv_c[2], dr->yuv_c[4], dr->yuv_c[5],
					dr->yuv_c[6], dr->yuv_c[8], dr->yuv_c[9], dr->yuv_c[10], dr->yuv_c[12], dr->yuv_c[13], dr->yuv_c[14],
					dr->yuv_c[16], dr->yuv_c[17], dr->yuv_c[18], dr->yuv_c[19]);
		}
	}
	/* GoW's textured programs blended with a source factor of ONE weigh the colour by its alpha themselves: the font
	 * (ONE, 1 - SA) and the additive particles (ONE, ONE), which without it piled up into white clouds */
	/* not the models (bone indices: their textures' alpha is gloss, and weighing by it made Kratos and the enemies
	 * see-through) */
	{
		uint32_t cs = (d->blend_info >> 16) & 15u, cd = (d->blend_info >> 20) & 15u;
		dr->premultiply = !(gxm_gpu_debug & 1u) && d->fp.textured && d->blend && cs == 1u &&
			(cd == 1u || (cd == 5u && !d->vp.model));
		/* lit models without vertex colour: their alpha is g_specular.w (the Android port's translations), the colour
		 * weighed by it: the menu's glow hulls around Kratos's head (alpha 0) were drawn solid orange over his face */
		if (d->vp.model && d->vp.light_dir >= 0 && !d->vp.vcolor_x2 && d->fp.fkind == 0 && d->blend && cs == 1u && cd == 5u)
			dr->premultiply = true;
	}
	/* GoW's fog: the factor pass, a layer (gxm_gpu.c) */
	dr->fog = 0;
	if (fog_pass(d) && s->vertex_uniforms) {
		uint32_t U = s->vertex_uniforms;
		dr->fog = 1;
		for (int k = 0; k < 4; ++k)
			dr->fog_c[k] = f32_of(RD32(U + (uint32_t)(d->vp.fog_params + k) * 4u));
		/* texcoord2 = texcoord + (width.x, height.y), texcoord3 = texcoord + (width.z, height.y) */
		dr->fog_c[4] = d->vp.resolve_w >= 0 ? f32_of(RD32(U + (uint32_t)d->vp.resolve_w * 4u)) : 0.f;
		dr->fog_c[5] = d->vp.resolve_w >= 0 ? f32_of(RD32(U + (uint32_t)(d->vp.resolve_w + 2) * 4u)) : 0.f;
		dr->fog_c[6] = d->vp.resolve_h >= 0 ? f32_of(RD32(U + (uint32_t)(d->vp.resolve_h + 1) * 4u)) : 0.f;
		dr->premultiply = false;
		dr->alpha_ref = -1.f;
	} else if (fog_layer(d) && s->vertex_uniforms) {
		dr->fog = 2;
		dr->fog_tex = s->textures[1][0];
		dr->fog_c[0] = f32_of(RD32(s->vertex_uniforms + (uint32_t)d->vp.fog_offset * 4u));
		dr->fog_c[1] = f32_of(RD32(s->vertex_uniforms + (uint32_t)(d->vp.fog_offset + 1) * 4u));
		dr->premultiply = false;
	}
	dr->depth_test = s->has_depth && (s->depth_func != 7 || s->depth_write);

	dr->depth_func = s->depth_func;
	dr->depth_write = s->depth_write;
	dr->bias_factor = s->bias_factor;
	dr->bias_units = s->bias_units;
	if (dr->depth_test && s->depth_func == 1u && !s->depth_write && !dr->bias_factor && !dr->bias_units &&
		!(gxm_gpu_debug & 0x4000u)) {
		/* a second pass over what a draw just wrote, depth LESS and not written (a model's translucent part, where the
		 * first pass's alpha test cut it): on the Vita both passes work out the same depth and LESS fails wherever the
		 * first one drew. Here the two programs, compiled apart, round apart, and the second pass came through on
		 * whole triangles (patches changing from frame to frame on the menu Kratos's face). Pushed back a few depth
		 * steps, a tie loses and what lies behind (the cut parts) still passes */
		dr->bias_units = 64;
		dr->bias_factor = 2;
	}
	dr->clip_x0 = s->clip_x0;
	dr->clip_y0 = s->clip_y0;
	dr->clip_x1 = s->clip_x1;
	dr->clip_y1 = s->clip_y1;
	/* the stencil test, when it does something */
	const bool st = s->has_depth && !(gxm_gpu_debug & 0x100000u) &&
		((s->stencil[0] & 0xFFFFu) != 7u || (s->two_sided && (s->stencil[1] & 0xFFFFu) != 7u));
	dr->stencil = st ? s->stencil[0] : 0u;
	dr->stencil_back = st ? s->stencil[1] : 0u;
	dr->stencil_ref = s->stencil_ref[0];
	dr->stencil_ref_back = s->stencil_ref[1];
	dr->two_sided = st && s->two_sided;
}

static void gpu_submit(DrawCtx *d, uint32_t vp, uint32_t primitive, uint32_t index_type, uint32_t indices,
	uint32_t count, const float *mp, const float *ucol)
{
	GpuBatch b = {.d = d};
	gpu_state(d, &b.dr);
	/* a scale over 1 (the filter's, up to 2): a vertex colour stops at 1, so what is above it is added in a second pass */
	static bool above;
	float over[4] = {ucol[0] - 1.f, ucol[1] - 1.f, ucol[2] - 1.f, ucol[3] - 1.f};
	const bool twice = d->vp.post == 1 && !above && over[0] > 0.004f;
	if (above) {
		b.dr.blend = true;
		b.dr.blend_info = 0x1111110Fu; /* ONE, ONE, add; every channel */
	}
	if (++g_slot_g == 0) {
		memset(g_slot_gen, 0, sizeof g_slot_gen);
		g_slot_g = 1;
	}
	bool u32 = index_type == 0x01000000u;
#define IDX(i) (u32 ? RD32(indices + (i) * 4u) : RD16(indices + (i) * 2u))
	Vtx t[3];
	uint32_t ix[3];
	switch (primitive >> 26) {
	case 0:
		for (uint32_t i = 0; i + 2 < count; i += 3) {
			ix[0] = IDX(i), ix[1] = IDX(i + 1), ix[2] = IDX(i + 2);
			if (vertex(d, vp, ix[0], mp, ucol, &t[0]) && vertex(d, vp, ix[1], mp, ucol, &t[1]) &&
				vertex(d, vp, ix[2], mp, ucol, &t[2]))
				gpu_triangle(&b, ix, &t[0], &t[1], &t[2]);
		}
		break;
	case 3:
		for (uint32_t i = 0; i + 2 < count; ++i) {
			uint32_t a = IDX(i), c1 = IDX(i + 1), c2 = IDX(i + 2);
			if (!(vertex(d, vp, a, mp, ucol, &t[0]) && vertex(d, vp, c1, mp, ucol, &t[1]) &&
					vertex(d, vp, c2, mp, ucol, &t[2])))
				continue;
			if (i & 1) {
				uint32_t sw[3] = {c1, a, c2};
				gpu_triangle(&b, sw, &t[1], &t[0], &t[2]);
			} else {
				uint32_t ord[3] = {a, c1, c2};
				gpu_triangle(&b, ord, &t[0], &t[1], &t[2]);
			}
		}
		break;
	case 1: /* lines */
		for (uint32_t i = 0; i + 1 < count; i += 2) {
			Vtx q[4];
			if (vertex(d, vp, IDX(i), mp, ucol, &t[0]) && vertex(d, vp, IDX(i + 1), mp, ucol, &t[1]) &&
				line_strip(d, t[0], t[1], q)) {
				/* (corners of its own: not looked up among the mesh's vertices) */
				static const uint32_t own[3] = {VCACHE, VCACHE, VCACHE};
				gpu_triangle(&b, own, &q[0], &q[1], &q[2]);
				gpu_triangle(&b, own, &q[2], &q[1], &q[3]);
			}
		}
		break;
	case 4:
		ix[0] = IDX(0);
		if (vertex(d, vp, ix[0], mp, ucol, &t[0]))
			for (uint32_t i = 1; i + 1 < count; ++i) {
				ix[1] = IDX(i), ix[2] = IDX(i + 1);
				if (vertex(d, vp, ix[1], mp, ucol, &t[1]) && vertex(d, vp, ix[2], mp, ucol, &t[2]))
					gpu_triangle(&b, ix, &t[0], &t[1], &t[2]);
			}
		break;
	default:
		break;
	}
#undef IDX
	gpu_flush(&b);
	if (twice) {
		above = true;
		++g_vgen; /* (the vertices kept have the first pass's colour) */
		gpu_submit(d, vp, primitive, index_type, indices, count, mp, over);
		++g_vgen;
		above = false;
	}
}

/* ---- the GPU path for GoW's vertex programs: the game's buffers cached on the GPU, transformed there ---- */
static bool g_hash_all; /* guest_hash reads every word of a large buffer too */
static uint32_t guest_hash(uint32_t a, uint32_t n, uint32_t h)
{
	if (!n || !gow_guest_range_valid(a, n))
		return h ^ 0x5EEDu;
	/* every word of a small buffer (UI and particles are rewritten each frame); a sample of a large one */
	uint32_t step = n <= 16384u || g_hash_all ? 4u : 64u;
	const uint32_t *w = (a & 3u) ? 0 : (const uint32_t *)gow_guest_host_ptr(a, n);
	if (w) {
		/* the words as they lie (no byte swap: only equality matters), four chains at once: one multiply after
		 * another, each waiting for the last, was most of the draw path's checks (~6 ms a frame in fights) */
		uint32_t m = step / 4u, nw = n / 4u, i = 0, h0 = h, h1 = h ^ 0x9E3779B9u, h2 = h ^ 0x85EBCA6Bu, h3 = h ^ 0xC2B2AE35u;
		/* (the same words in the same order, a cache line at a time with the line 512 bytes ahead fetched: the
		 * buffers the game rewrites each frame are hashed whole at every draw, ~2-4 ms a frame in fights, most of it
		 * waiting on memory) */
		if (m == 1u)
			for (; i + 32u <= nw; i += 32u) {
				__builtin_prefetch(w + i + 128u);
				for (uint32_t k = i; k < i + 32u; k += 4u) {
					h0 = (h0 ^ w[k]) * 16777619u;
					h1 = (h1 ^ w[k + 1u]) * 16777619u;
					h2 = (h2 ^ w[k + 2u]) * 16777619u;
					h3 = (h3 ^ w[k + 3u]) * 16777619u;
				}
			}
		for (; i + 3u * m < nw; i += 4u * m) {
			if (m > 1u)
				__builtin_prefetch(w + i + 16u * m);
			h0 = (h0 ^ w[i]) * 16777619u;
			h1 = (h1 ^ w[i + m]) * 16777619u;
			h2 = (h2 ^ w[i + 2u * m]) * 16777619u;
			h3 = (h3 ^ w[i + 3u * m]) * 16777619u;
		}
		for (; i < nw; i += m)
			h0 = (h0 ^ w[i]) * 16777619u;
		h = (h0 ^ (h1 << 7 | h1 >> 25) ^ (h2 << 13 | h2 >> 19) ^ (h3 << 19 | h3 >> 13)) * 16777619u;
	} else
		for (uint32_t off = 0; off + 4u <= n; off += step)
			h = (h ^ RD32(a + off)) * 16777619u;
	h = (h ^ (n >= 4u ? RD32(a + n - 4u) : RD8(a))) * 16777619u;
	return h;
}

/* 16-bit guest indices (little-endian, as they lie in host memory at hp, 2-aligned) into 32-bit big-endian words at
 * dst (GPU memory, write-combined); returns the largest. With hash: hp is 4-aligned and the bytes few enough for
 * guest_hash to read every word, and *hash (on entry its seed) becomes exactly what guest_hash gives, from the same
 * pass. The index stream of a fight (~1 MB a frame, the strips built anew each frame) took the Render thread ~4.5 ms
 * one 32-bit store at a time, plus ~2 ms reading it again for the hash: VMX loads with a prefetch ahead and 128-bit
 * stores into the write-combined memory instead (docs/HARDWARE.md in the SDK: 1485 MB/s against 517) */
static bool g_idx16_scalar; /* the VMX way found different from the scalar one: the scalar from then on */
/* 16-bit guest indices (little-endian, as they lie in host memory at hp, 2-aligned) into big-endian 16-bit indices
 * at dst (GPU memory, write-combined: written as whole words, the last half of an odd count's last word 0); returns
 * the largest. With hash: hp is 4-aligned and the bytes few enough for guest_hash to read every word, and *hash (on
 * entry its seed) becomes exactly what guest_hash gives, from the same pass. The index stream of a fight (~1 MB a
 * frame, the strips built anew each frame) took the Render thread ~4.5 ms widened to 32 bits one store at a time,
 * plus ~2 ms reading it again for the hash: 16 bits as the game has them (the GPU reads big-endian 16-bit indices),
 * VMX loads with a prefetch ahead and 128-bit stores into the write-combined memory (the SDK's docs/HARDWARE.md:
 * 1485 MB/s against 517) */
static uint32_t idx16_work(const uint8_t *hp, uint32_t indices, uint32_t count, volatile uint32_t *dst,
	uint32_t *hash)
{
	const uint16_t *q = (const uint16_t *)hp;
	uint32_t mx = 0, i = 0;
	uint32_t h = hash ? *hash : 0, h0 = h, h1 = h ^ 0x9E3779B9u, h2 = h ^ 0x85EBCA6Bu, h3 = h ^ 0xC2B2AE35u;
#if defined(__ALTIVEC__) && (defined(__PPC__) || defined(__powerpc__))
	if (!g_idx16_scalar && !((uintptr_t)dst & 15u) && count >= 8u) {
		typedef __vector unsigned char V8;
		typedef __vector unsigned short V16;
		typedef __vector unsigned int V32;
		/* each little-endian halfword swapped */
		const V8 swap = {1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14};
		const V8 align = vec_lvsl(0, hp);
		V16 vmax = (V16)vec_splat_u8(0);
		V32 vh = {h0, h1, h2, h3};
		const V32 s1 = vec_splat_u32(1), s4 = vec_splat_u32(4), s7 = vec_splat_u32(7), s8 = vec_splat_u32(8);
		const V32 s24 = vec_add(vec_splat_u32(12), vec_splat_u32(12));
		__vector unsigned char *out = (__vector unsigned char *)(uintptr_t)dst;
		uint32_t groups = count / 8u;
		for (uint32_t g = 0; g < groups; ++g) {
			const uint8_t *p = hp + g * 16u;
			__builtin_prefetch(p + 256);
			V8 s = vec_perm(vec_ld(0, p), vec_ld(15, p), align);
			if (hash) {
				/* the four FNV chains, one a lane: words i..i+3 of a group of four, as guest_hash takes them; times
				 * 16777619 = 2^24 + 256 + 128 + 16 + 2 + 1, in shifts (VMX has no 32-bit multiply) */
				V32 x = vec_xor(vh, (V32)s);
				vh = vec_add(vec_add(vec_add(x, vec_sl(x, s1)), vec_add(vec_sl(x, s4), vec_sl(x, s7))),
					vec_add(vec_sl(x, s8), vec_sl(x, s24)));
			}
			V8 o = vec_perm(s, s, swap);
			vmax = vec_max(vmax, (V16)o);
			out[g] = o;
		}
		union { V16 v; uint16_t w[8]; } m = {vmax};
		for (int k = 0; k < 8; ++k)
			mx = m.w[k] > mx ? m.w[k] : mx;
		union { V32 v; uint32_t w[4]; } hv = {vh};
		h0 = hv.w[0], h1 = hv.w[1], h2 = hv.w[2], h3 = hv.w[3];
		i = groups * 8u;
	}
#endif
	for (uint32_t k = i; k < count; k += 2u) {
		uint32_t a = __builtin_bswap16(q[k]), b = k + 1u < count ? __builtin_bswap16(q[k + 1u]) : 0u;
#if !(defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
		a = q[k], b = k + 1u < count ? q[k + 1u] : 0u;
#endif
		dst[k / 2u] = a << 16 | b;
		mx = a > mx ? a : mx;
		mx = b > mx ? b : mx;
	}
	if (hash) {
		/* the rest as guest_hash does: the groups of four words left to its four chains, the last up to 3 to h0 */
		const uint32_t *w = (const uint32_t *)hp;
		uint32_t nw = count / 2u, j = i / 2u;
		for (; j + 3u < nw; j += 4u) {
			h0 = (h0 ^ w[j]) * 16777619u;
			h1 = (h1 ^ w[j + 1u]) * 16777619u;
			h2 = (h2 ^ w[j + 2u]) * 16777619u;
			h3 = (h3 ^ w[j + 3u]) * 16777619u;
		}
		for (; j < nw; ++j)
			h0 = (h0 ^ w[j]) * 16777619u;
		uint32_t n = count * 2u;
		h = (h0 ^ (h1 << 7 | h1 >> 25) ^ (h2 << 13 | h2 >> 19) ^ (h3 << 19 | h3 >> 13)) * 16777619u;
		h = (h ^ (n >= 4u ? RD32(indices + n - 4u) : RD8(indices))) * 16777619u;
		*hash = h;
	}
	return mx;
}

/* the first 200 conversions checked against the scalar way and guest_hash */
static uint32_t idx16_convert(const uint8_t *hp, uint32_t indices, uint32_t count, volatile uint32_t *dst,
	uint32_t *hash)
{
	static uint32_t checks;
	uint32_t seed = hash ? *hash : 0, mx = idx16_work(hp, indices, count, dst, hash);
	if (g_idx16_scalar || checks >= 200u || count < 8u)
		return mx;
	const uint16_t *q = (const uint16_t *)hp;
	uint32_t want = 0, bad = 0;
	for (uint32_t k = 0; k < count; ++k) {
		uint32_t v = __builtin_bswap16(q[k]);
#if !(defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
		v = q[k];
#endif
		want = v > want ? v : want;
		uint32_t got = dst[k / 2u];
		bad += (k & 1u ? got & 0xFFFFu : got >> 16) != v;
	}
	bad += (count & 1u) && (dst[count / 2u] & 0xFFFFu);
	uint32_t gh = hash ? guest_hash(indices, count * 2u, seed) : 0;
	if (bad || want != mx || (hash && gh != *hash)) {
		g_idx16_scalar = true;
		xsdk_log_write("gow: index check: VMX conversion differs (%u indices, largest %u/%u, hash %08X/%08X): scalar from now on",
			(unsigned)bad, (unsigned)mx, (unsigned)want, hash ? (unsigned)*hash : 0u, (unsigned)gh);
		uint32_t h2 = seed;
		mx = idx16_work(hp, indices, count, dst, hash ? &h2 : 0);
		if (hash)
			*hash = h2;
		return mx;
	}
	if (++checks == 200u)
		xsdk_log_write("gow: index check: 200 VMX conversions alike: no more checks");
	return mx;
}

/* whether a cached buffer's bytes are checked again now: one not yet found stable (or seen rewritten by the game)
 * at every draw, as before; one unchanged for 16 checks and never rewritten once in 4 frames. Checking every buffer
 * every frame took the console's draw path ~13 ms in gameplay; a buffer's first change shows at most 3 frames late,
 * and it is checked every frame from then on */
static inline bool buf_due(const GxmGpuBuf *b, uint32_t frame)
{
	if (b->stable < 16u || b->dynamic)
		return b->checked != frame || b->stable < 16u;
	return frame - b->checked >= 4u;
}

/* a large buffer's sampled hash misses a change between its samples (the game streams the ship's parts in and out
 * of the same memory): kept, the GPU drew the old vertices or indices (parts of the ship missing, the sky showing
 * through, stray zigzag edges). Every word is read once every 8 frames, a different eighth of the buffers each frame;
 * true when that found a change. */
static bool full_check_changed(GxmGpuBuf *b, uint32_t frame, uint32_t (*hash_all)(const void *), const void *arg)
{
	if (((frame + (b->key[0] >> 4) + b->key[1]) & 7u) != 0u)
		return false;
	g_hash_all = true;
	uint32_t f = hash_all(arg) | 1u;
	g_hash_all = false;
	if (!b->full) {
		b->full = f;
		return false;
	}
	if (f == b->full)
		return false;
	static unsigned said;
	if (said++ < 12u)
		xsdk_log_write("vita: GXM: a buffer changed where its sampled hash did not look (%08X, %u bytes): sent again",
			(unsigned)b->key[0], (unsigned)b->bytes);
	return true;
}

typedef struct {
	bool ok;
	uint32_t base, stride, offset, format, comps;
	const uint8_t *host; /* the first vertex's attribute in host memory, when the whole buffer lies in one slice */
} Attr;

/* an attribute of vertex v: straight from host memory for the formats GoW's buffers use (f32, f16, u8n, u8), else
 * through fetch(); the generic path cost the console over a microsecond a vertex, and particles are rewritten each
 * frame */
static inline void read_attr(const Attr *a, uint32_t v, float out[4])
{
	if (!a->host) {
		fetch(a->base + v * a->stride + a->offset, a->format, a->comps, out);
		return;
	}
	const uint8_t *p = a->host + (size_t)v * a->stride;
	uint32_t n = a->comps < 4u ? a->comps : 4u;
	out[0] = out[1] = out[2] = 0.f;
	out[3] = 1.f;
	switch (a->format) {
	case 9:
		for (uint32_t i = 0; i < n; ++i) {
			uint32_t w;
			memcpy(&w, p + 4u * i, 4);
			w = GOW_LE32(w);
			memcpy(&out[i], &w, 4);
		}
		break;
	case 8:
		for (uint32_t i = 0; i < n; ++i)
			out[i] = f16_of((uint16_t)(p[2u * i] | p[2u * i + 1u] << 8));
		break;
	case 4:
		for (uint32_t i = 0; i < n; ++i)
			out[i] = (float)p[i] * (1.f / 255.f);
		break;
	case 5: /* s8n (the models' normals) */
		for (uint32_t i = 0; i < n; ++i)
			out[i] = fmaxf((float)(int8_t)p[i] * (1.f / 127.f), -1.f);
		break;
	default: /* 0: u8 */
		for (uint32_t i = 0; i < n; ++i)
			out[i] = (float)p[i];
		break;
	}
}

static void attr_host(Attr *a, uint32_t n)
{
	a->host = 0;
	if (!a->ok || !n || !(a->format == 9u || a->format == 8u || a->format == 5u || a->format == 4u || a->format == 0u))
		return;
	uint32_t first = a->base + a->offset, last = first + (n - 1u) * a->stride + 16u;
	if (first >> 24 == last >> 24 && last > first && gow_guest_range_valid(first, last - first))
		a->host = G(first);
}

static void attr_desc(GxmSoftState *s, uint32_t vp, int reg, Attr *a)
{
	uint32_t stream, nstreams = RD32(vp + 8);
	a->host = 0;
	a->ok = attr_of(vp, reg, &stream, &a->offset, &a->format, &a->comps) && stream < nstreams && stream < 4u;
	if (a->ok) {
		a->base = s->streams[stream];
		a->stride = RD16(vp + 16 + 16u * 8u + stream * 4u);
		/* a stream the game left unset (GoW II, ~16 min in: read of guest 0 on the console) */
		a->ok = a->base != 0u;
	}
}

/* a float as a half (round to nearest; big values to the largest, tiny ones to zero, NaN to zero) */
static inline uint32_t half_of(float f)
{
	if (!(f == f))
		return 0;
	uint32_t u;
	memcpy(&u, &f, 4);
	uint32_t sign = (u >> 16) & 0x8000u;
	int e = (int)((u >> 23) & 0xFFu) - 127 + 15;
	uint32_t m = u & 0x7FFFFFu;
	if (e >= 31)
		return sign | 0x7BFFu;
	if (e <= 0)
		return sign;
	uint32_t h = sign | (uint32_t)e << 10 | m >> 13;
	if (m & 0x1000u)
		++h; /* (a carry into the exponent is right) */
	return h & 0xFFFFu;
}

/* -1..1 as a signed normalized byte */
static inline uint32_t snorm8_of(float f)
{
	f = f > 1.f ? 1.f : f < -1.f ? -1.f : (f == f ? f : 0.f);
	int v = (int)lrintf(f * 127.f);
	return (uint32_t)(uint8_t)(int8_t)v;
}

static inline uint32_t fbits(float f)
{
	uint32_t u;
	memcpy(&u, &f, 4);
	return u;
}

/* every word of an index buffer / of a vertex buffer's attribute streams (full_check_changed) */
static uint32_t idx_hash_all(const void *arg)
{
	const struct { uint32_t a, n; } *p = arg;
	return guest_hash(p->a, p->n, 2166136261u);
}
struct VtxHashArg {
	const Attr *as[5];
	uint32_t n;
};
static uint32_t vtx_hash_all(const void *arg)
{
	const struct VtxHashArg *p = arg;
	uint32_t h = 2166136261u, bases[5] = {0, 0, 0, 0, 0};
	for (int k = 0; k < 5; ++k) {
		bool dup = false;
		for (int j = 0; j < k; ++j)
			dup |= p->as[j]->ok && bases[j] == p->as[k]->base;
		bases[k] = p->as[k]->ok ? p->as[k]->base : 0;
		if (p->as[k]->ok && !dup)
			h = guest_hash(p->as[k]->base, p->as[k]->stride * p->n, h);
	}
	return h;
}

/* a colour byte as the half the GPU vertex holds, for each way the game's colours are read: u8 (0) or u8n (4), in the
 * PS2's scale (rgb / 128, alpha / 255) or not; made once */
static const uint16_t *colour_table(uint32_t format, bool ps2, bool alpha)
{
	static uint16_t tab[8][256];
	static bool made[8];
	int k = (format == 4u ? 4 : 0) | (ps2 ? 2 : 0) | (alpha ? 1 : 0);
	if (!made[k]) {
		for (int b = 0; b < 256; ++b) {
			float c = format == 4u ? (float)b * (1.f / 255.f) : (float)b;
			if (ps2)
				c *= alpha ? 1.f / 255.f : 1.f / 128.f;
			tab[k][b] = (uint16_t)half_of(c);
		}
		made[k] = true;
	}
	return tab[k];
}

/* vertices made sixteen at a time in cached memory, then copied to the GPU's write-combined memory two words a store
 * (word stores reach ~500 MB/s there, 64-bit ones ~880). Put together one vertex at a time on the stack and read back at
 * once, each waited for its own stores to land: some 1000 clocks a vertex in GoW II's fight with Perseus, 10 to 17 ms a
 * frame */
enum { VBLOCK = 16 };
static inline void vblock_out(volatile uint32_t *o, const uint32_t *b, uint32_t words)
{
	uint32_t w = 0;
	if (!((uintptr_t)o & 7u)) {
		typedef uint64_t __attribute__((may_alias)) pair;
		volatile pair *o8 = (volatile pair *)(uintptr_t)o;
		const pair *b8 = (const pair *)b;
		for (; w + 8u <= words; w += 8u) {
			uint64_t a0 = b8[w / 2u], a1 = b8[w / 2u + 1u], a2 = b8[w / 2u + 2u], a3 = b8[w / 2u + 3u];
			o8[w / 2u] = a0, o8[w / 2u + 1u] = a1, o8[w / 2u + 2u] = a2, o8[w / 2u + 3u] = a3;
		}
	}
	for (; w < words; ++w)
		o[w] = b[w];
}
/* a little-endian word / half at any address (one load on the Xenon) */
typedef struct { uint32_t v; } __attribute__((packed, may_alias)) vb_u32;
typedef struct { uint16_t v; } __attribute__((packed, may_alias)) vb_u16;
static inline uint32_t vb_rd32(const uint8_t *p) { return GOW_LE32(((const vb_u32 *)p)->v); }
static inline uint32_t vb_rd16(const uint8_t *p) { return GOW_LE16(((const vb_u16 *)p)->v); }
/* f16_of's float, as its bits, without a float register */
static inline uint32_t f16_bits(uint32_t h)
{
	uint32_t sign = (h & 0x8000u) << 16, e = (h >> 10) & 31u, m = h & 0x3FFu;
	if (__builtin_expect(e - 1u < 30u, 1))
		return sign | (e + 112u) << 23 | m << 13;
	return fbits(f16_of((uint16_t)h));
}

/* half_of of a float's bits, without a float register */
static inline uint32_t half_bits(uint32_t u)
{
	uint32_t sign = (u >> 16) & 0x8000u, m = u & 0x7FFFFFFFu;
	if (__builtin_expect(m - 0x38800000u < 0x0F000000u, 1)) /* 2^-14 to 2^16: round to nearest, a half up */
		return (sign | (m - 0x38000000u) >> 13) + ((m >> 12) & 1u);
	return m < 0x38800000u ? sign : m > 0x7F800000u ? 0u : sign | 0x7BFFu;
}
/* a float's bits as an int in the floats' order */
static inline int32_t float_order(uint32_t u)
{
	return u & 0x80000000u ? -(int32_t)(u & 0x7FFFFFFFu) : (int32_t)u;
}

/* the vertices of the formats GoW's models and effects use (f32 positions, u8 / u8n / f32 colours, f32 / f16 uv, u8 bones,
 * s8n normals), straight from host memory into the GPU's 40-byte vertices: the same values as gpu_mesh's general loop
 * (read_attr), without going through floats for the colours, bones and normals. That loop cost the console about a
 * microsecond a vertex, and the effects (the blades' fire, ~15000 vertices) are made again every frame. false: a format
 * it doesn't take (the general loop then).
 * Colours of four floats: the sprites that show the screen through them (GoW II's fights, up to 14000 vertices a frame
 * made anew) went to the general loop, 0.88 microseconds a vertex on the console where the others take 0.08. *over tells
 * that a colour was over 1.5, which makes the program one in the PS2's scale: to be called again with ps2 (those sprites
 * are: first refused here, they stayed at 8.6 ms a draw) */

/* a float's bits times 1/128 and times 1/255.f, as the FPU rounds them, without a float register; what's too small for a
 * half comes out 0 */
static inline uint32_t bits_128th(uint32_t u)
{
	uint32_t m = u & 0x7FFFFFFFu;
	return m >= 0x7F800000u ? u : m < 0x05000000u ? u & 0x80000000u : u - 0x03800000u;
}
static inline uint32_t bits_255th(uint32_t u)
{
	uint32_t m = u & 0x7FFFFFFFu;
	if (m >= 0x7F800000u)
		return u;
	if (m < 0x05000000u)
		return u & 0x80000000u;
	uint64_t p = (uint64_t)((m & 0x7FFFFFu) | 0x800000u) * 0x808081u; /* 1/255.f: 0x3B808081 */
	uint32_t up = (uint32_t)(p >> 47), sh = 23u + up, e = (m >> 23) - 8u + up, q = (uint32_t)(p >> sh);
	uint32_t rest = (uint32_t)(p & (((uint64_t)1 << sh) - 1u)), mid = 1u << (sh - 1u);
	q += rest > mid || (rest == mid && (q & 1u));
	return (u & 0x80000000u) | ((e << 23) + (q - 0x800000u)); /* (a carry goes into the exponent) */
}

static bool convert_fast(volatile uint32_t *o, uint32_t n, const Attr *pos, const Attr *col, const Attr *uv,
	const Attr *bone, const Attr *nrm, bool ps2, float *amin_out, uint32_t *top_out, bool *over)
{
	*over = false;
	if (!pos->ok || !pos->host || pos->format != 9u || pos->comps < 3u)
		return false;
	const bool colf = col->ok && col->format == 9u;
	if (colf && (!col->host || col->comps != 4u))
		return false;
	if (col->ok && !colf && (!col->host || (col->format != 0u && col->format != 4u) || col->comps < 3u))
		return false;
	if (uv->ok && (!uv->host || (uv->format != 9u && uv->format != 8u) || uv->comps < 2u))
		return false;
	if (bone->ok && (!bone->host || bone->format != 0u || bone->comps < 2u))
		return false;
	if (nrm->ok && (!nrm->host || nrm->format != 5u || nrm->comps < 3u))
		return false;
	const uint16_t *trgb = col->ok && !colf ? colour_table(col->format, ps2, false) : 0;
	const uint16_t *ta = col->ok && !colf ? colour_table(col->format, ps2, true) : 0;
	/* without a fourth component the alpha is 1 before the scale (read_attr) */
	uint32_t a_one = col->ok ? (col->format == 4u ? 255u : 1u) : 0u;
	uint32_t half_one = half_of(ps2 && col->ok ? 1.f / 255.f : 1.f);
	if (col->ok && col->comps < 4u && col->format == 0u)
		half_one = half_of(ps2 ? 1.f / 255.f : 1.f);
	uint32_t amin_b = 255u, top = 0;
	int32_t amin_f = 0x3F800000;
	bool any_alpha = false;
	enum { VW = GXM_MESH_VERTEX_BYTES / 4 };
	uint32_t block[VBLOCK * VW] __attribute__((aligned(16)));
	volatile uint32_t *out = o;
	uint32_t *b = block;
	for (uint32_t v = 0; v < n; ++v, b += VW) {
		if (b == block + VBLOCK * VW) {
			vblock_out(out, block, VBLOCK * VW);
			out += VBLOCK * VW;
			b = block;
		}
		const uint8_t *pp = pos->host + (size_t)v * pos->stride;
		__builtin_prefetch(pp + 512);
		uint32_t w0 = vb_rd32(pp), w1 = vb_rd32(pp + 4), w2 = vb_rd32(pp + 8), w3 = pos->comps >= 4u ? vb_rd32(pp + 12) : 0x3F800000u;
		/* |x| >= 2^61, infinite or NaN: a vertex not yet written must not reach the GPU as NaN */
#define VB_SANE(x) (((x) & 0x7F800000u) >= 0x5E000000u ? 0u : (x))
		b[0] = VB_SANE(w0), b[1] = VB_SANE(w1), b[2] = VB_SANE(w2), b[3] = VB_SANE(w3);
#undef VB_SANE
		if (colf) {
			const uint8_t *cp = col->host + (size_t)v * col->stride;
			uint32_t c0 = vb_rd32(cp), c1 = vb_rd32(cp + 4), c2 = vb_rd32(cp + 8), c3 = vb_rd32(cp + 12);
			if (ps2)
				c0 = bits_128th(c0), c1 = bits_128th(c1), c2 = bits_128th(c2), c3 = bits_255th(c3);
			b[4] = half_bits(c0) | half_bits(c1) << 16;
			b[5] = half_bits(c2) | half_bits(c3) << 16;
#define VB_OVER(x) ((x) - 0x3FC00001u <= 0x7F800000u - 0x3FC00001u) /* over 1.5, not a NaN */
			if (!ps2 && __builtin_expect(VB_OVER(c0) | VB_OVER(c1) | VB_OVER(c2) | VB_OVER(c3), 0)) {
				*over = true;
				return false;
			}
#undef VB_OVER
			int32_t a = float_order(c3);
			if (a < amin_f && (c3 & 0x7FFFFFFFu) <= 0x7F800000u)
				amin_f = a;
		} else if (col->ok) {
			const uint8_t *cp = col->host + (size_t)v * col->stride;
			b[4] = trgb[cp[0]] | (uint32_t)trgb[cp[1]] << 16;
			if (col->comps >= 4u) {
				b[5] = trgb[cp[2]] | (uint32_t)ta[cp[3]] << 16;
				amin_b = cp[3] < amin_b ? cp[3] : amin_b;
				any_alpha = true;
			} else {
				b[5] = trgb[cp[2]] | half_one << 16;
			}
		} else {
			b[4] = b[5] = 0x3C003C00u;
		}
		if (uv->ok) {
			const uint8_t *up = uv->host + (size_t)v * uv->stride;
			if (uv->format == 9u) {
				b[6] = vb_rd32(up), b[7] = vb_rd32(up + 4);
			} else {
				b[6] = f16_bits(vb_rd16(up));
				b[7] = f16_bits(vb_rd16(up + 2));
			}
		} else {
			b[6] = b[7] = 0u;
		}
		if (bone->ok) {
			const uint8_t *bp = bone->host + (size_t)v * bone->stride;
			uint32_t b0 = bp[0] & 15u, b1 = bp[1] & 15u;
			b[8] = b0 | b1 << 8;
			top = b0 > top ? b0 : top;
			top = b1 > top ? b1 : top;
		} else {
			b[8] = 0u;
		}
		if (nrm->ok) {
			/* s8n as it is (snorm8_of of its float is the same byte, -128 aside) */
			const uint8_t *np = nrm->host + (size_t)v * nrm->stride;
			uint32_t x = np[0] == 0x80u ? 0x81u : np[0], y = np[1] == 0x80u ? 0x81u : np[1];
			uint32_t z = np[2] == 0x80u ? 0x81u : np[2];
			b[9] = x | y << 8 | z << 16;
		} else {
			b[9] = 0x7Fu << 16; /* (0, 0, 1) */
		}
	}
	vblock_out(out, block, (uint32_t)(b - block));
	float amin = 1.f;
	if (colf) {
		uint32_t u = amin_f < 0 ? (uint32_t)-amin_f | 0x80000000u : (uint32_t)amin_f;
		memcpy(&amin, &u, 4);
	} else if (any_alpha) {
		float a = col->format == 4u ? (float)amin_b * (1.f / 255.f) : (float)amin_b;
		if (ps2)
			a *= 1.f / 255.f;
		amin = a < 1.f ? a : 1.f;
	} else if (col->ok && a_one) {
		float a = ps2 ? 1.f / 255.f : 1.f;
		amin = a < 1.f ? a : 1.f;
	}
	*amin_out = amin;
	*top_out = top;
	return true;
}

static bool gpu_mesh(DrawCtx *d, uint32_t vp, uint32_t primitive, uint32_t index_type, uint32_t indices,
	uint32_t count, const float *mp, const float *ucol)
{
	GxmSoftState *s = d->s;
	uint32_t prim = primitive >> 26;
	if (count < 3u || !(prim == 0u || prim == 3u || (prim == 4u && count <= 65535u)))
		return false;
	Attr pos, col, uv, bone, nrm;
	attr_desc(s, vp, d->vp.pos_reg, &pos);
	if (!pos.ok)
		return false;
	attr_desc(s, vp, d->vp.color_reg, &col);
	attr_desc(s, vp, d->vp.uv_reg, &uv);
	bool skinned = d->vp.bones >= 0 && s->vertex_uniforms;
	attr_desc(s, vp, skinned ? d->vp.bone_idx_reg : -1, &bone);
	attr_desc(s, vp, d->vp.normal_reg, &nrm);
	if (nrm.ok) {
		static uint32_t seen[24];
		uint32_t g = RD32(vp);
		int k = 0;
		while (k < 24 && seen[k] && seen[k] != g)
			++k;
		if (k < 24 && !seen[k]) {
			seen[k] = g;
			float nv[4] = {0, 0, 0, 0};
			fetch(nrm.base + nrm.offset, nrm.format, nrm.comps, nv);
			{
				Attr ca;
				attr_desc(s, vp, d->vp.color_reg, &ca);
				float cv[4] = {0, 0, 0, 0}, mn[4] = {9, 9, 9, 9}, mx[4] = {-9, -9, -9, -9};
				for (uint32_t i = 0; ca.ok && i < 3u; ++i) {
					fetch(ca.base + ca.offset + i * ca.stride, ca.format, ca.comps, cv);
					for (int j = 0; j < 4; ++j) {
						mn[j] = fminf(mn[j], cv[j]);
						mx[j] = fmaxf(mx[j], cv[j]);
					}
				}
				xsdk_log_write("vita: GXM: colour of %08X: ok %d format %u x%u, range r %.2f-%.2f g %.2f-%.2f b %.2f-%.2f a %.2f-%.2f",
					(unsigned)g, ca.ok, (unsigned)ca.format, (unsigned)ca.comps, mn[0], mx[0], mn[1], mx[1], mn[2], mx[2], mn[3], mx[3]);
				if (s->vertex_uniforms && d->vp.light_dir >= 0) {
					uint32_t U = s->vertex_uniforms;
					float L[16];
					for (int j = 0; j < 16; ++j)
						L[j] = f32_of(RD32(U + (uint32_t)(d->vp.light_dir + j) * 4u));
					xsdk_log_write("vita: GXM: lights of %08X: L0 %.2f %.2f %.2f L1 %.2f %.2f %.2f C0 %.2f %.2f %.2f C1 %.2f %.2f %.2f",
						(unsigned)g, L[0], L[1], L[2], L[4], L[5], L[6], L[8], L[9], L[10], L[12], L[13], L[14]);
				}
			}
			xsdk_log_write("vita: GXM: normal of %08X: format %u x%u, first %.3f %.3f %.3f %.3f (bytes %02X %02X %02X %02X)",
				(unsigned)g, (unsigned)nrm.format, (unsigned)nrm.comps, nv[0], nv[1], nv[2], nv[3],
				RD8(nrm.base + nrm.offset), RD8(nrm.base + nrm.offset + 1), RD8(nrm.base + nrm.offset + 2),
				RD8(nrm.base + nrm.offset + 3));
		}
	}
	uint32_t frame = gxm_gpu_frame();
	bool u32 = index_type == 0x01000000u;
#define IDX(i) (u32 ? RD32(indices + (i) * 4u) : RD16(indices + (i) * 2u))
	/* the indices, as 32-bit words, and the largest */
	uint32_t ikey[4] = {indices, count, index_type, 0x49445821u};
	GxmGpuBuf *ib = gxm_gpu_buffer_find(ikey);
	/* a buffer found unchanged 8 times in a row (a model's) is checked every 8th frame: reading every buffer each
	 * frame cost the console more than drawing them; those the game rewrites (particles, UI) stay checked each frame */
	/* checked again within a frame unless it has stayed the same a while: the game rewrites some buffers between two
	 * draws of one frame (text, the HUD, particles), and those drew the first contents twice (flickering) */
	/* one in the vertex ring is good for the frame it was made in only */
	bool ring_stale = ib && ib->ring && ib->checked != frame;
	const uint8_t *ihp = u32 || (indices & 3u) || count * 2u > 16384u ? 0
		: (const uint8_t *)gow_guest_host_ptr(indices, count * 2u);
	if (ring_stale && ihp && ib->stable < 4u) {
		/* rewritten each frame, a strip of the fight's (~1000 a frame): no hash first, it would be made anew either
		 * way. Into the ring at once, the hash taken in the same pass; found the same 4 frames in a row, it goes the
		 * way below again (and into the pool) */
		TSTART(2);
		uint32_t old_hash = ib->hash, old_stable = ib->stable;
		ib = gxm_gpu_buffer_alloc_frame(ikey, count * 4u, 0);
		if (!ib)
			return false;
		uint32_t h = 2166136261u;
		ib->user = idx16_convert(ihp, indices, count, ib->data, &h);
		ib->idx16 = true;
		ib->hash = h;
		ib->stable = h == old_hash ? old_stable + 1u : 0u;
		ib->dynamic = true;
		gxm_gpu_buffer_written(ib);
		TEND(2);
	} else if (!ib || ring_stale || buf_due(ib, frame)) {
		TSTART(1);
		uint32_t h = guest_hash(indices, count * (u32 ? 4u : 2u), 2166136261u);
		struct { uint32_t a, n; } ia = {indices, count * (u32 ? 4u : 2u)};
		bool missed = ib && !ib->ring && ib->hash == h && full_check_changed(ib, frame, idx_hash_all, &ia);
		TEND(1);
		if (ib && !ring_stale && ib->hash == h && !missed) {
			ib->checked = frame;
			ib->stable++;
		} else {
			TSTART(2);
			/* rewritten by the game since it was made (GoW's triangle strips are built anew each frame, ~1000 a
			 * frame in fights): into the vertex ring, not a pool page of its own each frame; unchanged since (one
			 * that changed once, as a level streams in): kept in the pool again */
			bool rewritten = ib && ib->hash != h;
			ib = rewritten ? gxm_gpu_buffer_alloc_frame(ikey, count * 4u, h) : gxm_gpu_buffer_alloc(ikey, count * 4u, h);
			if (!ib)
				return false;
			uint32_t mx = 0;
			const uint8_t *hp = (const uint8_t *)gow_guest_host_ptr(indices, count * (u32 ? 4u : 2u));
			if (hp && !u32 && !(indices & 1u)) {
				/* (16-bit, the usual: straight from host memory, no per-index type test) */
				mx = idx16_convert(hp, indices, count, ib->data, 0);
				ib->idx16 = true;
			} else
				for (uint32_t i = 0; i < count; ++i) {
					uint32_t v = IDX(i);
					ib->data[i] = v;
					mx = v > mx ? v : mx;
				}
			ib->user = mx;
			gxm_gpu_buffer_written(ib);
			TEND(2);
		}
	}
#undef IDX
	uint32_t need = ib->user + 1u;
	if (need > (1u << 20))
		return false;
	/* the vertices: the streams (and the program, whose attributes read them) */
	uint32_t vkey[4] = {s->streams[0], s->streams[1] * 3u ^ s->streams[2] * 7u ^ s->streams[3] * 11u, vp,
		0x56545821u};
	GxmGpuBuf *vb = gxm_gpu_buffer_find(vkey);
	uint32_t have = vb ? vb->user : 0u, n = need > have ? need : have;
	uint32_t h = 0;
	bool rebuild = !vb || have < need;
	/* every buffer checked each frame: skipping the checks of those found unchanged a while left text and objects
	 * stale (flickering) when the game rewrote them */
	if (!rebuild && buf_due(vb, frame)) {
		TSTART(3);
		h = 2166136261u;
		const Attr *as[4] = {&pos, &col, &uv, &bone};
		uint32_t bases[4] = {0, 0, 0, 0};
		for (int k = 0; k < 4; ++k) {
			bool dup = false;
			for (int j = 0; j < k; ++j)
				dup |= as[j]->ok && bases[j] == as[k]->base;
			bases[k] = as[k]->ok ? as[k]->base : 0;
			if (as[k]->ok && !dup)
				h = guest_hash(as[k]->base, as[k]->stride * n, h);
		}
		struct VtxHashArg va = {{&pos, &col, &uv, &bone, &nrm}, n};
		if (h == vb->hash && !full_check_changed(vb, frame, vtx_hash_all, &va)) {
			vb->checked = frame;
			vb->stable++;
		} else {
			rebuild = true;
		}
		TEND(3);
	}
	if (rebuild) {
		TSTART(4);
		if (!h) {
			h = 2166136261u;
			const Attr *as[4] = {&pos, &col, &uv, &bone};
			uint32_t bases[4] = {0, 0, 0, 0};
			for (int k = 0; k < 4; ++k) {
				bool dup = false;
				for (int j = 0; j < k; ++j)
					dup |= as[j]->ok && bases[j] == as[k]->base;
				bases[k] = as[k]->ok ? as[k]->base : 0;
				if (as[k]->ok && !dup)
					h = guest_hash(as[k]->base, as[k]->stride * n, h);
			}
		}
		vb = gxm_gpu_buffer_alloc(vkey, n * GXM_MESH_VERTEX_BYTES, h);
		if (!vb)
			return false;
		volatile uint32_t *o = vb->data;
		uint32_t top_bone = 0;
		attr_host(&pos, n);
		attr_host(&col, n);
		attr_host(&uv, n);
		attr_host(&bone, n);
		attr_host(&nrm, n);
		bool ps2 = ps2col_known(vp);
		float amin = 1.f;
		/* (floats: told by the conversion itself; u8n is never over 1) */
		bool over = false, fast = false;
		const bool one_pass = col.ok && col.host && col.format == 9u && !ps2;
		if (one_pass)
			fast = convert_fast(o, n, &pos, &col, &uv, &bone, &nrm, false, &amin, &top_bone, &over);
		for (uint32_t v = 0; v < n && col.ok && !ps2 && !fast && col.format != 4u; ++v) {
			float c[4] = {0, 0, 0, 0};
			read_attr(&col, v, c);
			if (c[0] > 1.5f || c[1] > 1.5f || c[2] > 1.5f || (col.comps >= 4 && c[3] > 1.5f)) {
				ps2col_mark(vp);
				ps2 = true;
			}
		}
		if (!one_pass || (ps2 && !fast))
			fast = convert_fast(o, n, &pos, &col, &uv, &bone, &nrm, ps2, &amin, &top_bone, &over);
		for (uint32_t v = 0; v < n && !fast; ++v, o += GXM_MESH_VERTEX_BYTES / 4u) {
			float p[4] = {0, 0, 0, 1}, c[4] = {1, 1, 1, 1}, t[4] = {0, 0, 0, 0}, bi[4] = {0, 0, 0, 0};
			read_attr(&pos, v, p);
			if (pos.comps < 4)
				p[3] = 1.f;
			for (int k = 0; k < 4; ++k)
				if (!(fabsf(p[k]) < 1e18f))
					p[k] = 0.f; /* a vertex not yet written (or broken) must not reach the GPU as NaN */
			if (col.ok) {
				read_attr(&col, v, c);
				if (col.comps < 4)
					c[3] = 1.f;
			}
			if (uv.ok)
				read_attr(&uv, v, t);
			float w = 1.f;
			if (bone.ok) {
				read_attr(&bone, v, bi);
				w = p[3];
			}
			/* colours in the PS2's scale (0x80 is 1.0), as vertex_compute takes them */
			if (ps2) {
				for (int k = 0; k < 3; ++k)
					c[k] *= 1.f / 128.f;
				c[3] *= 1.f / 255.f; /* rgb / 128, alpha / 255, as most of the game's programs read input.color */
			}
			/* 40 bytes (gxm_gpu.h): w the first bone's weight when skinned (it is p[3] then), colour as halves, bones and
			 * normal as bytes */
			o[0] = fbits(p[0]), o[1] = fbits(p[1]), o[2] = fbits(p[2]), o[3] = fbits(bone.ok ? w : p[3]);
			o[4] = half_of(c[0]) | half_of(c[1]) << 16;
			o[5] = half_of(c[2]) | half_of(c[3]) << 16;
			amin = c[3] < amin ? c[3] : amin;
			o[6] = fbits(t[0]), o[7] = fbits(t[1]);
			uint32_t b0 = (uint32_t)bi[0] & 15u, b1 = (uint32_t)bi[1] & 15u;
			o[8] = b0 | b1 << 8;
			top_bone = b0 > top_bone ? b0 : top_bone;
			top_bone = b1 > top_bone ? b1 : top_bone;
			float nv[4] = {0, 0, 1, 0};
			if (nrm.ok)
				read_attr(&nrm, v, nv);
			o[9] = snorm8_of(nv[0]) | snorm8_of(nv[1]) << 8 | snorm8_of(nv[2]) << 16;
		}
		vb->user = n;
		vb->bones = top_bone + 1u;
		{
			uint32_t g = RD32(vp);
			int k = 0;
			while (k < 15 && g_rb[k].vp && g_rb[k].vp != g)
				++k;
			g_rb[k].vp = g;
			g_rb[k].verts += n;
			g_rb[k].rebuilds++;
			g_rb_verts += n;
		}
		vb->alpha_min = amin;
		gxm_gpu_buffer_written(vb);
		TEND(4);
	}
	GxmGpuMesh m;
	memset(&m, 0, sizeof m);
	TSTART(7);
	gpu_state(d, &m.st);
	uint32_t base_fmt = s->textures[0][1] & 0xFF000000u;
	bool smooth_alpha = d->fp.textured && (base_fmt == 0x86000000u || base_fmt == 0x87000000u); /* UBC2, UBC3 */
	if (d->blend && !m.st.blend && (vb->alpha_min < 0.95f || smooth_alpha) && !(gxm_gpu_debug & 0x2000u)) {
		/* gpu_state draws a model's depth-writing ONE, 1 - SA pass opaque: the bodies' textures (UBC1) carry no
		 * cover in their alpha. One whose texture has a real alpha (UBC2/UBC3: the glow around the Blades of Chaos)
		 * or whose vertices fade is a blended effect, weighed by its alpha as GoW's shader does: drawn opaque, it was
		 * a white blotch on Kratos's hands */
		m.st.blend = true;
		m.st.premultiply = true;
	}
	bool fire;
	{
		/* the Blades of Chaos' fire: layers of a cloud texture with a real alpha (UBC3) on the blades' meshes, blended
		 * and added over each other; at full strength they piled up into a white blotch on Kratos's hands. A third */
		uint32_t cd = (d->blend_info >> 20) & 15u, cs = (d->blend_info >> 16) & 15u;
		fire = smooth_alpha && d->vp.model && d->blend && cs == 1u && (cd == 1u || cd == 5u) && !(gxm_gpu_debug & 0x2000u);
	}
	m.prim = prim;
	m.cull = s->cull;
	if (!m.cull && d->vp.model && (gxm_gpu_debug & 0x10000000u)) /* diagnostics: models culled */
		m.cull = 2u;
	m.vertices = vb;
	m.indices = ib;
	m.index_count = count;
	m.matrix = mp != 0;
	if (mp)
		memcpy(m.rows, mp, sizeof m.rows);
	m.skinned = skinned;
	m.flat = pos.comps < 3 && !mp && !skinned;
	m.premultiply = !(gxm_gpu_debug & 64u) && d->fp.nparams == 0 && d->blend && ((d->blend_info >> 16) & 15u) == 1u;
	memcpy(m.ucol, ucol, sizeof m.ucol);
	if (fire && (gxm_gpu_debug & 0x10000u)) /* diagnostics: the fire at a third */
		for (int k = 0; k < 3; ++k)
			m.ucol[k] *= 0.3f;
	m.uvx[0] = 1.f, m.uvx[4] = 1.f;
	if (skinned && d->vp.uv_xform >= 0) {
		uint32_t U = s->vertex_uniforms + (uint32_t)d->vp.uv_xform * 4u;
		for (int k = 0; k < 6; ++k)
			m.uvx[k] = f32_of(RD32(U + (uint32_t)k * 4u));
	}
	m.vcolor_x2 = d->vp.vcolor_x2 && !ps2col_known(vp) && !(gxm_gpu_debug & 0x20000u);
	if (!(gxm_gpu_debug & 0x40000u) && nrm.ok && d->vp.light_dir >= 0 && d->vp.light_color >= 0 && d->vp.ambient >= 0 && s->vertex_uniforms) {
		/* GoW's lit programs: two lights (direction, colour), the ambient, the material, the emissive, the alpha's
		 * factor (specular.w) and offset (emissive.w); see shaders/gxm_mesh.vert */
		m.lit = true;
		uint32_t U = s->vertex_uniforms;
#define UNI(w) f32_of(RD32(U + (uint32_t)(w) * 4u))
		int nl = d->vp.light_count >= 2 ? 2 : 1;
		for (int l = 0; l < 2; ++l)
			for (int j = 0; j < 3; ++j) {
				m.light[l * 4 + j] = l < nl ? UNI(d->vp.light_dir + l * 4 + j) : 0.f;
				m.light[8 + l * 4 + j] = l < nl ? UNI(d->vp.light_color + l * 4 + j) : 0.f;
			}
		for (int j = 0; j < 4; ++j) {
			m.light[16 + j] = UNI(d->vp.ambient + j);
			m.light[20 + j] = d->vp.material >= 0 ? UNI(d->vp.material + j) : 1.f;
			m.light[24 + j] = d->vp.emissive >= 0 ? UNI(d->vp.emissive + j) : 0.f;
		}
		m.light[28] = d->vp.specular >= 0 ? UNI(d->vp.specular + 3) : 1.f;
		m.light[29] = d->vp.emissive >= 0 ? UNI(d->vp.emissive + 3) : 0.f;
		/* without input.vertexcolor, GoW's lit programs compute rgb min(2, M (diffuse + A / 2)): the vertex colour's
		 * place taken by a half (the Android port's translations) */
		m.light[31] = d->vp.vcolor_x2 && !(col.ok && col.format == 8u) ? 1.f : 0.5f; /* f16 colours are at 1.0, not the PS2 scale */
		m.light[30] = d->vp.vcolor_x2 ? 1.f : 0.f; /* the alpha is the specular (gxm_mesh.vert) */
		if (gxm_gpu_debug & 0x80000u) { /* diagnostics: flat light (the ambient alone, white), no specular */
			for (int k = 8; k < 16; ++k)
				m.light[k] = 0.f;
			for (int k = 16; k < 19; ++k)
				m.light[k] = 1.f;
			m.light[30] = 0.f;
		}
		/* the specular in the alpha (programs with input.vertexcolor): its sharpness g_specular.x, the lights' w */
		m.light[3] = d->vp.specular >= 0 ? UNI(d->vp.specular) : 0.f;
		m.light[11] = UNI(d->vp.light_color + 3);
		m.light[15] = nl >= 2 ? UNI(d->vp.light_color + 7) : 0.f;
		if (g_debug_value == 0xFFFFFFFEu)
			m.light[3] = -1000.f; /* diagnostics (FFFFFFFE): the normals as colours (gxm_mesh.vert) */
#undef UNI
		for (int k = 0; k < 32; ++k)
			if (!(fabsf(m.light[k]) < 1e9f))
				m.light[k] = 0.f;
		/* without input.vertexcolor the alpha is min(1, g_specular.w + g_emissive.w): at 0, blended ONE, 1 - SA and
		 * weighed by it, the draw adds nothing, yet its depth cut holes in what it covers (the menu's glow hulls around
		 * Kratos's head: patches of the fire behind showed on his face) */
		if (!d->vp.vcolor_x2 && m.st.premultiply && m.st.blend && m.st.fkind == 0 &&
			m.light[28] + m.light[29] <= 1.f / 255.f && !(gxm_gpu_debug & 0x40000000u))
			return true;
		{
			static int said;
			if (said++ < 6)
				xsdk_log_write("vita: GXM: lit %08X: L0 %.2f %.2f %.2f C0 %.2f %.2f %.2f L1 %.2f %.2f %.2f C1 %.2f %.2f %.2f "
					"A %.2f %.2f %.2f M %.2f %.2f %.2f E %.2f %.2f %.2f k %.2f e %.2f", (unsigned)RD32(vp), m.light[0],
					m.light[1], m.light[2], m.light[8], m.light[9], m.light[10], m.light[4], m.light[5], m.light[6],
					m.light[12], m.light[13], m.light[14], m.light[16], m.light[17], m.light[18], m.light[20], m.light[21],
					m.light[22], m.light[24], m.light[25], m.light[26], m.light[28], m.light[29]);
		}
	}
	if (m.vcolor_x2 && !m.lit) {
		/* the unlit vertex colour's terms (vcolor_terms), in the lit programs' slots: M, E, A, e and K */
		float t[9];
		vcolor_terms(&d->vp, s->vertex_uniforms, t);
		for (int j = 0; j < 3; ++j) {
			m.light[20 + j] = t[j];
			m.light[24 + j] = t[3 + j];
		}
		m.light[28] = t[6], m.light[29] = t[7], m.light[30] = t[8];
		for (int k = 0; k < 4; ++k)
			m.ucol[k] = 1.f;
	}
	m.vp[0] = s->viewport_set ? s->vp_xs : (float)s->target_width * 0.5f;
	m.vp[1] = (s->viewport_set ? s->vp_xo : (float)s->target_width * 0.5f) + g_safe_dx;
	m.vp[2] = s->viewport_set ? s->vp_ys : -(float)s->target_height * 0.5f;
	m.vp[3] = (s->viewport_set ? s->vp_yo : (float)s->target_height * 0.5f) + g_safe_dy;
	bool vz = s->viewport_set && s->vp_zs != 0.f;
	m.vp[4] = vz ? s->vp_zs : 1.f;
	m.vp[5] = vz ? s->vp_zo : 0.f;
	if (d->fp.yuv[0] && d->fp.yuv[1] && d->fp.yuv[2] && (s->textures[0][2] & 0xFFFFu) == 720u &&
		s->textures[0][2] >> 16 == 480u && s->target_width == 720u && s->target_height == 408u) {
		/* the games' movies fill the screen: their 720x480 frames have a black frame of their own (the picture is 704x448
		 * from 8,16) and the games show them 612x408 in the middle of 720x408. Enlarged about the middle, both ways
		 * alike, until 700 of the picture's columns span the target; about a ninth of its height goes off the edges */
		float zoom = 720.f / (612.f * 700.f / 720.f), zoom_y = zoom;
		uint32_t id;
		extern int gow_movie_hd_slot(uint32_t *id);
		if (gow_movie_hd_slot(&id) >= 0)
			zoom = 720.f / 612.f, zoom_y = 1.f; /* a 1280x720 conversion (movie.c): already just that part */
		m.vp[0] *= zoom;
		m.vp[1] = (m.vp[1] - 360.f) * zoom + 360.f;
		m.vp[2] *= zoom_y;
		m.vp[3] = (m.vp[3] - 204.f) * zoom_y + 204.f;
	}
	if (skinned) {
		/* the bones the vertices use, and no more: each skinned draw read and sent all 16 matrices */
		/* read for every draw: small ones (the pause screen's icons and orbs, 96 indices or fewer) went with matrices
		 * left from no draw at all, and garbage there lost X360 Mobile's GPU (the game closed on Start) */
		uint32_t nb = vb->bones ? vb->bones : 16u, B = s->vertex_uniforms + (uint32_t)d->vp.bones * 4u;
		if (nb > 16u) {
			static unsigned said;
			if (said++ < 20u)
				xsdk_log_write("vita: GXM: a model with %u bones on the emulated path, which takes 16 (vp %08X, %u indices)",
					(unsigned)nb, (unsigned)RD32(vp), (unsigned)count);
			nb = 16u;
		}
		for (uint32_t b = 0; b < nb; ++b)
			for (uint32_t k = 0; k < 16u; ++k)
				d->bonef[b][k] = f32_of(RD32(B + (b * 16u + k) * 4u));
		{
			/* diagnostics: the bones read again at once; a difference means another thread writes them as we draw */
			static unsigned draws, changed, said;
			unsigned diff = 0;
			for (uint32_t b = 0; b < nb; ++b)
				for (uint32_t k = 0; k < 16u; ++k)
					diff += d->bonef[b][k] != f32_of(RD32(B + (b * 16u + k) * 4u));
			++draws;
			changed += diff != 0;
			if (draws % 2000u == 0u && said++ < 20u)
				xsdk_log_write("vita: GXM: bones read twice: %u of %u skinned draws changed between the reads (uniforms %08X)",
					changed, draws, (unsigned)s->vertex_uniforms);
		}
		m.bones = &d->bonef[0][0];
		m.bone_count = nb;
	}
	{
		/* everything the GPU transforms with must be finite: a NaN or a huge value in a vertex hangs some GPUs */
		bool ok = true;
		for (int k = 0; k < 16 && ok; ++k)
			ok = fabsf(m.rows[k]) < 1e18f;
		for (int k = 0; k < 6 && ok; ++k)
			ok = fabsf(m.uvx[k]) < 1e9f && fabsf(m.vp[k]) < 1e9f;
		for (int k = 0; k < 12 && ok; ++k)
			ok = fabsf(m.light[k]) < 1e9f;
		for (uint32_t k = 0; m.bones && k < m.bone_count * 16u && ok; ++k)
			ok = fabsf(m.bones[k]) < 1e18f;
		if (!ok) {
			static unsigned said;
			if (said++ < 8u)
				xsdk_log_write("vita: GXM: a draw with non-finite transforms left out (vertex program %08X)",
					(unsigned)RD32(vp));
			return true;
		}
	}
	gxm_gpu_draw_mesh(&m);
	TEND(7);
	return true;
}
#endif

#ifdef GOW_GPU
/* ---- the game's own shaders (gxm_gpu.h's GxmGpuNative): its programs as the Android port translated them, compiled
 * for Xenos (shaders_x360.pack beside the XEX). A draw both of whose programs the pack has is drawn by them, with the
 * game's own vertex streams (copied, each 32-bit word's bytes swapped to the console's order: the fetches read every
 * format as the GPU reads them, the components as GXM does), its default uniform buffers and its textures; any other
 * keeps the emulated path below. gpu_debug FFFFFFFD leaves them all to the emulated path. ---- */
static int g_native_state; /* 0 not tried, 1 the pack is there, -1 none */
static uint32_t g_native_drawn, g_native_fail[100]; /* draws through the game's shaders; those left out, by reason */
#define NATIVE_FAIL(k) do { g_native_fail[k]++; return false; } while (0)

static uint64_t gxp_hash(uint32_t gxp)
{
	static struct {
		uint32_t gxp;
		uint64_t h;
	} cache[512];
	uint32_t i = (gxp >> 4) & 511u;
	for (uint32_t k = 0; k < 512u; ++k, i = (i + 1u) & 511u) {
		if (cache[i].gxp == gxp)
			return cache[i].h;
		if (!cache[i].gxp)
			break;
	}
	if (!gxp || RD32(gxp) != 0x00505847u)
		return 0;
	uint64_t h = 0xCBF29CE484222325ull;
	for (uint32_t k = 0, size = RD32(gxp + 8); k < size && k < (1u << 20); ++k)
		h = (h ^ RD8(gxp + k)) * 0x100000001B3ull;
	if (!cache[i].gxp) {
		cache[i].gxp = gxp;
		cache[i].h = h;
	}
	return h;
}

/* a GXM attribute format (attr_of's) and component count as an xsdk vertex format; ~0 none */
static uint32_t native_format(uint32_t format, uint32_t comps)
{
	switch (format) {
	case 9: return comps == 1u ? XSDK_VERTEX_FLOAT1 : comps == 2u ? XSDK_VERTEX_FLOAT2 : comps == 3u ? XSDK_VERTEX_FLOAT3 : XSDK_VERTEX_FLOAT4;
	case 8: return comps <= 2u ? XSDK_VERTEX_HALF2 : XSDK_VERTEX_HALF4;
	case 4: return XSDK_VERTEX_UBYTE4N;
	case 5: return XSDK_VERTEX_BYTE4N;
	case 0: return XSDK_VERTEX_UBYTE4;
	case 1: return XSDK_VERTEX_BYTE4;
	case 6: return comps <= 2u ? XSDK_VERTEX_USHORT2N : XSDK_VERTEX_USHORT4N;
	case 7: return comps <= 2u ? XSDK_VERTEX_SHORT2N : XSDK_VERTEX_SHORT4N;
	case 2: return comps <= 2u ? XSDK_VERTEX_USHORT2 : XSDK_VERTEX_USHORT4;
	case 3: return comps <= 2u ? XSDK_VERTEX_SHORT2 : XSDK_VERTEX_SHORT4;
	default: return ~0u;
	}
}

/* a default uniform buffer's first regs * 4 words, as floats */
static void native_uniforms(uint32_t U, uint32_t regs, float *out)
{
	uint32_t words = regs * 4u;
	if (!U || !gow_guest_range_valid(U, 4u)) {
		memset(out, 0, words * 4u);
		return;
	}
	/* the whole run checked once and read straight from host memory (a check and a read a word, over 128 registers a
	 * draw, took the console 8 ms a frame); only a run that leaves its slice or the valid range goes word by word */
	if ((U >> 24) == ((U + words * 4u - 1u) >> 24) && gow_guest_range_valid(U, words * 4u)) {
		const uint8_t *p = G(U);
		for (uint32_t i = 0; i < words; ++i) {
			uint32_t w;
			memcpy(&w, p + 4u * i, 4);
			w = GOW_LE32(w);
			memcpy(&out[i], &w, 4);
		}
		return;
	}
	for (uint32_t i = 0; i < words; ++i)
		out[i] = gow_guest_range_valid(U + i * 4u, 4u) ? f32_of(RD32(U + i * 4u)) : 0.f;
}

/* the same words for the GPU to load (gxm_gpu_uniform_space): into GPU memory, zeros before and after the block to
 * the whole groups of 4 registers it takes; two words a store, as the direct vertex copy */
static void native_uniforms_gpu(uint32_t U, uint32_t regs, volatile uint32_t *dst, uint32_t skip, uint32_t total)
{
	uint32_t words = regs * 4u;
	for (uint32_t i = 0; i < skip; ++i)
		dst[i] = 0;
	for (uint32_t i = skip + words; i < total; ++i)
		dst[i] = 0;
	volatile uint32_t *o = dst + skip;
	if (!U || !gow_guest_range_valid(U, 4u)) {
		for (uint32_t i = 0; i < words; ++i)
			o[i] = 0;
		return;
	}
	if ((U >> 24) == ((U + words * 4u - 1u) >> 24) && gow_guest_range_valid(U, words * 4u)) {
		const uint8_t *p = G(U);
		uint32_t i = 0;
#if defined(__ALTIVEC__) && (defined(__PPC__) || defined(__powerpc__))
		/* 128-bit stores, the words' bytes swapped in the same permute that aligns them (~1900 blocks a frame in
		 * fights, ~2 MB: 4-4.7 ms of the console's Render thread with 64-bit stores). The first 300 read back */
		static uint32_t vchecks;
		static bool vbad;
		if (!vbad && !((uintptr_t)o & 15u) && words >= 4u) {
			typedef __vector unsigned char V8;
			const V8 sw = {3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12};
			const V8 al = vec_perm(vec_lvsl(0, p), vec_lvsl(0, p), sw);
			__vector unsigned char *ov = (__vector unsigned char *)(uintptr_t)o;
			for (; i + 4u <= words; i += 4u) {
				const uint8_t *q = p + 4u * i;
				__builtin_prefetch(q + 128);
				ov[i / 4u] = vec_perm(vec_ld(0, q), vec_ld(15, q), al);
			}
			if (vchecks < 300u) {
				uint32_t bad = 0;
				for (uint32_t k = 0; k < i; ++k) {
					uint32_t w;
					memcpy(&w, p + 4u * k, 4);
					bad += o[k] != GOW_LE32(w);
				}
				if (bad) {
					vbad = true;
					i = 0;
					xsdk_log_write("gow: uniform copy check: %u words differ: 64-bit stores from now on", (unsigned)bad);
				} else if (++vchecks == 300u)
					xsdk_log_write("gow: uniform copy check: 300 VMX copies alike: no more checks");
			}
		}
#endif
		if (!((uintptr_t)o & 7u)) {
			volatile uint64_t *o8 = (volatile uint64_t *)(uintptr_t)o;
			for (; i + 2u <= words; i += 2u) {
				uint32_t x0, x1;
				memcpy(&x0, p + 4u * i, 4);
				memcpy(&x1, p + 4u * i + 4u, 4);
#if defined(__BIG_ENDIAN__)
				o8[i / 2u] = (uint64_t)GOW_LE32(x0) << 32 | GOW_LE32(x1);
#else
				o8[i / 2u] = (uint64_t)GOW_LE32(x1) << 32 | GOW_LE32(x0);
#endif
			}
		}
		for (; i < words; ++i) {
			uint32_t w;
			memcpy(&w, p + 4u * i, 4);
			o[i] = GOW_LE32(w);
		}
		return;
	}
	for (uint32_t i = 0; i < words; ++i)
		o[i] = gow_guest_range_valid(U + i * 4u, 4u) ? RD32(U + i * 4u) : 0u;
}

/* a native draw's vertex streams hashed: sampled for a large buffer, or every word (full) */
struct NativeVtxArg {
	const uint32_t *base, *stride;
	uint32_t nstreams, n;
};
static uint32_t native_vhash(const struct NativeVtxArg *a, bool full)
{
	uint32_t h = 2166136261u;
	g_hash_all = full;
	for (uint32_t gs = 0; gs < a->nstreams && gs < 4u; ++gs)
		if (a->stride[gs])
			h = guest_hash(a->base[gs], a->stride[gs] * a->n, h);
	g_hash_all = false;
	return h;
}
static uint32_t native_vhash_all(const void *arg) { return native_vhash(arg, true); }

/* ---- what a vertex program object means to the native path, worked out once: the objects are interned and never
 * freed or written again (hle_gxm.c, program_object). Read and hashed anew from the game's memory at every draw, it was
 * a good part of a draw's cost on the console ---- */
typedef struct {
	uint8_t stream, src_bytes, slot, slot_bytes, format, comps;
	uint16_t offset;
} NativeAttr;
typedef struct {
	uint32_t vp;
	int fail;                 /* NATIVE_FAIL's number when the path doesn't take it */
	const GxmGpuShader *vs;
	uint32_t na, nstreams, out_stride, direct_stream;
	bool direct;
	uint32_t lay, key;        /* the converted buffer's layout; the shader's copy for it (gxm_gpu.c's native_vs) */
	uint32_t strides[4];
	uint32_t reach[4];        /* a vertex's last byte the attributes read in each stream; 0: a stream not read */
	/* the uniform block's registers the program reads: uregs, or up to the matrices of the bones the vertices use when
	 * they end the block (bone_word, their first word; bone_at, the bone numbers' attribute: 1 + its index in at; 0 no
	 * such). The shaders' blocks are all declared 128 registers long: of those, God of War's programs reach 70 to 79,
	 * and two models in three have a single bone (10 to 12) */
	uint32_t uregs, bone_word, bone_at;
	uint32_t color_at;        /* the vertex colour's attribute: 1 + its index in at; 0 none */
	bool plain;               /* the alpha it gives is the vertex colour's: no alpha test, light or uniform in it */
	NativeAttr at[16];
	GxmGpuAttr attrs[16];
} __attribute__((aligned(128))) NativeLayout;

uint32_t gow_uniform_reach(uint32_t gxp); /* hle_gxm.c: the bytes of its uniform buffer a program's parameters reach */

static void native_layout_make(NativeLayout *L, uint32_t vp)
{
	memset(L, 0, sizeof *L);
	L->vs = gxm_gpu_shader(gxp_hash(RD32(vp)));
	if (!L->vs) {
		L->fail = 3;
		return;
	}
	/* the attributes: GXM's register index / 4 is the translation's input location, and xost gives location 0
	 * POSITION, 1 COLOR, then TEXCOORD 0, 1, ... (xenos-toolchain/docs/xsc.md, "Interface conventions"). The game packs
	 * its vertices to the byte (a colour of four halves at byte 3 of a 19-byte vertex): each attribute is copied into
	 * a slot of its own on a 4-byte boundary of one stream, its words then in the console's order */
	uint32_t na = RD32(vp + 4), nstreams = RD32(vp + 8), out_stride = 0;
	if (na > 16u) {
		L->fail = 4;
		return;
	}
	for (uint32_t i = 0; i < na; ++i) {
		uint32_t a = vp + 16u + i * 8u;
		uint32_t stream = RD16(a), offset = RD16(a + 2), format = RD8(a + 4), comps = RD8(a + 5), reg = RD16(a + 6);
		uint32_t xf = native_format(format, comps);
		if (stream >= 4u || stream >= nstreams || xf == ~0u || !comps || comps > 4u) {
			L->fail = 5;
			return;
		}
		uint32_t esize = format == 9u ? 4u : (format == 8u || (format >= 2u && format <= 3u) || format == 6u || format == 7u) ? 2u : 1u;
		uint32_t slot_bytes = esize == 4u ? 4u * comps : esize == 2u ? (comps <= 2u ? 4u : 8u) : 4u;
		L->at[i] = (NativeAttr){.stream = (uint8_t)stream, .offset = (uint16_t)offset, .src_bytes = (uint8_t)(esize * comps),
			.slot = (uint8_t)out_stride, .slot_bytes = (uint8_t)slot_bytes, .format = (uint8_t)format, .comps = (uint8_t)comps};
		uint32_t loc = reg / 4u;
		L->attrs[i] = (GxmGpuAttr){.usage = loc == 0u ? XSDK_USAGE_POSITION : loc == 1u ? XSDK_USAGE_COLOR : XSDK_USAGE_TEXCOORD,
			.usage_index = loc >= 2u ? loc - 2u : 0u, .format = xf, .stream = 0, .offset = out_stride};
		if (offset + esize * comps > L->reach[stream])
			L->reach[stream] = offset + esize * comps;
		out_stride += slot_bytes;
	}
	if (out_stride > 128u) {
		L->fail = 12;
		return;
	}
	const NativeAttr *at = L->at;
	/* a stream the GPU can read as it is (one stream, its stride and every attribute on 4-byte boundaries, and none
	 * whose missing components the fetch would fill other than GXM does): copied word for word, the attributes where
	 * the game put them */
	bool direct = na > 0u;
	uint32_t direct_stream = na ? at[0].stream : 0u, direct_stride = 0;
	for (uint32_t i = 0; i < na && direct; ++i) {
		bool whole = at[i].format == 9u || at[i].comps == 4u ||
			(at[i].comps == 2u && (at[i].format == 8u || (at[i].format >= 2u && at[i].format <= 3u) || at[i].format == 6u ||
				at[i].format == 7u));
		direct = at[i].stream == direct_stream && !(at[i].offset & 3u) && whole;
	}
	if (direct) {
		direct_stride = RD16(vp + 16u + 16u * 8u + direct_stream * 4u);
		direct = direct_stride && !(direct_stride & 3u) && direct_stride <= 256u;
	}
	if (direct) {
		out_stride = direct_stride;
		for (uint32_t i = 0; i < na; ++i)
			L->attrs[i].offset = at[i].offset;
	}
	uint32_t gxp = RD32(vp), reach = gow_uniform_reach(gxp);
	L->uregs = gxm_gpu_shader_uniform_regs(L->vs);
	if (reach && (reach + 15u) / 16u < L->uregs)
		L->uregs = (reach + 15u) / 16u;
	ProgramInfo pi;
	inspect_cached(gxp, &pi, false);
	if (pi.bones >= 0 && pi.bone_idx_reg >= 0 && ((uint32_t)pi.bones + 16u * 16u + 3u) / 4u >= L->uregs)
		for (uint32_t i = 0; i < na; ++i)
			if (RD16(vp + 16u + i * 8u + 6u) == (uint32_t)pi.bone_idx_reg && at[i].format == 0u) {
				L->bone_at = i + 1u;
				L->bone_word = (uint32_t)pi.bones;
			}
	for (uint32_t i = 0; i < na && pi.vcolor_x2; ++i)
		if (RD16(vp + 16u + i * 8u + 6u) == (uint32_t)pi.color_reg)
			L->color_at = i + 1u;
	L->plain = L->color_at && pi.model && pi.alpha_test < 0 && pi.light_dir < 0 && pi.specular < 0 && pi.emissive < 0;
	L->na = na;
	L->nstreams = nstreams;
	L->out_stride = out_stride;
	L->direct_stream = direct_stream;
	L->direct = direct;
	for (uint32_t gs = 0; gs < 4u; ++gs)
		L->strides[gs] = gs < nstreams ? RD16(vp + 16u + 16u * 8u + gs * 4u) : 0u;
	uint32_t lay = 2166136261u ^ out_stride ^ (direct ? 0x80000000u : 0u);
	for (uint32_t i = 0; i < na; ++i) {
		const uint32_t f[7] = {at[i].stream, at[i].offset, at[i].format, at[i].comps, at[i].slot, at[i].src_bytes,
			at[i].slot_bytes};
		for (int k = 0; k < 7; ++k)
			lay = (lay ^ f[k]) * 16777619u;
	}
	L->lay = lay;
	uint32_t key = 2166136261u;
	for (uint32_t i = 0; i < na; ++i) {
		const GxmGpuAttr *a = &L->attrs[i];
		const uint32_t v[5] = {a->usage, a->usage_index, a->format, a->stream, a->offset};
		for (int k = 0; k < 5; ++k)
			key = (key ^ v[k]) * 16777619u;
	}
	L->key = (key ^ out_stride) * 16777619u;
}

static const NativeLayout *native_layout(uint32_t vp)
{
	static NativeLayout cache[512] __attribute__((aligned(128))), spare;
	uint32_t i = ((vp >> 4) * 2654435761u) >> 23;
	for (uint32_t k = 0; k < 8u; ++k, i = (i + 1u) & 511u) {
		if (cache[i].vp == vp)
			return &cache[i];
		if (!cache[i].vp) {
			native_layout_make(&cache[i], vp);
			if (cache[i].fail != 3) /* (a shader not had now may be had later) */
				cache[i].vp = vp;
			return &cache[i];
		}
	}
	native_layout_make(&spare, vp);
	return &spare;
}

/* the same for a fragment program object's shader */
static const GxmGpuShader *native_pixel(uint32_t fp)
{
	static struct {
		uint32_t fp;
		const GxmGpuShader *ps;
	} cache[1024];
	uint32_t i = ((fp >> 4) * 2654435761u) >> 22;
	if (cache[i].fp == fp)
		return cache[i].ps;
	const GxmGpuShader *ps = gxm_gpu_shader(gxp_hash(RD32(fp)));
	if (ps) {
		cache[i].fp = fp;
		cache[i].ps = ps;
	}
	return ps;
}

/* the lowest alpha of a buffer's vertex colours (halves or normalized bytes); 0 when it can't be told */
static float native_alpha_min(const NativeAttr *a, const uint32_t *sbase, const uint32_t *sstride, uint32_t n)
{
	uint32_t first = sbase[a->stream] + a->offset, step = sstride[a->stream], lo = 0x3C00u;
	if (!n || a->comps != 4u || (a->format != 8u && a->format != 4u) ||
		!gow_guest_range_valid(first, (n - 1u) * step + a->src_bytes))
		return 0.f;
	const uint8_t *q = (const uint8_t *)gow_guest_host_ptr(first, (n - 1u) * step + a->src_bytes);
	if (!q)
		return 0.f;
	if (a->format == 4u) {
		lo = 255u;
		for (uint32_t v = 0; v < n; ++v, q += step)
			lo = q[3] < lo ? q[3] : lo;
		return (float)lo / 255.f;
	}
	for (uint32_t v = 0; v < n; ++v, q += step) {
		uint32_t h = le16h(q + 6);
		h = h & 0x8000u ? 0u : h;
		lo = h < lo ? h : lo;
	}
	return lo >= 0x3BC0u ? 1.f : 0.f; /* (0.97: only solid or not is asked) */
}

/* the vertices of a native draw a column (a word of the vertex) at a time, sixteen vertices a block (vblock_out): each
 * word is one byte-reversed load from the game's stream, or a half and the constant beside it. row0: the constants, as
 * bytes of the vertex. false: an attribute that doesn't fall on words so (the loops below then) */
static bool native_columns(volatile uint32_t *o, uint32_t n, uint32_t ow, const uint32_t *row0, const NativeAttr *at, uint32_t na,
	const uint8_t *const *hp, const uint32_t *nbs, const uint32_t *sstride)
{
	struct { const uint8_t *q; uint32_t step, fixed; int kind; } col[32]; /* kind 0 constant, 1 word, 2 half, 3 a byte, 4 three bytes */
	if (ow > 32u)
		return false;
	for (uint32_t w = 0; w < ow; ++w) {
		uint32_t x;
		memcpy(&x, row0 + w, 4);
		col[w].q = 0, col[w].step = 0, col[w].fixed = GOW_LE32(x), col[w].kind = 0;
	}
	for (uint32_t i = 0; i < na; ++i) {
		if ((at[i].slot & 3u) || !nbs[i] || (at[i].slot + nbs[i] + 3u) / 4u > ow)
			return false;
		for (uint32_t k = 0; k < nbs[i]; k += 4u) {
			uint32_t w = (at[i].slot + k) / 4u;
			if (col[w].kind)
				return false;
			col[w].q = hp[i] + k;
			col[w].step = sstride[at[i].stream];
			const uint32_t left = nbs[i] - k;
			col[w].kind = left >= 4u ? 1 : left == 3u ? 4 : left == 2u ? 2 : 3;
			col[w].fixed &= left >= 4u ? 0u : 0xFFFFFFFFu << (8u * left);
		}
	}
	uint32_t block[VBLOCK * 32] __attribute__((aligned(16)));
	for (uint32_t v = 0; v < n; v += VBLOCK, o += VBLOCK * ow) {
		const uint32_t m = n - v < VBLOCK ? n - v : VBLOCK;
		for (uint32_t i = 0; i < na; ++i) {
			/* the block after next */
			const uint32_t step = sstride[at[i].stream];
			const uint8_t *q = hp[i] + (size_t)(v + 2u * VBLOCK) * step;
			if (i && at[i].stream == at[i - 1u].stream)
				continue;
			for (uint32_t k = 0; k < VBLOCK * step; k += 128u)
				__builtin_prefetch(q + k);
		}
		for (uint32_t w = 0; w < ow; ++w) {
			uint32_t *b = block + w;
			const uint32_t step = col[w].step, fixed = col[w].fixed;
			const uint8_t *q = col[w].q + (size_t)v * step;
			if (col[w].kind == 1)
				for (uint32_t k = 0; k < m; ++k, b += ow, q += step)
					*b = vb_rd32(q);
			else if (col[w].kind == 2)
				for (uint32_t k = 0; k < m; ++k, b += ow, q += step)
					*b = vb_rd16(q) | fixed;
			else if (col[w].kind == 3) /* (a lone bone number; these two went to the slower loops below) */
				for (uint32_t k = 0; k < m; ++k, b += ow, q += step)
					*b = q[0] | fixed;
			else if (col[w].kind == 4)
				for (uint32_t k = 0; k < m; ++k, b += ow, q += step)
					*b = vb_rd16(q) | (uint32_t)q[2] << 16 | fixed;
			else
				for (uint32_t k = 0; k < m; ++k, b += ow)
					*b = fixed;
		}
		vblock_out(o, block, m * ow);
	}
	return true;
}

/* soft edges (native_soft_edge) kept until the scene's solid meshes are drawn: they write no depth, so what came after
 * them covered them */
static struct SoftEdge { GxmGpuNative n; uint32_t frame, target, ikey[3], vkey[3]; } g_soft_edges[32];
static uint32_t g_nsoft_edges;
static bool g_soft_keep;

static void soft_edges_draw(uint32_t target)
{
	for (uint32_t i = 0; i < g_nsoft_edges; ++i) {
		const struct SoftEdge *e = &g_soft_edges[i];
		const GxmGpuBuf *ib = e->n.indices, *vb = e->n.streams[0];
		/* (not if its buffers went to another draw meanwhile) */
		if (e->frame == gxm_gpu_frame() && e->target == target && ib->live && vb->live && !memcmp(ib->key, e->ikey, sizeof e->ikey) &&
			!memcmp(vb->key, e->vkey, sizeof e->vkey))
			gxm_gpu_draw_native(&e->n);
	}
	g_nsoft_edges = 0;
}

/* (23 December, the user's video of the Colossus fight: the Colossus and the buildings a pale ghost the sky's colour,
 * blue at night on the console, lime by day on the phone) GoW II's Colossus body (GoW II's 8EC6E80AA7C1FFC1 program,
 * material 1.6) comes to its lit program with both lights, their colours and the ambient all zero, read again later in
 * the frame and the next one alike: the program then gives black at a quarter of alpha, blended ONE, 1 - SA: the sky
 * behind showing through, darkened. A lit model with no light at all is the game's light groups not found for it
 * (ambient is never zero where a model is lit). (The console's next log, the lights of the last lit model given: still
 * blue at night and olive by day, those lights cold; the texture itself averages R 0.62 G 0.51 B 0.23, bronze.) A white
 * ambient of 1 instead, no directional light: the texture's own colour times 0.8 (material 1.6, the program's halves),
 * the same on every GPU, in the GPU's copy only */
/* the two changes below: on (the reflection pass left out when lightless, the bronze lit by the scene) */
static bool g_unlit_fixes = true;

/* (23 December, the console's fourth try: still blue; the phone's daytime window, fog on and off alike, a lime sky map
 * where the bronze should be) GoW II's reflection pass (no texture coordinates of its own, the sky map from the normal:
 * 7E83E5CB9EFD4D5A's program) makes its highlight from the half way between the light and the eye: with the light zero
 * that is the eye, so the whole surface facing the camera got the sky map, opaque (specular.w 1), over the bronze: blue
 * at night, lime by day, the Colossus and the walls alike. With no light at all such a pass is left out: the bronze
 * alone, as the PS2's */
static bool native_unlit_reflection(const DrawCtx *d, uint32_t vp, uint32_t U, uint32_t words)
{
	/* (off: the colours were right at 1 sample with no change here; kept for a console check with antialias.txt) */
	if (!g_unlit_fixes)
		return false;
	if (!d->vp.model || d->vp.uv_xform >= 0 || d->vp.light_dir < 0 || d->vp.light_color < 0 || d->vp.ambient < 0 || !U)
		return false;
	const uint32_t offs[5] = {(uint32_t)d->vp.light_dir, (uint32_t)d->vp.light_dir + 4u, (uint32_t)d->vp.light_color,
		(uint32_t)d->vp.light_color + 4u, (uint32_t)d->vp.ambient};
	for (int k = 0; k < 5; ++k) {
		if (offs[k] + 4u > words || !gow_guest_range_valid(U + offs[k] * 4u, 16u))
			return false;
		for (int j = 0; j < 3; ++j)
			if (f32_of(RD32(U + (offs[k] + (uint32_t)j) * 4u)) != 0.f)
				return false;
	}
	static unsigned said;
	if (said++ < 4u)
		xsdk_log_write("vita: GXM: a reflection pass with no light at all (vp %08X): left out", (unsigned)RD32(vp));
	return true;
}

static bool native_unlit_fix(const DrawCtx *d, uint32_t vp, uint32_t U, volatile uint32_t *gpu, float *cpu, uint32_t words)
{
	if (!g_unlit_fixes)
		return false;
	if (!d->vp.model || d->vp.light_dir < 0 || d->vp.light_color < 0 || d->vp.ambient < 0 || !U)
		return false;
	/* (23 December, the console's third try: still pale blue) the Colossus is two passes on one mesh: first its
	 * reflection (867CA5C0's program, no texture coordinates of its own: a 128x128 sky map, opaque), then the bronze
	 * over it. Lit by the scene's lights that reflection came out whole, blue, under the bronze. Left as the game
	 * gives it (black, covered); the bronze alone lit, solid */
	if (d->vp.uv_xform < 0)
		return false; /* (the reflection pass: native_unlit_reflection) */
	const uint32_t offs[5] = {(uint32_t)d->vp.light_dir, (uint32_t)d->vp.light_dir + 4u, (uint32_t)d->vp.light_color,
		(uint32_t)d->vp.light_color + 4u, (uint32_t)d->vp.ambient};
	for (int k = 0; k < 5; ++k)
		if (offs[k] + 4u > words || !gow_guest_range_valid(U + offs[k] * 4u, 16u))
			return false;
	/* (23 December, the console's night photos with the white ambient: the body solid but pale and flat, brighter than
	 * the near arm, a lit program of its own with the scene's lights, dark bronze and shaded) the scene's lights kept
	 * from the last lit model whose ambient isn't zero, given with the whole alpha below */
	static float scene[5][3];
	static uint32_t scene_frame;
	static bool have_scene;
	bool zero = true;
	float v[5][3];
	for (int k = 0; k < 5; ++k)
		for (int j = 0; j < 3; ++j)
			if ((v[k][j] = f32_of(RD32(U + (offs[k] + (uint32_t)j) * 4u))) != 0.f)
				zero = false;
	if (!zero) {
		if (v[4][0] + v[4][1] + v[4][2] > 0.f) {
			memcpy(scene, v, sizeof scene);
			scene_frame = gxm_gpu_frame();
			have_scene = true;
		}
		return false;
	}
	if (d->vp.material >= 0 && (uint32_t)d->vp.material + 3u <= words && gow_guest_range_valid(U + (uint32_t)d->vp.material * 4u, 12u)) {
		float m = f32_of(RD32(U + (uint32_t)d->vp.material * 4u)) + f32_of(RD32(U + ((uint32_t)d->vp.material + 1u) * 4u)) +
			f32_of(RD32(U + ((uint32_t)d->vp.material + 2u) * 4u));
		if (m <= 0.f)
			return false; /* a model meant black (a silhouette): left so */
	} else
		return false;
	static unsigned said;
	if (said++ < 4u)
		xsdk_log_write("vita: GXM: a lit model with no light at all (vp %08X): the scene's lights given (%s)", (unsigned)RD32(vp),
			have_scene && gxm_gpu_frame() - scene_frame < 120u ? "found" : "none yet, a grey ambient");
	/* (a scene's lights more than two seconds old are another scene's: a grey ambient of 0.6 then) */
	bool use = have_scene && gxm_gpu_frame() - scene_frame < 120u;
	for (int k = 0; k < 5; ++k)
		for (int j = 0; j < 3; ++j) {
			float x = use ? scene[k][j] : (k == 4 ? 0.6f : 0.f);
			uint32_t w = offs[k] + (uint32_t)j;
			if (gpu) {
				uint32_t b;
				memcpy(&b, &x, 4);
				gpu[w] = b;
			} else if (cpu)
				cpu[w] = x;
		}
	/* (23 December, the console's next log: the Colossus still blue) these draws' alpha is the
	 * specular's w, 0.25 on them alone (1 on every other lit model): with ONE, 1 - SA the sky showed through three
	 * quarters. Made whole, as the PS2's solid bronze */
	if (d->vp.specular >= 0 && (uint32_t)d->vp.specular + 4u <= words) {
		uint32_t w = (uint32_t)d->vp.specular + 3u;
		float one = 1.f;
		if (gpu) {
			uint32_t b;
			memcpy(&b, &one, 4);
			gpu[w] = b;
		} else if (cpu)
			cpu[w] = one;
	}
	return true;
}

static bool native_draw(DrawCtx *d, uint32_t vp, uint32_t fp, uint32_t primitive, uint32_t index_type, uint32_t indices,
	uint32_t count)
{
	GxmSoftState *s = d->s;
	{
		/* now and then: how many draws the game's shaders took, and why the others weren't */
		static uint32_t logged;
		uint32_t f = gxm_gpu_frame();
		if (f / 300u != logged / 300u && g_native_state > 0) {
			logged = f;
			char b[400];
			size_t o = (size_t)snprintf(b, sizeof b, "vita: GXM: the game's shaders drew %u model draws; left out:", (unsigned)g_native_drawn);
			for (int k = 0; k < 100 && o < sizeof b - 16u; ++k)
				if (g_native_fail[k])
					o += (size_t)snprintf(b + o, sizeof b - o, " %d:%u", k, (unsigned)g_native_fail[k]);
			xsdk_log_write("%s", b);
			g_native_drawn = 0;
			memset(g_native_fail, 0, sizeof g_native_fail);
		}
	}
	if (g_native_state == 0) {
		char path[320];
		g_native_state = gow_hle_app0_path("shaders_x360.pack", path, sizeof path) && gxm_gpu_shader_pack_open(path) ? 1 : -1;
	}
	if (g_native_state < 0 || g_debug_value == 0xFFFFFFFDu || g_debug_value == 0xFFFFFFFEu)
		NATIVE_FAIL(1);
	uint32_t prim = primitive >> 26;
	if (count < 3u || !(prim == 0u || prim == 3u || (prim == 4u && count <= 65535u))) {
		static unsigned said;
		if (said++ < 8u)
			xsdk_log_write("vita: GXM: primitive %u, %u indices, model %d: on the CPU-transform path", (unsigned)prim,
				(unsigned)count, (int)d->vp.model);
		NATIVE_FAIL(2);
	}
	const NativeLayout *L = native_layout(vp);
	if (L->fail)
		NATIVE_FAIL(L->fail);
	const GxmGpuShader *vs = L->vs, *ps = native_pixel(fp);
	if (!ps)
		NATIVE_FAIL(3);
	/* (20 December, the console's log) the sprites that show the screen through them (BlurParticle: the fights' heat and
	 * blows) were refused only when drawn, their ~9000 vertices converted for nothing, then again by gpu_mesh */
	if (gxm_gpu_reads_target(ps, s->textures))
		NATIVE_FAIL(98);
	GxmGpuNative n;
	memset(&n, 0, sizeof n);
	n.vs = vs;
	n.ps = ps;
	const uint32_t na = L->na, nstreams = L->nstreams, out_stride = L->out_stride, direct_stream = L->direct_stream;
	const bool direct = L->direct;
	const NativeAttr *at = L->at;
	n.attrs = L->attrs;
	n.nattrs = na;
	n.layout_key = L->key;
	n.nstreams = 1;
	n.strides[0] = out_stride;
	/* the indices, as gpu_mesh's */
	TSTART(1);
	uint32_t frame = gxm_gpu_frame();
	bool u32 = index_type == 0x01000000u;
	uint32_t ikey[4] = {indices, count, index_type, 0x49445821u};
	uint32_t vkey[4] = {s->streams[0], s->streams[1] * 3u ^ s->streams[2] * 7u ^ s->streams[3] * 11u, L->lay, 0x4E415456u};
	GxmGpuBuf *ib, *vb;
	gxm_gpu_buffer_find2(ikey, vkey, &ib, &vb);
	bool ring_stale = ib && ib->ring && ib->checked != frame; /* (as gpu_mesh's) */
	const uint8_t *ihp = !ring_stale || u32 || (indices & 3u) || count * 2u > 16384u ? 0
		: (const uint8_t *)gow_guest_host_ptr(indices, count * 2u);
	if (ring_stale && ihp && ib->stable < 4u) {
		/* (as gpu_mesh's: a strip rewritten each frame straight into the ring, hashed in the same pass) */
		uint32_t old_hash = ib->hash, old_stable = ib->stable;
		ib = gxm_gpu_buffer_alloc_frame(ikey, count * 4u, 0);
		if (!ib)
			NATIVE_FAIL(7);
		uint32_t h = 2166136261u;
		ib->user = idx16_convert(ihp, indices, count, ib->data, &h);
		ib->idx16 = true;
		ib->hash = h;
		ib->stable = h == old_hash ? old_stable + 1u : 0u;
		ib->dynamic = true;
		gxm_gpu_buffer_written(ib);
	} else if (!ib || ring_stale || buf_due(ib, frame)) {
		uint32_t h = guest_hash(indices, count * (u32 ? 4u : 2u), 2166136261u);
		struct { uint32_t a, n; } ia = {indices, count * (u32 ? 4u : 2u)};
		bool missed = ib && !ib->ring && ib->hash == h && full_check_changed(ib, frame, idx_hash_all, &ia);
		if (ib && !ring_stale && ib->hash == h && !missed) {
			ib->checked = frame;
			ib->stable++;
		} else {
			bool rewritten = ib && ib->hash != h;
			ib = rewritten ? gxm_gpu_buffer_alloc_frame(ikey, count * 4u, h) : gxm_gpu_buffer_alloc(ikey, count * 4u, h);
			if (!ib)
				NATIVE_FAIL(7);
			uint32_t mx = 0;
			const uint8_t *hp = u32 || (indices & 1u) ? 0 : (const uint8_t *)gow_guest_host_ptr(indices, count * 2u);
			if (hp) {
				mx = idx16_convert(hp, indices, count, ib->data, 0);
				ib->idx16 = true;
			} else
				for (uint32_t i = 0; i < count; ++i) {
					uint32_t v = u32 ? RD32(indices + i * 4u) : RD16(indices + i * 2u);
					ib->data[i] = v;
					mx = v > mx ? v : mx;
				}
			ib->user = mx;
			gxm_gpu_buffer_written(ib);
		}
	}
	uint32_t need = ib->user + 1u;
	TEND(1);
	if (need > (1u << 20))
		NATIVE_FAIL(8);
	/* the vertices: the streams' bytes, each attribute into its slot */
	/* keyed by the layout the program wants, not by the program: a model's passes (each its own program, the same
	 * attributes) share one converted buffer, so vertices the game writes anew each frame are converted once */
	uint32_t sbase[4];
	const uint32_t *sstride = L->strides;
	for (uint32_t gs = 0; gs < 4u; ++gs) {
		sbase[gs] = s->streams[gs];
		if (L->reach[gs] && (!sbase[gs] || !gow_guest_range_valid(sbase[gs], (need - 1u) * sstride[gs] + L->reach[gs])))
			NATIVE_FAIL(6);
	}
	TSTART(3);
	if (vb && (!vb->live || vb->key[0] != vkey[0] || vb->key[1] != vkey[1] || vb->key[2] != vkey[2]))
		vb = 0; /* (the index buffer just made took its place) */
	/* draws of the same streams reach different vertices: the buffer holds the most any of them reached, and its hash
	 * is over those (over each draw's own, the draws undid each other's buffer every frame) */
	uint32_t have = vb ? vb->user : 0u;
	bool rebuild = !vb || have < need;
	if (have > need) {
		bool ok = true;
		for (uint32_t gs = 0; gs < 4u && ok; ++gs)
			ok = !L->reach[gs] || gow_guest_range_valid(sbase[gs], (have - 1u) * sstride[gs] + L->reach[gs]);
		if (ok)
			need = have;
	}
	/* a buffer the game has been seen rewriting is hashed whole: a sample of a large one (a word in 64 bytes, the same
	 * attribute of every other vertex at a 32-byte stride) missed its changes, and the light shafts and glows, their
	 * colours faded a little each frame, were redrawn from old vertices until the 8-frame full check caught up: the
	 * scene's brightness jumped back and forth (the ship's rain, the power-up menu) */
	struct NativeVtxArg vha = {sbase, sstride, nstreams, need};
	uint32_t h = 0;
	bool changed = false;
	/* vertices found rewritten frame after frame (a cloth, a crowd skinned by the game) are converted without asking if
	 * they changed, which read every word of them a time more: fresh counts those frames (0 to 3 asked as any other; 4 to
	 * 9 not, the buffer's hash 0; 10 converted with its hash; 11 asked against it, and from 4 again if changed) */
	const bool blind = vb && vb->dynamic && !vb->midframe && vb->fresh >= 4u && vb->fresh <= 9u;
	const bool new_frame = !vb || vb->checked != frame;
	if (!rebuild && buf_due(vb, frame)) {
		if (!new_frame && !vb->hash) {
			/* (made this frame, without a hash) */
		} else if (blind) {
			rebuild = changed = true;
		} else {
			h = native_vhash(&vha, vb->dynamic);
			if (h == vb->hash && (vb->dynamic || !full_check_changed(vb, frame, native_vhash_all, &vha))) {
				vb->checked = frame;
				vb->stable++;
				if (new_frame)
					vb->fresh = 0;
			} else {
				rebuild = changed = true;
				if (!new_frame && vb->dynamic && !vb->midframe) {
					/* rewritten between two draws of one frame: asked at every draw, always */
					static unsigned said;
					if (said++ < 8u)
						xsdk_log_write("vita: GXM: vertices at %08X written between two draws of a frame: looked at every draw",
							(unsigned)vkey[0]);
					vb->midframe = true;
				}
			}
		}
	}
	TEND(3);
	if (rebuild) {
		TSTART(4);
		bool dyn = changed || (vb && vb->dynamic);
		if (blind)
			h = 0;
		else if (!h || dyn != (vb && vb->dynamic))
			h = native_vhash(&vha, dyn);
		uint32_t fresh = !dyn || !vb ? 0u : !new_frame ? vb->fresh : vb->fresh >= 11u ? 4u : vb->fresh + 1u;
		vb = gxm_gpu_buffer_alloc(vkey, out_stride * need, h);
		if (!vb)
			NATIVE_FAIL(7);
		vb->dynamic = dyn;
		vb->fresh = (uint8_t)fresh;
		volatile uint32_t *o = vb->data;
		uint8_t tmp[128];
		if (direct) {
			/* word for word, each word's bytes swapped */
			uint32_t base = sbase[direct_stream], words = out_stride * need / 4u;
			if ((base >> 24) == ((base + words * 4u - 1u) >> 24)) {
				const uint8_t *src = G(base);
				uint32_t w = 0;
				/* two words a store, 8 lines read ahead: word stores into the write-combined pool reached ~500 MB/s,
				 * 64-bit ones with dcbt ~880 (xsdk docs/HARDWARE.md, "Copies into write-combined and cached memory").
				 * VMX (~1500) gave one block of wrong vertices in 22000 copies on X360 Mobile, the word copy none in
				 * 46000: not used */
				if (!((uintptr_t)o & 7u)) {
					volatile uint64_t *o8 = (volatile uint64_t *)(uintptr_t)o;
					for (; w + 2u <= words; w += 2u) {
						const uint8_t *q = src + 4u * w;
						__builtin_prefetch(q + 1024);
						uint32_t x0, x1;
						memcpy(&x0, q, 4);
						memcpy(&x1, q + 4, 4);
#if defined(__BIG_ENDIAN__)
						o8[w / 2u] = (uint64_t)GOW_LE32(x0) << 32 | GOW_LE32(x1);
#else
						o8[w / 2u] = (uint64_t)GOW_LE32(x1) << 32 | GOW_LE32(x0);
#endif
					}
				}
				for (; w < words; ++w) {
					uint32_t x;
					memcpy(&x, src + 4u * w, 4);
					o[w] = GOW_LE32(x);
				}
#ifdef GOW_VCONV_CHECK
				{
					static unsigned bad, runs;
					for (uint32_t k = 0; k < words; ++k) {
						uint32_t x;
						memcpy(&x, src + 4u * k, 4);
						if (o[k] != GOW_LE32(x) && bad++ < 20u)
							xsdk_log_write("gow: vconv: DIRECT MISMATCH word %u of %u: %08X want %08X", (unsigned)k, (unsigned)words, (unsigned)o[k], (unsigned)GOW_LE32(x));
					}
					if (++runs % 1000u == 0u)
						xsdk_log_write("gow: vconv: direct %u checked, %u mismatches", runs, bad);
				}
#endif
			} else {
				for (uint32_t w = 0; w < words; ++w)
					o[w] = RD32(base + 4u * w);
			}
		}
		/* the row every vertex starts from: zeros, and the components GXM fills, as it fills them (the last one 1:
		 * u8n/s8n/u16n/s16n at their 1.0, f16 1.0, the plain integers 1) */
		uint8_t row0[128] __attribute__((aligned(8)));
		memset(row0, 0, out_stride);
		for (uint32_t i = 0; i < na && !direct; ++i) {
			uint32_t es = at[i].format == 9u ? 4u : at[i].format == 8u || (at[i].format >= 2u && at[i].format <= 3u) ||
				at[i].format == 6u || at[i].format == 7u ? 2u : 1u;
			uint32_t have = at[i].comps, slots = at[i].slot_bytes / es;
			if (es != 4u && have < slots) {
				uint8_t *w = row0 + at[i].slot + (slots - 1u) * es;
				uint32_t one = at[i].format == 4u ? 0xFFu : at[i].format == 5u ? 0x7Fu : at[i].format == 8u ? 0x3C00u :
					at[i].format == 6u ? 0xFFFFu : at[i].format == 7u ? 0x7FFFu : 1u;
				w[0] = (uint8_t)one;
				if (es == 2u)
					w[1] = (uint8_t)(one >> 8);
			}
		}
		/* each attribute straight from host memory when all its stream's vertices lie in one slice (a check per
		 * vertex and attribute, and the row put together a byte at a time, took the console ~15 ms a frame in
		 * gameplay: the rain, particles and water are written anew each frame) */
		const uint8_t *hp[16];
		uint32_t nbs[16];
		bool host_ok = na <= 16u;
		for (uint32_t i = 0; i < na && host_ok && !direct; ++i) {
			uint32_t first = sbase[at[i].stream] + at[i].offset;
			uint32_t last = first + (need - 1u) * sstride[at[i].stream] + at[i].src_bytes - 1u;
			nbs[i] = at[i].src_bytes < at[i].slot_bytes ? at[i].src_bytes : at[i].slot_bytes;
			host_ok = (first >> 24) == (last >> 24) && last >= first && gow_guest_range_valid(first, last - first + 1u);
			hp[i] = host_ok ? G(first) : 0;
		}
		const uint32_t ow = out_stride / 4u;
		/* the common case on its own: every attribute straight from host memory and a whole number of 8-byte pairs a
		 * vertex, the row put together in words and stored two words at a time (the general loop below, a memcpy of a
		 * size known only at run time per attribute and a 4-byte store per word, took ~8 ms a frame in GoW II's fights) */
		bool fast_done = !direct && host_ok && native_columns(o, need, ow, (const uint32_t *)row0, at, na, hp, nbs, sstride);
		if (!fast_done && !direct && host_ok && !(ow & 1u) && ow <= 32u && !((uintptr_t)o & 7u)) {
			uint32_t row0w[32], roww[32], strd[16];
			memcpy(row0w, row0, out_stride);
			for (uint32_t i = 0; i < na; ++i)
				strd[i] = sstride[at[i].stream];
			volatile uint64_t *o8 = (volatile uint64_t *)(uintptr_t)o;
			for (uint32_t v = 0; v < need; ++v) {
				for (uint32_t w = 0; w < ow; ++w)
					roww[w] = row0w[w];
				uint8_t *rb = (uint8_t *)roww;
				for (uint32_t i = 0; i < na; ++i) {
					const uint8_t *q = hp[i] + (size_t)v * strd[i];
					uint8_t *dd = rb + at[i].slot;
					switch (nbs[i]) {
					case 4: memcpy(dd, q, 4); break;
					case 8: memcpy(dd, q, 8); break;
					case 12: memcpy(dd, q, 12); break;
					case 16: memcpy(dd, q, 16); break;
					case 2: memcpy(dd, q, 2); break;
					case 6: memcpy(dd, q, 6); break;
					default: memcpy(dd, q, nbs[i]); break;
					}
				}
				for (uint32_t w = 0; w < ow; w += 2u) {
#if defined(__BIG_ENDIAN__)
					o8[w / 2u] = (uint64_t)GOW_LE32(roww[w]) << 32 | GOW_LE32(roww[w + 1u]);
#else
					o8[w / 2u] = (uint64_t)GOW_LE32(roww[w + 1u]) << 32 | GOW_LE32(roww[w]);
#endif
				}
				o8 += ow / 2u;
			}
			fast_done = true;
		}
		for (uint32_t v = 0; v < need && !direct && !fast_done; ++v) {
			memcpy(tmp, row0, out_stride);
			if (host_ok) {
				for (uint32_t i = 0; i < na; ++i)
					memcpy(tmp + at[i].slot, hp[i] + (size_t)v * sstride[at[i].stream], nbs[i]);
			} else {
				for (uint32_t i = 0; i < na; ++i) {
					uint32_t src = sbase[at[i].stream] + v * sstride[at[i].stream] + at[i].offset;
					uint32_t nb = at[i].src_bytes < at[i].slot_bytes ? at[i].src_bytes : at[i].slot_bytes;
					if ((src >> 24) == ((src + nb - 1u) >> 24))
						memcpy(tmp + at[i].slot, G(src), nb);
					else
						for (uint32_t bb = 0; bb < nb; ++bb)
							tmp[at[i].slot + bb] = RD8(src + bb);
				}
			}
			for (uint32_t w = 0; w < ow; ++w) {
				uint32_t x;
				memcpy(&x, tmp + 4u * w, 4);
				o[w] = GOW_LE32(x);
			}
			o += ow;
		}
		vb->user = need;
		gxm_gpu_buffer_written(vb);
		vb->bones = vb->bone_at = 0;
		if (L->bone_at) {
			const NativeAttr *ba = &at[L->bone_at - 1u];
			uint32_t first = sbase[ba->stream] + ba->offset, step = sstride[ba->stream], bytes = (need - 1u) * step + ba->comps;
			const uint8_t *q = gow_guest_range_valid(first, bytes) ? (const uint8_t *)gow_guest_host_ptr(first, bytes) : 0;
			uint32_t top = 0;
			for (uint32_t v = 0; q && v < need; ++v, q += step)
				for (uint32_t k = 0; k < ba->comps; ++k)
					top = q[k] > top ? q[k] : top;
			if (q) {
				vb->bones = top + 1u;
				vb->bone_at = (uint32_t)ba->stream << 16 | ba->offset | 0x80000000u;
			}
		}
		vb->alpha_min = L->color_at ? native_alpha_min(&at[L->color_at - 1u], sbase, sstride, need) : 0.f;
		g_rb_verts += need;
		g_rb_bytes += out_stride * need;
		TEND(4);
	}
	n.streams[0] = vb;
	n.indices = ib;
	n.index_count = count;
	n.prim = prim;
	n.cull = s->cull;
	{
		/* diagnostics: probe_tex.txt, a texture address in hex: every program drawing with it logged once, with its
		 * block's first 60 words and the texture's first 32 bytes */
		static int np = -1;
		static uint32_t probe, seenp[16];
		static unsigned nseenp;
		if (np < 0) {
			char t[64];
			np = 0;
			if (gow_hle_app0_text("probe_tex.txt", t, sizeof t)) {
				probe = (uint32_t)strtoul(t, 0, 16);
				np = probe != 0u;
			}
		}
		static uint32_t pu, pf, pdraws, plogs;
		if (pu) {
			++pdraws;
			uint32_t fnow = gxm_gpu_frame();
			if ((pdraws == 1u || pdraws == 20u || pdraws == 200u || fnow != pf) && plogs < 40u) {
				++plogs;
				char line[600];
				int len = snprintf(line, sizeof line, "vita: probe again: %u draws later, frame %+d: U[24..55]", (unsigned)pdraws,
					(int)(fnow - pf));
				for (uint32_t w = 24; w < 56u; ++w)
					len += snprintf(line + len, sizeof line - (size_t)len, " %.2f", f32_of(RD32(pu + w * 4u)));
				xsdk_log_write("%s", line);
				if (fnow != pf)
					pu = 0;
			}
		}
		if (np > 0 && s->textures[0][0] == probe && !pu && plogs < 40u && s->vertex_uniforms) {
			pu = s->vertex_uniforms;
			pf = gxm_gpu_frame();
			pdraws = 0;
		}
		if (np > 0 && s->textures[0][0] == probe && nseenp < 16u) {
			bool known = false;
			for (unsigned k = 0; k < nseenp; ++k)
				known |= seenp[k] == RD32(vp);
			if (!known) {
				seenp[nseenp++] = RD32(vp);
				char line[1400];
				int len = snprintf(line, sizeof line, "vita: probe: vp %08X (%016llX) fp %016llX blend %08X n %u model %d light %d tex",
					(unsigned)RD32(vp), (unsigned long long)gxp_hash(RD32(vp)), (unsigned long long)gxp_hash(RD32(fp)),
					(unsigned)d->blend_info, (unsigned)count, (int)d->vp.model, (int)d->vp.light_dir);
				for (uint32_t b = 0; b < 32u; ++b)
					len += snprintf(line + len, sizeof line - (size_t)len, "%s%02X", b % 8u ? "" : " ",
						gow_guest_range_valid(probe + b, 1u) ? RD8(probe + b) : 0u);
				len += snprintf(line + len, sizeof line - (size_t)len, " U");
				for (uint32_t w = 16; w < 60u && s->vertex_uniforms; ++w)
					len += snprintf(line + len, sizeof line - (size_t)len, " %.2f", f32_of(RD32(s->vertex_uniforms + w * 4u)));
				len += snprintf(line + len, sizeof line - (size_t)len, " F");
				for (uint32_t w = 0; w < 8u && s->fragment_uniforms; ++w)
					len += snprintf(line + len, sizeof line - (size_t)len, " %.2f", f32_of(RD32(s->fragment_uniforms + w * 4u)));
				xsdk_log_write("%s", line);
				/* the average of every block's two colours (DXT: 16-byte blocks, the colours at bytes 8-11 for DXT5,
				 * 0-3 for DXT1), as the texture's own hue */
				uint32_t tw = s->textures[0][2] & 0xFFFFu, th = s->textures[0][2] >> 16, fmtb = s->textures[0][1] >> 24;
				uint32_t bs = fmtb == 0x85u ? 8u : 16u, co = fmtb == 0x85u ? 0u : 8u, nb = (tw / 4u) * (th / 4u);
				double r = 0, g = 0, b = 0;
				uint32_t got = 0;
				for (uint32_t k = 0; k < nb; ++k) {
					uint32_t a = probe + k * bs + co;
					if (!gow_guest_range_valid(a, 4u))
						break;
					for (uint32_t e = 0; e < 2u; ++e) {
						uint32_t c = RD8(a + e * 2u) | (uint32_t)RD8(a + e * 2u + 1u) << 8;
						r += (c >> 11) / 31.0;
						g += ((c >> 5) & 63u) / 63.0;
						b += (c & 31u) / 31.0;
						++got;
					}
				}
				if (got)
					xsdk_log_write("vita: probe: texture %ux%u format %02X: %u colours, average R %.3f G %.3f B %.3f", (unsigned)tw,
						(unsigned)th, (unsigned)fmtb, (unsigned)got, r / got, g / got, b / got);
			}
		}
	}
	{
		/* diagnostics: hide_cycle.txt, texture addresses in hex: each left out in turn for 40 frames (logged) */
		static int nh = -1;
		static uint32_t hide[32], cur_frame0;
		static int cur = -1;
		if (nh < 0) {
			char t[512];
			nh = 0;
			if (gow_hle_app0_text("hide_cycle.txt", t, sizeof t)) {
				char *e = t;
				while (nh < 32) {
					char *q = e;
					unsigned long v = strtoul(q, &e, 16);
					if (e == q)
						break;
					hide[nh++] = (uint32_t)v;
				}
			}
		}
		if (nh > 0) {
			uint32_t f = gxm_gpu_frame();
			if (cur < 0 || f - cur_frame0 >= 40u) {
				cur = (cur + 1) % (nh + 1);
				cur_frame0 = f;
				xsdk_log_write("vita: hidediag: %d hiding %08X at frame %u", cur, cur < nh ? (unsigned)hide[cur] : 0u, (unsigned)f);
			}
			if (cur < nh && s->textures[0][0] == hide[cur])
				return true;
		}
	}
	if (native_unlit_reflection(d, vp, s->vertex_uniforms, gxm_gpu_shader_uniform_regs(vs) * 4u))
		return true;
	TSTART(2);
	static float vu[256 * 4], fu[256 * 4];
	uint32_t vr = gxm_gpu_shader_uniform_regs(vs), fr = gxm_gpu_shader_uniform_regs(ps);
	if (vr > 256u || fr > 256u)
		NATIVE_FAIL(11);
	/* no more of the vertex block than the draw reads: copying all of every draw's was the largest of its steps on the
	 * console (4 to 4.6 ms a frame in fights) */
	uint32_t vread = L->uregs;
	if (L->bone_at && vb->bone_at == ((uint32_t)at[L->bone_at - 1u].stream << 16 | at[L->bone_at - 1u].offset | 0x80000000u) &&
		vb->bones <= 16u) {
		uint32_t upto = (L->bone_word + vb->bones * 16u + 3u) / 4u;
		vread = upto < vread ? upto : vread;
	}
	/* where the shader allows, the GPU loads the block from memory: the CPU writes it once, not into a float array
	 * that xsdk's setter then copies into the command stream through its own copy (vulkan4xenon, milestone 7) */
	uint32_t skip, total;
	volatile uint32_t *ud;
	volatile uint32_t *vud = 0;
	uint32_t vwords = 0;
	if (vr && (ud = gxm_gpu_uniform_space(vs, vread, &n.vu_gpu, &skip, &total, &n.vu_regs)) != 0) {
		native_uniforms_gpu(s->vertex_uniforms, vread && vread < vr ? vread : vr, ud, skip, total);
		vud = ud + skip;
		vwords = (vread && vread < vr ? vread : vr) * 4u;
	} else
		native_uniforms(s->vertex_uniforms, vr, vu);
	bool unlit = native_unlit_fix(d, vp, s->vertex_uniforms, vud, vud ? 0 : vu, vud ? vwords : vr * 4u);
	/* the fragment block (a register or two) is nearly always one of the last draws': theirs is loaded again. (Not one
	 * of many draws ago: the ring comes round) */
	static struct { const GxmGpuShader *ps; uint32_t frame, seq, gpu, regs; uint8_t was[64]; } same[4];
	static uint32_t seq;
	const void *fhost = fr && fr <= 4u && s->fragment_uniforms && gow_guest_range_valid(s->fragment_uniforms, fr * 16u)
		? gow_guest_host_ptr(s->fragment_uniforms, fr * 16u) : 0;
	uint32_t slot = ((uint32_t)(uintptr_t)ps >> 6 ^ (fhost ? *(const uint8_t *)fhost : 0u)) & 3u;
	++seq;
	if (fhost && same[slot].ps == ps && same[slot].frame == frame && seq - same[slot].seq < 256u &&
		!memcmp(same[slot].was, fhost, fr * 16u)) {
		n.fu_gpu = same[slot].gpu;
		n.fu_regs = same[slot].regs;
	} else if (fr && (ud = gxm_gpu_uniform_space(ps, 0, &n.fu_gpu, &skip, &total, &n.fu_regs)) != 0) {
		native_uniforms_gpu(s->fragment_uniforms, fr, ud, skip, total);
		if (fhost) {
			same[slot].ps = ps;
			same[slot].frame = frame;
			same[slot].seq = seq;
			same[slot].gpu = n.fu_gpu;
			same[slot].regs = n.fu_regs;
			memcpy(same[slot].was, fhost, fr * 16u);
		}
	} else
		native_uniforms(s->fragment_uniforms, fr, fu);
	if ((gxm_gpu_debug & 0x1000u) && !n.vu_gpu && gxm_gpu_frame() % 150u < 24u && d->vp.light_dir >= 0 && d->vp.light_color >= 0 &&
		d->vp.ambient >= 0 && (uint32_t)d->vp.ambient + 4u <= vr * 4u && (uint32_t)d->vp.light_color + 8u <= vr * 4u) {
		/* diagnostics: each lit model draw's lights (2 frames every 150) */
		const float *L = vu + d->vp.light_dir, *C = vu + d->vp.light_color, *A = vu + d->vp.ambient;
		xsdk_log_write("vita: lights: f %u vp %08X tex %08X n %u U %08X L0 %.3f %.3f %.3f L1 %.3f %.3f %.3f C0 %.3f %.3f %.3f "
			"C1 %.3f %.3f %.3f A %.3f %.3f %.3f", (unsigned)gxm_gpu_frame(), (unsigned)RD32(vp), (unsigned)s->textures[0][0],
			(unsigned)count, (unsigned)s->vertex_uniforms, L[0], L[1], L[2], L[4], L[5], L[6], C[0], C[1], C[2], C[4], C[5], C[6],
			A[0], A[1], A[2]);
	}
	if ((gxm_gpu_debug & 0x1000u) && d->vp.model && d->vp.light_dir >= 0 && count >= 1500u && s->vertex_uniforms) {
		/* diagnostics: each big lit model's lights and material, read from the game's block (once a program and texture) */
		static uint32_t seen[96][2];
		static unsigned nseen;
		uint32_t t0 = s->textures[0][0];
		bool known = false;
		for (unsigned k = 0; k < nseen && !known; ++k)
			known = seen[k][0] == RD32(vp) && seen[k][1] == t0;
		if (!known && nseen < 96u) {
			seen[nseen][0] = RD32(vp);
			seen[nseen][1] = t0;
			++nseen;
			uint32_t U = s->vertex_uniforms;
#define UF(o) ((o) >= 0 ? f32_of(RD32(U + (uint32_t)(o) * 4u)) : -9.f)
			int cf = L->color_at ? (int)at[L->color_at - 1u].format : -1;
			xsdk_log_write("vita: litdiag: vp %08X fp %016llX tex %08X fmt %08X size %08X n %u blend %08X col %d L0 %.2f %.2f %.2f "
				"C0 %.2f %.2f %.2f C1 %.2f %.2f %.2f A %.2f %.2f %.2f M %.2f %.2f %.2f %.2f E %.2f %.2f %.2f %.2f S %.2f %.2f %.2f %.2f",
				(unsigned)RD32(vp), (unsigned long long)gxp_hash(RD32(fp)), (unsigned)t0, (unsigned)s->textures[0][1], (unsigned)s->textures[0][2],
				(unsigned)count, (unsigned)d->blend_info, cf, UF(d->vp.light_dir), UF(d->vp.light_dir + 1), UF(d->vp.light_dir + 2),
				UF(d->vp.light_color), UF(d->vp.light_color + 1), UF(d->vp.light_color + 2), UF(d->vp.light_color + 4),
				UF(d->vp.light_color + 5), UF(d->vp.light_color + 6), UF(d->vp.ambient), UF(d->vp.ambient + 1), UF(d->vp.ambient + 2),
				UF(d->vp.material), UF(d->vp.material + 1), UF(d->vp.material + 2), UF(d->vp.material + 3), UF(d->vp.emissive),
				UF(d->vp.emissive + 1), UF(d->vp.emissive + 2), UF(d->vp.emissive + 3), UF(d->vp.specular), UF(d->vp.specular + 1),
				UF(d->vp.specular + 2), UF(d->vp.specular + 3));
#undef UF
			if (L->color_at && need > 2u) {
				const NativeAttr *ca = &at[L->color_at - 1u];
				char line[200];
				int len = 0;
				for (uint32_t k = 0; k < 6u; ++k) {
					uint32_t v = k * (need - 1u) / 5u, a = sbase[ca->stream] + v * sstride[ca->stream] + ca->offset;
					len += snprintf(line + len, sizeof line - (size_t)len, " |");
					for (uint32_t b = 0; b < ca->src_bytes && b < 8u; ++b)
						len += snprintf(line + len, sizeof line - (size_t)len, "%02X", gow_guest_range_valid(a + b, 1u) ? RD8(a + b) : 0u);
				}
				xsdk_log_write("vita: litdiag colours tex %08X (format %u, %u comps, offset %u stride %u):%s", (unsigned)t0,
					(unsigned)ca->format, (unsigned)ca->comps, (unsigned)ca->offset, (unsigned)sstride[ca->stream], line);
			}
		}
	}
	n.vu = vu;
	n.fu = fu;
	TEND(2);
	for (unsigned u = 0; u < 4u; ++u) {
		memcpy(n.tex[u], s->textures[u], sizeof n.tex[u]);
		n.palette[u] = s->texture_palette[u];
		n.clamp[u] = u == 0u ? d->clamp : false;
	}
	/* a solid mesh: in the world's pass, writing depth, its vertices opaque and no alpha test. Its texture's alpha is
	 * then gloss, not cover, if hardly any of it is near 0 (texture_of, gxm_gpu.c): blended by it, the battlefield showed
	 * through the gilt ring of the floor before the giant Ares (God of War I, Athens) */
	n.solid = d->blend && (d->blend_info & 0xFFFF0Fu) == 0x51110Fu && s->depth_write && L->plain && d->fp.alpha_test < 0 &&
		d->fp.fkind == 0 && vb->alpha_min > 0.95f && !(gxm_gpu_debug & 0x2000u);
	gpu_state(d, &n.st);
	/* (23 December, the console again: Colossus and walls still pale blue with the scene's lights) these draws write
	 * no depth: GoW's fog, a factor from the scene's depth drawn afterwards, then saw the sky behind them and covered
	 * them in the night's full blue. Made whole above, they write their depth as every solid model does (the PS2's
	 * bronze) */
	if (unlit && s->has_depth)
		n.st.depth_write = true;
	/* the game's own blend: its shaders write what GXM blends (gpu_state's turns are for the emulated shaders) */
	n.st.blend = d->blend;
	n.st.blend_info = d->blend_info;
	n.vp[0] = s->viewport_set ? s->vp_xs : (float)s->target_width * 0.5f;
	n.vp[1] = (s->viewport_set ? s->vp_xo : (float)s->target_width * 0.5f) + g_safe_dx;
	n.vp[2] = s->viewport_set ? s->vp_ys : -(float)s->target_height * 0.5f;
	n.vp[3] = (s->viewport_set ? s->vp_yo : (float)s->target_height * 0.5f) + g_safe_dy;
	bool vz = s->viewport_set && s->vp_zs != 0.f;
	n.vp[4] = vz ? s->vp_zs : 1.f;
	n.vp[5] = vz ? s->vp_zo : 0.f;
	if (g_soft_keep && n.vu_gpu && (n.fu_gpu || !fr) && g_nsoft_edges < sizeof g_soft_edges / sizeof g_soft_edges[0]) {
		struct SoftEdge *e = &g_soft_edges[g_nsoft_edges++];
		e->n = n;
		e->frame = frame;
		e->target = s->target;
		memcpy(e->ikey, ib->key, sizeof e->ikey);
		memcpy(e->vkey, vb->key, sizeof e->vkey);
		return true;
	}
	TSTART(7);
	bool drawn = gxm_gpu_draw_native(&n);
	TEND(7);
	if (drawn) {
		g_native_drawn++;
		g_native_total++;
		return true;
	}
	NATIVE_FAIL(99);
}
/* a small texture of white specks (snow): what its alpha covers is nearly white, and little of it (4% of the snow's) */
static bool white_specks(const uint32_t tex[4], uint32_t palette)
{
	static uint32_t px[128 * 128];
	uint32_t w = tex[2] & 0xFFFFu, h = tex[2] >> 16, core = 0, soft = 0, sum = 0, colour = 0;
	if (!w || !h || w > 128u || h > 128u || !gxm_soft_decode_texture(tex, palette, px))
		return false;
	for (uint32_t i = 0; i < w * h; ++i) {
		uint32_t a = px[i] >> 24, r = px[i] & 0xFFu, g = (px[i] >> 8) & 0xFFu, b = (px[i] >> 16) & 0xFFu;
		uint32_t lo = r < g ? (r < b ? r : b) : (g < b ? g : b), hi = r > g ? (r > b ? r : b) : (g > b ? g : b);
		if (a >= 192u) {
			++core;
			sum += lo;
			colour += hi - lo;
		} else if (a)
			++soft;
	}
	bool yes = core && sum / core >= 200u && colour / core <= 24u && core * 4u <= w * h;
	xsdk_log_write("vita: GXM: texture %08X (%ux%u) drawn with a cut alpha only: %u texels solid (light %u, colour %u), %u soft: %s",
		(unsigned)tex[0], (unsigned)w, (unsigned)h, (unsigned)core, (unsigned)(core ? sum / core : 0u),
		(unsigned)(core ? colour / core : 0u), (unsigned)soft, yes ? "soft edges added" : "left");
	return yes;
}

/* The PS2 drew a model's texels under its alpha test's reference too, only without their depth. The Vita's games draw them
 * in a second pass of the model's (depth LESS, not written; its fragment program discards alpha >= the reference), but for
 * some meshes they send the first alone: GoW II's snow outside Prometheus's mountain, whose flakes were cut at three
 * quarters of their alpha, hard white blobs in place of soft ones. For a texture whose first pass is never followed by a
 * second, the second is drawn here: the same mesh, the reference near 0, under the same depth test as the game's own */
static void native_soft_edge(DrawCtx *d, uint32_t vp, uint32_t fp, uint32_t primitive, uint32_t index_type, uint32_t indices,
	uint32_t count)
{
	static struct { uint32_t tex, alone, paired, used; bool asked, white; } seen[64];
	static int last = -1; /* the first pass just drawn, its second not seen yet */
	GxmSoftState *s = d->s;
	uint32_t tex = s->textures[0][0], frame = gxm_gpu_frame(), k = (tex >> 4 ^ tex >> 11) & 63u, old = k;
	if (!d->vp.model || d->vp.alpha_test < 0 || !s->vertex_uniforms || !d->blend || (d->blend_info & 0xFFFF0Fu) != 0x51110Fu)
		return;
	if (!s->depth_write) {
		if (last >= 0 && seen[last].tex == tex) {
			seen[last].alone = 0;
			seen[last].paired = frame | 1u;
			last = -1;
		}
		return;
	}
	uint32_t at = s->vertex_uniforms + (uint32_t)d->vp.alpha_test * 4u;
	if (d->fp.ftest != 1 || (int)(f32_of(RD32(at)) + 0.5f) != 6 || !(f32_of(RD32(at + 4u)) > 0.5f))
		return;
	if (last >= 0 && seen[last].alone < 100u)
		seen[last].alone++;
	/* its place, or the next free one, or among 8 the one not used the longest */
	for (uint32_t i = 0; i < 8u; ++i) {
		uint32_t j = (k + i) & 63u;
		if (seen[j].tex == tex || !seen[j].tex) {
			old = j;
			break;
		}
		if (frame - seen[j].used > frame - seen[old].used)
			old = j;
	}
	k = old;
	last = (int)k;
	seen[k].used = frame;
	if (seen[k].tex != tex || (seen[k].paired && (int32_t)(frame - seen[k].paired) > 600)) {
		seen[k].tex = tex;
		seen[k].alone = seen[k].paired = 0;
		seen[k].asked = false;
	}
	if (seen[k].alone < 2u || seen[k].paired || (gxm_gpu_debug & 0x2000u))
		return;
	/* snow only: the scenery's (two dozen textures before the giant Ares) would cost draws in the heavy scenes */
	if (!seen[k].asked) {
		seen[k].asked = true;
		seen[k].white = white_specks(s->textures[0], s->texture_palette[0]);
	}
	if (!seen[k].white)
		return;
	uint32_t func = s->depth_func, was, low = GOW_LE32(0x3C000000u); /* 1/128 */
	bool write = s->depth_write;
	memcpy(&was, G(at + 4u), 4);
	memcpy(G(at + 4u), &low, 4);
	s->depth_write = false;
	s->depth_func = 1u;
	g_soft_keep = true;
	native_draw(d, vp, fp, primitive, index_type, indices, count);
	g_soft_keep = false;
	s->depth_write = write;
	s->depth_func = func;
	memcpy(G(at + 4u), &was, 4);
}
#endif

/* the alpha test of a draw, the PS2's or its fragment program's own */
static void alpha_setup(DrawCtx *d)
{
	GxmSoftState *s = d->s;
	d->atest = 0;
	d->alpha_ref = d->fp.alpha_test >= 0 && s->fragment_uniforms
		? f32_of(RD32(s->fragment_uniforms + (uint32_t)d->fp.alpha_test * 4u)) : 0.f;
	if (d->fp.alpha_test >= 0 && (d->alpha_ref != d->alpha_ref || d->alpha_ref > 1.f))
		d->alpha_ref = 0.f;
	if (d->fp.alpha_test < 0 && d->vp.alpha_test >= 0 && s->vertex_uniforms) {
		/* GoW's vertex programs carry the PS2's alpha test (gps_alphatest) to the fragment program */
		float v[4];
		for (int k = 0; k < 4; ++k)
			v[k] = f32_of(RD32(s->vertex_uniforms + ((uint32_t)d->vp.alpha_test + (uint32_t)k) * 4u));
		static float seen[16][4];
		static int nseen;
		bool known = nseen >= 16;
		for (int i = 0; i < nseen && !known; ++i)
			known = !memcmp(seen[i], v, sizeof v);
		if (!known) {
			memcpy(seen[nseen++], v, sizeof v);
			xsdk_log_write("vita: GXM: gps_alphatest %.4f %.4f %.4f %.4f (vertex program %08X, blend %08X, depth write %d)",
				v[0], v[1], v[2], v[3], (unsigned)RD32(s->vertex_program), (unsigned)d->blend_info, s->depth_write);
		}
		/* x the PS2's test (ATST: 0 never, 1 always, 2 less, 3 lequal, 4 equal, 5 gequal, 6 greater, 7 notequal), y
		 * the reference: the passes it cuts (the fire around the blades, the ropes and nets of the scenery) were drawn
		 * whole without it. The shader discards alpha <= ref (greater); gequal a hair under; the rest are left. */
		int func = (int)(v[0] + 0.5f);
		float ref = v[1];
		if (d->fp.ftest && !(gxm_gpu_debug & 0x8000u) && ref == ref && ref >= 0.f && ref <= 1.f) {
			/* the fragment program tests itself, against y whatever x says (the Android port's translations): >= ref,
			 * or < ref (a model's second, translucent pass) */
			d->fp.alpha_test = 0;
			d->alpha_ref = ref;
			d->atest = d->fp.ftest;
		} else if (!(gxm_gpu_debug & 0x8000u) && ref == ref && ref > 0.f && ref < 1.f && (func == 5 || func == 6)) {
			d->fp.alpha_test = 0;
			d->alpha_ref = func == 5 ? ref - 1.f / 512.f : ref;
		}
	}
}

/* what the paths that work the vertices out themselves read of a draw: the alpha test's reference, the matrix (m; false
 * none) and the constant colour. A model drawn by the game's own shaders needs none of it: its uniforms go to the GPU */
static bool emulated_setup(DrawCtx *d, float m[16], float ucol[4])
{
	GxmSoftState *s = d->s;
	bool have = false;
	ucol[0] = ucol[1] = ucol[2] = ucol[3] = 1.f;
	if (d->vp.bones >= 0)
		memset(d->bonef, 0, sizeof d->bonef);
	alpha_setup(d);
	if (d->vp.matrix >= 0 && s->vertex_uniforms) {
		for (int k = 0; k < 16; ++k)
			m[k] = f32_of(RD32(s->vertex_uniforms + ((uint32_t)d->vp.matrix + (uint32_t)k) * 4u));
		have = true;
	}
	if (d->vp.color_uniform >= 0 && s->vertex_uniforms)
		for (int k = 0; k < 4; ++k)
			ucol[k] = f32_of(RD32(s->vertex_uniforms + ((uint32_t)d->vp.color_uniform + (uint32_t)k) * 4u));

	/* a fragment program's constant colour (the menu's clear and fade quads take theirs from gps_vColor) or alpha
	 * multiplies what the vertices bring; fragment uniform buffers hold f32 here */
	if (d->fp.frag_color >= 0 && s->fragment_uniforms)
		for (int k = 0; k < 4; ++k)
			ucol[k] *= f32_of(RD32(s->fragment_uniforms + ((uint32_t)d->fp.frag_color + (uint32_t)k) * 4u));
	if (d->fp.frag_alpha >= 0 && s->fragment_uniforms)
		ucol[3] *= f32_of(RD32(s->fragment_uniforms + (uint32_t)d->fp.frag_alpha * 4u));
	/* (21 December, the user: "the time's green filter doesn't show in God of War II") the Amulet of the Fates' filter is
	 * three passes: the picture into a 192x128 surface, that over the picture in the filter's colour, and the picture
	 * over itself through a wavy mesh. As their programs have it (the translations in shaders_x360.pack's sources):
	 *  - g_ColorScale (x, y): the four channels times mix(x, y, alpha), and the picture's alpha is 1 by then. Read as a
	 *    colour, the two words after it were its blue and alpha: -1, no blue and no alpha (the bloom's too, which came
	 *    out yellow);
	 *  - g_ColorMod: blended ONE, 1 - SA, its colour times its own alpha;
	 *  - g_Parameters: the vertex colour doubled, alpha times x. Taken as it was it darkened the picture by a quarter */
	if (d->blend && d->blend_info == 0x1919330Eu && d->fp.nparams == 0 && !d->fp.textured && d->vp.color_uniform < 0) {
		/* ApplyShadow: a tenth of white off the picture, where the destination's alpha is 0 (the characters write 1:
		 * the ground takes the shadow, they don't) */
		ucol[0] = ucol[1] = ucol[2] = 0.1f;
	}
	if (d->vp.post == 4 && have) { /* the volume's own matrix, before the projection */
		float t[16], pr[16];
		memcpy(pr, m, sizeof pr);
		for (int k = 0; k < 16; ++k)
			t[k] = f32_of(RD32(s->vertex_uniforms + ((uint32_t)d->vp.post_reg + (uint32_t)k) * 4u));
		for (int r = 0; r < 4; ++r)
			for (int k = 0; k < 4; ++k)
				m[r * 4 + k] = t[r * 4] * pr[k] + t[r * 4 + 1] * pr[4 + k] + t[r * 4 + 2] * pr[8 + k] + t[r * 4 + 3] * pr[12 + k];
	} else if (d->vp.post && s->vertex_uniforms) {
		float c[4];
		for (int k = 0; k < 4; ++k)
			c[k] = f32_of(RD32(s->vertex_uniforms + ((uint32_t)d->vp.post_reg + (uint32_t)k) * 4u));
		if (d->vp.post == 1) {
			ucol[0] = ucol[1] = ucol[2] = ucol[3] = c[1];
		} else if (d->vp.post == 2) {
			for (int k = 0; k < 3; ++k)
				ucol[k] = c[k] * c[3];
			ucol[3] = c[3];
		} else {
			ucol[0] = ucol[1] = ucol[2] = 2.f;
			ucol[3] = 2.f * c[0];
		}
		static unsigned said;
		static float last[4];
		if (said < 24u && (fabsf(last[d->vp.post] - c[0] - c[1] - c[3]) > 0.3f)) {
			said++;
			last[d->vp.post] = c[0] + c[1] + c[3];
			xsdk_log_write("vita: GXM: %s %.2f %.2f %.2f %.2f", d->vp.post == 1 ? "g_ColorScale" : d->vp.post == 2 ? "g_ColorMod" :
				"g_Parameters", c[0], c[1], c[2], c[3]);
		}
	}
	return have;
}

/* every bone matrix the emulated paths know (16) */
__attribute__((unused)) static void bones_setup(DrawCtx *d)
{
	if (d->vp.bones < 0 || !d->s->vertex_uniforms)
		return;
	uint32_t B = d->s->vertex_uniforms + (uint32_t)d->vp.bones * 4u;
	for (int b = 0; b < 16; ++b)
		for (int k = 0; k < 16; ++k)
			d->bonef[b][k] = f32_of(RD32(B + (uint32_t)(b * 16 + k) * 4u));
}

static void gxm_soft_draw_body(GxmSoftState *s, uint32_t primitive, uint32_t index_type, uint32_t indices, uint32_t count)
{
#ifdef GOW_GPU
	TSTART(0);
#endif
	if (!s->target || !s->vertex_program || !s->fragment_program || !count)
		return;
	if (s->target_stride == 0 || s->target_width == 0)
		return;
	DrawCtx d;
	memset(&d, 0, offsetof(DrawCtx, vp));
	d.s = s;
	uint32_t vp = s->vertex_program, fp = s->fragment_program;
	uint32_t vgxp = RD32(vp), fgxp = RD32(fp);
	inspect_cached(vgxp, &d.vp, false);
	inspect_cached(fgxp, &d.fp, true);
	if (d.fp.yuv[0] && d.fp.yuv[1] && d.fp.yuv[2])
		gow_movie_fill(s->textures[0], s->textures[1], s->textures[2]); /* a converted movie's frame (movie.c) */
	{
		/* each program pair once: what the rasterizer made of it */
		/* (each new pair logged once: a hash set; the list searched from its start at every change of programs, ~1000
		 * a frame in fights, cost the draw path time for a log line) */
		static uint32_t seen[2048][2], last[2], used;
		bool known = last[0] == vgxp && last[1] == fgxp;
		uint32_t at = ((vgxp >> 4) * 2654435761u ^ (fgxp >> 4) * 40503u) & 2047u;
		for (uint32_t k = 0; k < 2048u && !known; ++k, at = (at + 1u) & 2047u) {
			if (!seen[at][0])
				break;
			if (seen[at][0] == vgxp && seen[at][1] == fgxp)
				known = true;
		}
		known = known || used >= 1536u; /* (full enough: no more logging) */
		last[0] = vgxp;
		last[1] = fgxp;
		if (!known) {
			seen[at][0] = vgxp;
			seen[at][1] = fgxp;
			++used;
			char names[512];
			size_t n = 0;
			uint32_t progs[2] = {RD32(vp), RD32(fp)};
			for (int pi = 0; pi < 2; ++pi) {
				uint32_t gxp = progs[pi];
				if (!gxp || RD32(gxp) != 0x00505847u)
					continue;
				uint32_t cnt = RD32(gxp + 0x24), base = gxp + 0x28 + RD32(gxp + 0x28);
				n += (size_t)snprintf(names + n, sizeof names - n, pi ? " | FP:" : "VP:");
				for (uint32_t i = 0; i < cnt && n < sizeof names - 40; ++i) {
					char nm[48];
					param_name(base + 16u * i, nm, sizeof nm);
					n += (size_t)snprintf(names + n, sizeof names - n, " %s(c%u r%u)", nm,
						(unsigned)(RD16(base + 16u * i + 4) & 15u), (unsigned)RD32(base + 16u * i + 12));
				}
			}
			/* each program's FNV-1a 64 of its binary: the name of its translation in the Android port's shader cache */
			uint64_t fh[2] = {0, 0};
			for (int pi = 0; pi < 2; ++pi) {
				uint32_t gxp = progs[pi];
				if (!gxp || RD32(gxp) != 0x00505847u)
					continue;
				uint64_t h = 0xCBF29CE484222325ull;
				for (uint32_t i = 0, size = RD32(gxp + 8); i < size && i < (1u << 20); ++i)
					h = (h ^ RD8(gxp + i)) * 0x100000001B3ull;
				fh[pi] = h;
			}
			xsdk_log_write("vita: GXM program pair %08X/%08X spv %016llx/%016llx blend %08X:%s", (unsigned)progs[0],
				(unsigned)progs[1], (unsigned long long)fh[0], (unsigned long long)fh[1], (unsigned)RD32(fp + 4), names);
		}
	}
	/* skinned models need their bone matrices applied by the vertex program: the software path can't, and drew them
	 * as screen-sized garbage at seconds a frame. They wait for the GPU path; 2D (menus, text, HUD) is drawn. */
#ifdef GOW_GXM_TRACE
	if (d.vp.skinned) {
		static int dumped;
		if (dumped < 400 && s->vertex_uniforms && (dumped++ % 100) == 0) {
			uint32_t gxp = vgxp, n = RD32(gxp + 0x24), base = gxp + 0x28 + RD32(gxp + 0x28);
			for (uint32_t i = 0; i < n; ++i) {
				char nm[48];
				param_name(base + 16u * i, nm, sizeof nm);
				fprintf(stderr, "  param %s cat %u type %u comps %u array %u res %u\n", nm, RD16(base + 16u * i + 4) & 15u,
					(RD16(base + 16u * i + 4) >> 4) & 15u, (RD16(base + 16u * i + 4) >> 8) & 15u, RD32(base + 16u * i + 8),
					RD32(base + 16u * i + 12));
			}
			uint32_t na = RD32(vp + 4), ns = RD32(vp + 8);
			for (uint32_t i = 0; i < na; ++i) {
				uint32_t a = vp + 16 + i * 8u;
				fprintf(stderr, "  attr stream %u off %u fmt %u comps %u reg %u\n", RD16(a), RD16(a + 2), RD8(a + 4), RD8(a + 5), RD16(a + 6));
			}
			for (uint32_t i = 0; i < ns; ++i)
				fprintf(stderr, "  stream %u stride %u\n", i, RD16(vp + 16 + 16u * 8u + i * 4u));
			uint32_t idx0 = index_type == 0x01000000u ? RD32(indices) : RD16(indices);
			uint32_t stride = RD16(vp + 16 + 16u * 8u);
			fprintf(stderr, "  vertex %u bytes:", idx0);
			for (uint32_t k = 0; k < stride && k < 48; ++k)
				fprintf(stderr, " %02x", RD8(s->streams[0] + idx0 * stride + k));
			for (uint32_t v = 0; v < 6 && ns > 1; ++v) {
				uint32_t iv = index_type == 0x01000000u ? RD32(indices + v * 4u) : RD16(indices + v * 2u);
				uint32_t st1 = RD16(vp + 16 + 16u * 8u + 4u);
				fprintf(stderr, "\n  v%u pos w %.3f s1:", iv, f32_of(RD32(s->streams[0] + iv * stride + 12)));
				for (uint32_t k = 0; k < st1; ++k)
					fprintf(stderr, " %02x", RD8(s->streams[1] + iv * st1 + k));
			}
			fprintf(stderr, "\n  uniforms:");
			for (uint32_t k = 0; k < 24 + 48; ++k)
				fprintf(stderr, "%s%.3f", k % 4 ? " " : " | ", f32_of(RD32(s->vertex_uniforms + k * 4u)));
			fprintf(stderr, "\n");
		}
	}
#endif
	ST(st_skip[0] += 0);
	if (d.vp.skinned && d.vp.bones < 0) {
		ST(st_skip[0]++);
		return;
	}
	/* GoW's fog composite reads the scene's depth as a texture (format 0x15000000), which isn't emulated: drawn
	 * from a white depth it covered the whole scene (Kratos included) in fog colour. Left out until it is. */
#ifdef GOW_SOFT_UI
	bool fog_only = (d.fp.fog && !fog_layer(&d)) || (d.vp.fog_params >= 0 && !fog_pass(&d)); /* (logged, not drawn) */
	if (!fog_only)
#endif
	if (d.fp.fog && !fog_layer(&d)) {
		ST(st_skip[1]++);
		return;
	}
	/* a draw reading the scene's depth as a texture (format 0x15000000: soft particles and the like) isn't emulated;
	 * drawn with a white texture it left white blobs */
#ifdef GOW_SOFT_UI
	if (!fog_only)
#endif
	if (d.fp.textured && (s->textures[0][1] & 0xFF000000u) == 0x15000000u && !fog_pass(&d)) {
		ST(st_skip[1]++);
		return;
	}
	/* GoW's stencil shadows: volumes into the stencil (ShadowVolume, colour mask none), then a screen pass that takes 0.1
	 * of the picture's light where the stencil was marked (ApplyShadow, reverse subtract). Without the stencil that pass
	 * darkened the whole screen (the first level came out black), and both were left out until 21 December: no shadow of
	 * Kratos or of an enemy on the ground. The CPU's path has no stencil still */
	const bool stencil = !(gxm_gpu_debug & 0x100000u) && GPU_ON() && s->has_depth && ((s->stencil[0] & 0xFFFFu) != 7u || (s->two_sided && (s->stencil[1] & 0xFFFFu) != 7u));
	{
		uint32_t bi = RD32(fp + 4), cfn = (bi >> 8) & 15u;
		if (RD32(fp + 8) && (cfn == 2u || cfn == 3u) && d.fp.nparams == 0 && !stencil) {
			ST(st_skip[1]++);
			return;
		}
	}
	d.blend_info = RD32(fp + 4);
	/* the colour write mask (low bits of the blend info, when the program has one): none means a depth/stencil-only
	 * draw, which paints nothing */
	/* the fragment program turned off (the visibility tests: small quads at a light, the lens flare's, that paint
	 * nothing; drawn, they were white spots in the middle of the screen): the same as no colour at all */
	if (s->fp_disabled) {
		static unsigned said;
		if (said++ < 4u)
			xsdk_log_write("vita: GXM: a draw with the fragment program off (%u indices): depth only, no colour", (unsigned)count);
		if (!(GPU_ON() ? s->has_depth : s->depth && s->depth_w) || (!s->depth_write && !stencil)) {
			ST(st_skip[2]++);
			return;
		}
		d.depth_only = true;
	}
	if (RD32(fp + 8) && (d.blend_info & 0xFu) == 0) {
		if (!(GPU_ON() ? s->has_depth : s->depth && s->depth_w) || (!s->depth_write && !stencil)) {
			ST(st_skip[2]++);
			return;
		}
		d.depth_only = true;
	}
	if (stencil) {
		static uint32_t told[40];
		static unsigned n;
		const uint32_t key = s->stencil[0] * 31u ^ d.blend_info * 7u ^ (uint32_t)s->two_sided;
		unsigned k = 0;
		while (k < n && told[k] != key)
			++k;
		if (k == n && n < 40u) {
			told[n++] = key;
			xsdk_log_write("vita: GXM: a draw with the stencil: %u indices, blend %08X on %d, front %08X (%u) back %08X (%u), two sides %d, "
				"depth %u write %d, cull %u, matrix %d transform %d, frame %u", (unsigned)count, (unsigned)d.blend_info, (int)(RD32(fp + 8) != 0),
				(unsigned)s->stencil[0], s->stencil_ref[0], (unsigned)s->stencil[1], s->stencil_ref[1], s->two_sided,
				(unsigned)s->depth_func, s->depth_write, (unsigned)s->cull, d.vp.matrix, d.vp.post == 4 ? d.vp.post_reg : -1,
				(unsigned)gxm_gpu_frame());
		}
	}
	d.blend = RD32(fp + 8) != 0;
#ifdef GOW_GXM_TRACE
	if (getenv("GOW_NO_RASTER") && getenv("GOW_NO_DECODE"))
		return; /* host profiling: the game and the HLE alone */
#endif
	if (d.fp.textured) {
		d.rgba = GPU_ON() ? 0 : decoded(s->textures[0], s->texture_palette[0]);
		d.tw = s->textures[0][2] & 0xFFFFu;
		d.th = s->textures[0][2] >> 16;
		d.clamp = ((s->textures[0][3] >> 16) & 4u) != 0;
		if (!d.tw || !d.th)
			d.rgba = 0;
	}
	/* add, src ONE, dst ZERO for colour and alpha, all four channels written: a plain write. Not with fewer channels:
	 * the paths without blending write all four, and GoW II's SkyboxBloom, which writes only the alpha of its small
	 * surface (the sky's mask), then painted that surface white and Upsample the whole screen with it */
	if (d.blend && (d.blend_info & 0xFFFFFF00u) == 0x01011100u && (d.blend_info & 0xFu) == 0xFu)
		d.blend = false;
	/* a model of any size but a prompt's (replace_button_icon): nothing here looks at its vertices, and the game's own
	 * shaders draw it (else it's set up below, before the other paths) */
	bool later = GPU_ON() && d.vp.model && count > 288u && !gxm_gpu_debug && !g_debug_value;
	/* nor is a smaller one that can't be a prompt (the counts replace_floating_circle takes, and what replace_button_icon
	 * looks at: a model without bone numbers): its matrix, colour and 16 bone matrices (256 floats) were read for nothing,
	 * at each of the many small pieces of a fight's enemies. Its alpha test is still told (native_draw's solid meshes) */
	const bool small = GPU_ON() && d.vp.model && count <= 288u && !gxm_gpu_debug && !g_debug_value && count != 144u &&
		count != 276u && count != 279u && !(d.vp.skinned && d.vp.bone_idx_reg < 0);
	const int alpha_test = d.fp.alpha_test; /* (as the program has it: alpha_setup sets it) */
	(void)alpha_test;
	if (small) {
		later = true;
		alpha_setup(&d);
	}
	float m[16], ucol[4] = {1, 1, 1, 1};
	const float *mp = later ? 0 : emulated_setup(&d, m, ucol) ? m : 0;
	bool u32 = index_type == 0x01000000u;
	(void)u32; /* the trace build's */
#ifdef GOW_GXM_TRACE
	{
		static uint32_t nd;
		if (++nd % 1356u == 0) {
			fprintf(stderr, "stats/1356 draws: tris %llu, px flat %llu sprite %llu generic %llu, decode %llu px %.0f ms, skipped: no bones %llu fog %llu mask0 %llu\n",
				(unsigned long long)st_tri_drawn, (unsigned long long)st_px[0], (unsigned long long)st_px[1],
				(unsigned long long)st_px[2], (unsigned long long)g_decode_px, g_decode_ns / 1e6,
				(unsigned long long)st_skip[0], (unsigned long long)st_skip[1], (unsigned long long)st_skip[2]);
			st_skip[0] = st_skip[1] = st_skip[2] = 0;
			g_decode_px = g_decode_ns = 0;
			st_tri_drawn = st_px[0] = st_px[1] = st_px[2] = 0;
		}
	}
#endif
	g_safe_dx = g_safe_dy = 0.f; /* set again by safe_area for this draw */
	if (++g_vgen == 0) {
		memset(g_vstamp, 0, sizeof g_vstamp);
		g_vgen = 1;
	}
	/* on the GPU, a large draw reads only the bones its vertices use (gpu_mesh); the CPU's paths read them all */
	if (d.vp.bones >= 0 && s->vertex_uniforms && !small && (!GPU_ON() || count <= 96u || count == 288u || count == 204u ||
		count == 207u || count == 228u || count == 144u || count == 276u || count == 279u ||
		(count == 147u && !d.vp.model))) { /* (the circle's layers: replace_qte, replace_floating_circle; replace_key_pair's plate) */
		uint32_t B = s->vertex_uniforms + (uint32_t)d.vp.bones * 4u;
		for (int b = 0; b < 16; ++b)
			for (int k = 0; k < 16; ++k)
				d.bonef[b][k] = f32_of(RD32(B + (uint32_t)(b * 16 + k) * 4u));
	}
#ifdef GOW_GXM_TRACE
	if (getenv("GOW_SKIP_COUNT") && count == (uint32_t)atoi(getenv("GOW_SKIP_COUNT")))
		return;
#endif
#if defined(GOW_SOFT_UI) && !defined(GOW_GPU)
	g_ui_s = s;
	ui_piece(&d, vp, index_type, indices, count, mp, ucol);
	if (fog_only) {
		if (d.vp.fog_params >= 0)
			xsdk_log_write("draw # fogparams %f %f %f %f", f32_of(RD32(s->vertex_uniforms + (uint32_t)d.vp.fog_params * 4u)),
				f32_of(RD32(s->vertex_uniforms + (uint32_t)d.vp.fog_params * 4u + 4u)),
				f32_of(RD32(s->vertex_uniforms + (uint32_t)d.vp.fog_params * 4u + 8u)),
				f32_of(RD32(s->vertex_uniforms + (uint32_t)d.vp.fog_params * 4u + 12u)));
		return;
	}
#endif
	safe_area(&d, vp, index_type, indices, count, mp, ucol);
#if defined(GOW_SOFT_UI) && !defined(GOW_GPU)
	if (d.vp.skinned && !d.vp.model && d.vp.bone_idx_reg < 0 && ui_test_files()) { /* moved up: worked out again */
		g_safe_dy = -120.f;
		++g_vgen;
	}
	if (!g_ui_raw)
#endif
	{
#ifdef UI_XBOX
		if (UI_ON() && controls_screen(&d, vp, index_type, indices, count, mp, ucol))
			return;
		if (UI_ON() && replace_stick_pair(&d, vp, index_type, indices, count, mp, ucol))
			return;
		if (UI_ON() && replace_key_pair(&d, vp, index_type, indices, count, mp, ucol))
			return;
		if (UI_ON() && replace_key_icon(&d, vp, index_type, indices, count, mp, ucol))
			return;
		if (UI_ON() && replace_header_label(&d, vp, index_type, indices, count, mp, ucol))
			return;
		if (UI_ON() && replace_header_ball(&d, vp, index_type, indices, count, mp, ucol))
			return;
#endif
#ifdef UI_XBOX
		if (UI_ON() && replace_floating_circle(&d, vp, index_type, indices, count, mp, ucol))
			return;
		if (g_floating.n && d.vp.skinned && !d.vp.model && d.vp.bone_idx_reg < 0)
			floating_emit(s); /* the HUD begins */
#endif
		if (replace_button_icon(&d, vp, index_type, indices, count, mp, ucol))
			return;
	}
	if (!later)
		ui_dump(&d, vp, index_type, indices, count, mp, ucol);
#ifdef GOW_GXM_TRACE
	{
		/* triangles by vertex program, per frame: where the work is */
		static struct { uint32_t vp, draws, tris, prim; int skinned, bones, blend; } tab[256];
		static uint32_t last_frame, frames;
		uint32_t tris = (primitive >> 26) == 0 ? count / 3u : count > 2 ? count - 2u : 0u;
		int k = 0;
		while (k < 255 && tab[k].vp && tab[k].vp != vgxp)
			++k;
		tab[k].vp = vgxp;
		tab[k].draws++;
		tab[k].tris += tris;
		tab[k].prim = primitive >> 26;
		tab[k].skinned = d.vp.skinned;
		tab[k].bones = d.vp.bones;
		tab[k].blend = d.blend;
		if (g_frame != last_frame) {
			last_frame = g_frame;
			if (++frames % 60u == 0) {
				uint64_t all = 0, alld = 0;
				for (int i = 0; i < 256 && tab[i].vp; ++i)
					all += tab[i].tris, alld += tab[i].draws;
				fprintf(stderr, "tris/frame %.0f draws/frame %.0f (frame %u)\n", all / 60.0, alld / 60.0, (unsigned)g_frame);
				for (int n = 0; n < 10; ++n) {
					int best = -1;
					for (int i = 0; i < 256 && tab[i].vp; ++i)
						if (tab[i].tris && (best < 0 || tab[i].tris > tab[best].tris))
							best = i;
					if (best < 0)
						break;
					fprintf(stderr, "  vp %08X prim %u skinned %d bones %d blend %d: %.0f tris %.1f draws\n", (unsigned)tab[best].vp,
						(unsigned)tab[best].prim, tab[best].skinned, tab[best].bones, tab[best].blend, tab[best].tris / 60.0,
						tab[best].draws / 60.0);
					tab[best].tris = 0;
				}
				memset(tab, 0, sizeof tab);
			}
		}
	}
#endif
#ifdef GOW_GXM_TRACE
	{
		/* host profiling: no drawing at all, as on the console where the GPU draws */
		static int no_raster = -1;
		if (no_raster < 0)
			no_raster = getenv("GOW_NO_RASTER") != 0;
		if (no_raster)
			return;
	}
#endif
#ifdef GOW_GPU
	if (GPU_ON()) {
		if (g_timed)
			g_t_ns[6] += (tns() - t_0) * TIMED_EVERY;
		gpu_debug_update();
		if (later && (gxm_gpu_debug || g_debug_value)) {
			d.fp.alpha_test = alpha_test;
			mp = emulated_setup(&d, m, ucol) ? m : 0;
			if (small)
				bones_setup(&d);
			later = false;
		}
		if (g_debug_value == 0xFFFFFFFFu) {
			/* diagnostics (FFFFFFFF, every switch bit being taken): nothing drawn, how fast the game runs without the
			 * draws' cost */
			TEND(0);
			return;
		}
		if ((gxm_gpu_debug & 0x1000u) && gxm_gpu_frame() % 150u == 0u) {
			/* diagnostics: every draw of the frame */
			static uint32_t lf, nl;
			if (lf != gxm_gpu_frame()) {
				lf = gxm_gpu_frame();
				nl = 0;
			}
			if (nl++ < 800u) {
				float lx = 1e9f, ly = 1e9f, hx = -1e9f, hy = -1e9f;
				bool u32i = index_type == 0x01000000u;
				for (uint32_t i = 0; i < count && i < 64u; ++i) {
					Vtx tv;
					uint32_t ix = u32i ? RD32(indices + i * 4u) : RD16(indices + i * 2u);
					if (vertex(&d, vp, ix, mp, ucol, &tv)) {
						lx = fminf(lx, tv.x); hx = fmaxf(hx, tv.x); ly = fminf(ly, tv.y); hy = fmaxf(hy, tv.y);
					}
				}
				xsdk_log_write("vita: draw: f %u #%u vgxp %08X tex %d %08X h %08X %ux%u n %u prim %u blend %08X/%d ucol %.2f %.2f %.2f %.2f box %.0f,%.0f-%.0f,%.0f tgt %08X depth %u/%d/%d vz %.4f %.4f",
					(unsigned)gxm_gpu_frame(), (unsigned)nl, (unsigned)RD32(vp), d.fp.textured, (unsigned)s->textures[0][0],
					d.fp.textured ? (unsigned)gxm_soft_texture_hash(s->textures[0], s->texture_palette[0]) : 0u,
					(unsigned)(s->textures[0][2] & 0xFFFFu), (unsigned)(s->textures[0][2] >> 16), (unsigned)count,
					(unsigned)(primitive >> 26), (unsigned)d.blend_info, d.blend, ucol[0], ucol[1], ucol[2], ucol[3], lx, ly, hx,
					hy, (unsigned)s->target, (unsigned)s->depth_func, s->depth_write, s->has_depth, s->vp_zs, s->vp_zo);
			}
		}
		if ((gxm_gpu_debug & 0x800u) && d.fp.textured && gxm_gpu_frame() % 150u == 0u) {
			/* diagnostics: the frame's large textures and where they land (finding a screen's art) */
			static uint32_t logged_frame, n_logged;
			if (logged_frame != gxm_gpu_frame()) {
				logged_frame = gxm_gpu_frame();
				n_logged = 0;
			}
			uint32_t tw = s->textures[0][2] & 0xFFFFu, th = s->textures[0][2] >> 16;
			if (tw * th >= 64u * 64u && n_logged < 300u) {
				float lx = 1e9f, ly = 1e9f, hx = -1e9f, hy = -1e9f;
				bool u32i = index_type == 0x01000000u;
				for (uint32_t i = 0; i < count && i < 12u; ++i) {
					Vtx tv;
					uint32_t ix = u32i ? RD32(indices + i * 4u) : RD16(indices + i * 2u);
					if (vertex(&d, vp, ix, mp, ucol, &tv)) {
						lx = fminf(lx, tv.x); hx = fmaxf(hx, tv.x); ly = fminf(ly, tv.y); hy = fmaxf(hy, tv.y);
					}
				}
				if (count > 6u || hx - lx > 40.f || hy - ly > 40.f) {
				++n_logged;
				xsdk_log_write("vita: tex draw: frame %u tex %08X hash %08X fmt %08X %ux%u count %u vgxp %08X model %d box %.0f,%.0f-%.0f,%.0f target %08X",
					(unsigned)gxm_gpu_frame(), (unsigned)s->textures[0][0],
					(unsigned)gxm_soft_texture_hash(s->textures[0], s->texture_palette[0]), (unsigned)s->textures[0][1], (unsigned)tw,
					(unsigned)th, (unsigned)count, (unsigned)RD32(vp), d.vp.model, lx, ly, hx, hy, (unsigned)s->target);
				}
			}
		}
		if (gxm_gpu_debug & 0xF8u) {
			uint32_t cs = (d.blend_info >> 16) & 15u, cd = (d.blend_info >> 20) & 15u;
			bool add = d.blend && cs == 1u && cd == 1u;
			if (((gxm_gpu_debug & 8u) && add) || ((gxm_gpu_debug & 16u) && add && d.vp.model) ||
				((gxm_gpu_debug & 32u) && d.blend && cd == 5u && !s->depth_write) ||
				((gxm_gpu_debug & 128u) && d.blend && !add && cd != 5u)) {
				TEND(0);
				return;
			}
		}
		if (gxm_gpu_debug & 0x4000u) {
			uint32_t cs = (d.blend_info >> 16) & 15u, cd = (d.blend_info >> 20) & 15u;
			if (d.blend && d.vp.model && s->depth_write && cs == 1u && cd == 5u) {
				TEND(0);
				return;
			}
		}
		if ((gxm_gpu_debug & 0x20000000u) && d.vp.model && !d.vp.vcolor_x2 && d.vp.light_dir >= 0) {
			/* diagnostics: lit models without vertex colour left out */
			TEND(0);
			return;
		}
		if ((gxm_gpu_debug & 0x2000000u) && d.vp.model && (count == 366u || count == 420u || count == 924u)) {
			/* diagnostics: the menu Kratos's small face pieces left out */
			TEND(0);
			return;
		}
		if ((gxm_gpu_debug & 0x1000000u) && d.vp.model && d.atest == 2) {
			/* diagnostics: a model's second (translucent) pass left out */
			TEND(0);
			return;
		}
		if ((gxm_gpu_debug & 0x4000000u) && d.vp.model && d.atest != 2) {
			/* diagnostics: a model's first pass left out */
			TEND(0);
			return;
		}
		if ((gxm_gpu_debug & 0x400000u) && d.vp.model && d.blend && (d.blend_info >> 24) != 0u) {
			/* diagnostics: a model's passes blending alpha too (the menu's second Kratos) left out */
			TEND(0);
			return;
		}
		if ((gxm_gpu_debug & 0x800000u) && d.vp.model && count >= 300u) {
			static uint32_t said;
			if (said++ < 60u)
				xsdk_log_write("vita: GXM: model draw vp %08X blend %08X depth func %u write %d test %d count %u cull %u tex %08X",
					(unsigned)RD32(vp), (unsigned)d.blend_info, (unsigned)s->depth_func, s->depth_write, s->has_depth,
					(unsigned)count, (unsigned)s->cull, (unsigned)s->textures[0][0]);
		}
		if ((gxm_gpu_debug & 4u) && s->depth_func == 1u && !s->depth_write) {
			TEND(0);
			return;
		}
		/* small draws that aren't models (the letters of text, a quad each; icons, the HUD) go the CPU-transform way:
		 * on X360 Mobile, drawn through the mesh program, the last of a scene's letters came and went from frame to
		 * frame (the menu's text flickered), and through this path they stay; their few vertices cost nothing */
		/* not a Bink movie frame: its three planes are packed on the mesh path (the CPU-transform one sampled the
		 * luma plane alone, and the movies came out magenta) */
		bool movie = d.fp.yuv[0] && d.fp.yuv[1] && d.fp.yuv[2] && d.fp.yuv[3];
		bool small2d = !d.vp.model && count <= 64u && !movie && !(gxm_gpu_debug & 0x400u);
		/* the game's own shaders for every draw but the movie's and the small 2D ones (letters, icons: their own way
		 * below); fog's and the others reading a render target fall back by themselves (gxm_gpu_draw_native) */
		/* the first of the see-through layers (they leave the alpha alone) or of the screen passes: the soft edges first */
		if (g_nsoft_edges && !s->depth_write && s->depth_func != 1u && (!d.vp.model || (d.blend_info & 0xFu) == 0xEu))
			soft_edges_draw(s->target);
		/* GoW's dust (the earth the giant Ares throws, God of War): its program keeps the PS2's colours, near black, and
		 * premultiplies them by an alpha / 128; through it the clouds stacked into a black blob (the user: "Ares throwing
		 * earth that is black"). Drawn the CPU-transform way, alpha / 255 as the other programs, a light dust */
		bool dust = !d.vp.model && d.blend && (d.blend_info & 0xFFFFFF00u) == 0x51511100u &&
			gxp_hash(RD32(fp)) == 0xf7c4de9b203956c9ull;
		/* (23 December, the user: blotches in the Hydra fights) BlurParticle (BlurParticle.psp2fx TEXTURE=1;TCC=0;TFX=1,
		 * the water splashes', the blows' and the heat's distortion): its program reads the very surface being drawn at
		 * the screen position it works out. The big batches are left out by gxm_gpu_draw_native; the small ones (64
		 * indices and fewer) went the CPU-transform way, whose plain program reads the sprite's own uv: the whole screen
		 * squeezed into each sprite, blotches over the fight. Left out alike (the distortion missing, nothing else) */
		if (d.blend && !d.vp.model) {
			uint64_t fh = gxp_hash(RD32(fp));
			if (fh == 0x0cf90cab6921c344ull || fh == 0xf0311e7f6a746706ull) {
				TEND(0);
				return;
			}
		}
		if (!movie && !small2d && !dust && native_draw(&d, vp, fp, primitive, index_type, indices, count)) {
			native_soft_edge(&d, vp, fp, primitive, index_type, indices, count);
			TEND(0);
			return;
		}
		if (later) {
			d.fp.alpha_test = alpha_test;
			mp = emulated_setup(&d, m, ucol) ? m : 0;
			if (small)
				bones_setup(&d);
		}
		bool on_gpu = !(gxm_gpu_debug & 2u) && !small2d && gpu_mesh(&d, vp, primitive, index_type, indices, count, mp, ucol);
		if (!on_gpu && d.vp.model && !small2d) {
			static unsigned said;
			if (said++ < 40u)
				xsdk_log_write("vita: GXM: model draw on the CPU path: vp %08X count %u prim %u frame %u", (unsigned)RD32(vp),
					(unsigned)count, (unsigned)(primitive >> 26), (unsigned)g_frame);
		}
		if (!on_gpu) {
			TSTART(5);
			if (d.vp.bones >= 0 && s->vertex_uniforms && count > 96u) {
				uint32_t B = s->vertex_uniforms + (uint32_t)d.vp.bones * 4u;
				for (int b = 0; b < 16; ++b)
					for (int k = 0; k < 16; ++k)
						d.bonef[b][k] = f32_of(RD32(B + (uint32_t)(b * 16 + k) * 4u));
			}
			gpu_submit(&d, vp, primitive, index_type, indices, count, mp, ucol);
			TEND(5);
		}
		TEND(0);
		return;
	}
#endif
#ifdef GOW_GXM_TRACE
	{
		static int traced, seen_draws;
		static int from = -1;
		if (from < 0)
			from = getenv("GOW_TRACE_FROM") ? atoi(getenv("GOW_TRACE_FROM")) : 0;
		bool hit = true;
		float lx = 1e9f, ly = 1e9f, hx = -1e9f, hy = -1e9f;
		if (getenv("GOW_TRACE_AT")) {
			int tx = 0, ty = 0;
			sscanf(getenv("GOW_TRACE_AT"), "%d,%d", &tx, &ty);
			for (uint32_t i = 0; i < count && i < 4096; ++i) {
				Vtx tv;
				uint32_t ix = u32 ? RD32(indices + i * 4u) : RD16(indices + i * 2u);
				if (vertex_compute(&d, vp, ix, mp, ucol, &tv)) {
					lx = fminf(lx, tv.x); hx = fmaxf(hx, tv.x); ly = fminf(ly, tv.y); hy = fmaxf(hy, tv.y);
				}
			}
			if (tx < 0)
				hit = (hx - lx) < 40.f && (hy - ly) < 40.f && hx > lx && count <= 600;
			else
			hit = lx <= tx && tx <= hx && ly <= ty && ty <= hy && count < 3000 && !(lx < 5.f && hx > 700.f);
		}
		if (getenv("GOW_TRACE_TEX")) {
			char want[16];
			snprintf(want, sizeof want, "%08X", (unsigned)s->textures[0][0]);
			static int nt;
			if (strstr(getenv("GOW_TRACE_TEX"), want) && nt++ < 60) {
				float bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f, z0 = 1e9f, z1 = -1e9f, wmin = 1e9f;
				int ok = 0;
				for (uint32_t i = 0; i < count; ++i) {
					Vtx tv;
					uint32_t ix = u32 ? RD32(indices + i * 4u) : RD16(indices + i * 2u);
					if (!vertex_compute(&d, vp, ix, mp, ucol, &tv))
						continue;
					ok++;
					bx0 = fminf(bx0, tv.x); bx1 = fmaxf(bx1, tv.x); by0 = fminf(by0, tv.y); by1 = fmaxf(by1, tv.y);
					z0 = fminf(z0, tv.z); z1 = fmaxf(z1, tv.z); wmin = fminf(wmin, tv.w);
				}
				fprintf(stderr, "tex %s draw#%u vp %08X count %u ok %d box %.0f,%.0f-%.0f,%.0f z %.4f..%.4f wmin %.2f dfunc %u dwrite %d depth %ux%u vpz %.3f %.3f blend %08X/%d ucol %.2f %.2f %.2f %.2f\n",
					want, (unsigned)seen_draws, (unsigned)vgxp, (unsigned)count, ok, bx0, by0, bx1, by1, z0, z1, wmin,
					(unsigned)s->depth_func, s->depth_write, (unsigned)s->depth_w, (unsigned)s->depth_h, s->vp_zo, s->vp_zs,
					(unsigned)RD32(fp + 4), (int)RD32(fp + 8), ucol[0], ucol[1], ucol[2], ucol[3]);
			}
		}
		if (getenv("GOW_DUMP_GXP")) {
			/* a program's .gxp to a file, once (its size at +8) */
			char want[16];
			snprintf(want, sizeof want, "%08X", (unsigned)vgxp);
			static char done[4096];
			for (int pass = 0; pass < 2; ++pass) {
			uint32_t g = pass ? fgxp : vgxp;
			snprintf(want, sizeof want, "%08X", (unsigned)g);
			if (strstr(getenv("GOW_DUMP_GXP"), want) && !strstr(done, want) && strlen(done) < 4000) {
				strcat(done, want);
				uint32_t size = RD32(g + 8);
				char path[64];
				snprintf(path, sizeof path, "gxp_%s.bin", want);
				FILE *f = fopen(path, "wb");
				for (uint32_t i = 0; f && i < size && i < 65536u; ++i)
					fputc(RD8(g + i), f);
				if (f)
					fclose(f);
			}
			}
		}
		static int icons;
		if (hit && getenv("GOW_TRACE_AT") && d.vp.color_uniform >= 0 && s->vertex_uniforms && icons++ < 20000) {
			fprintf(stderr, "icon draw frame %u streams %08X idx %08X vu %08X at %.0f,%.0f size %.0fx%.0f vp %08X count %u tex %08X %ux%u matcol %.3f %.3f %.3f %.3f ucol %.3f %.3f %.3f %.3f\n",
				(unsigned)g_frame, (unsigned)s->streams[0], (unsigned)indices, (unsigned)s->vertex_uniforms,
				lx, ly, hx - lx, hy - ly, (unsigned)vgxp, (unsigned)count, (unsigned)s->textures[0][0],
				(unsigned)(s->textures[0][2] & 0xFFFFu), (unsigned)(s->textures[0][2] >> 16),
				f32_of(RD32(s->vertex_uniforms + (uint32_t)d.vp.color_uniform * 4u)),
				f32_of(RD32(s->vertex_uniforms + (uint32_t)d.vp.color_uniform * 4u + 4)),
				f32_of(RD32(s->vertex_uniforms + (uint32_t)d.vp.color_uniform * 4u + 8)),
				f32_of(RD32(s->vertex_uniforms + (uint32_t)d.vp.color_uniform * 4u + 12)), ucol[0], ucol[1], ucol[2], ucol[3]);
		}
		static int from_frame = -1;
		if (from_frame < 0)
			from_frame = getenv("GOW_TRACE_FRAME") ? atoi(getenv("GOW_TRACE_FRAME")) : 0;
		if (hit && (int)g_frame >= from_frame && ++seen_draws > from && traced < 400) {
			traced++;
			Vtx tv;
			fprintf(stderr, "dfunc %u dwrite %d hasdepth %d cull %u vpset %d zs %.3f zo %.3f ",
				(unsigned)s->depth_func, s->depth_write, s->has_depth || s->depth, (unsigned)s->cull, s->viewport_set,
				s->vp_zs, s->vp_zo);
			fprintf(stderr, "draw vp %08X fp %08X blend %08X/%u prim %u count %u tex %08X fmt %08X %ux%u flags %X stride %u target %08X %ux%u\n",
				(unsigned)vgxp, (unsigned)fgxp, (unsigned)d.blend_info, (unsigned)d.blend,
				(unsigned)(primitive >> 26), (unsigned)count, (unsigned)s->textures[0][0], (unsigned)s->textures[0][1],
				(unsigned)(s->textures[0][2] & 0xFFFFu), (unsigned)(s->textures[0][2] >> 16),
				(unsigned)(s->textures[0][3] >> 16), (unsigned)(s->textures[0][3] & 0xFFFFu), (unsigned)s->target,
				(unsigned)s->target_width, (unsigned)s->target_height);
			uint32_t nv_trace = getenv("GOW_TRACE_NV") ? (uint32_t)atoi(getenv("GOW_TRACE_NV")) : 6u;
			for (uint32_t i = 0; i < count && i < nv_trace; ++i) {
				uint32_t ix = u32 ? RD32(indices + i * 4u) : RD16(indices + i * 2u);
				if (vertex(&d, vp, ix, mp, ucol, &tv))
					fprintf(stderr, "  v%u: %.1f %.1f w %.2f uv %.3f %.3f col %.3f %.3f %.3f %.3f\n", (unsigned)ix, tv.x, tv.y,
						tv.w, tv.u, tv.v, tv.r, tv.g, tv.b, tv.a);
			}
		}
	}
#endif
#define IDX(i) (u32 ? RD32(indices + (i) * 4u) : RD16(indices + (i) * 2u))
#ifdef GOW_GXM_TRACE
	uint32_t probe_before = 0, probe_addr = 0;
	if (getenv("GOW_PROBE") && (!getenv("GOW_TRACE_FRAME") || (int)g_frame >= atoi(getenv("GOW_TRACE_FRAME")))) {
		int px = 0, py = 0;
		sscanf(getenv("GOW_PROBE"), "%d,%d", &px, &py);
		if ((uint32_t)px < s->target_width && (uint32_t)py < s->target_height) {
			probe_addr = s->target + ((uint32_t)py * s->target_stride + (uint32_t)px) * 4u;
			probe_before = RD32(probe_addr);
		}
	}
#endif
	raster_all(&d, vp, primitive, index_type, indices, count, mp, ucol);
#ifdef GOW_GXM_TRACE
	if (probe_addr) {
		uint32_t after = RD32(probe_addr);
		if (after != probe_before && (after & 0xFF) > 230 && ((after >> 8) & 0xFF) > 230 && ((after >> 16) & 0xFF) > 230) {
			static int n;
			if (n < 30 && vgxp == 0x139FA5E0u) {
				for (uint32_t i = 0; i < 6; ++i) {
					Vtx tv;
					uint32_t ix = index_type == 0x01000000u ? RD32(indices + i * 4u) : RD16(indices + i * 2u);
					if (vertex_compute(&d, vp, ix, mp, ucol, &tv))
						fprintf(stderr, "  vtx col %.3f %.3f %.3f %.3f\n", tv.r, tv.g, tv.b, tv.a);
				}
			}
			if (n++ < 30)
				fprintf(stderr, "probe white by vp %08X fp %08X blend %08X count %u tex %08X fmt %08X %ux%u textured %d rgba %p ucol %.2f %.2f %.2f %.2f frame %u\n",
					(unsigned)vgxp, (unsigned)fgxp, (unsigned)d.blend_info, (unsigned)count, (unsigned)s->textures[0][0],
					(unsigned)s->textures[0][1], (unsigned)(s->textures[0][2] & 0xFFFF), (unsigned)(s->textures[0][2] >> 16),
					d.fp.textured, (void *)d.rgba, ucol[0], ucol[1], ucol[2], ucol[3], (unsigned)g_frame);
		}
	}
#endif
#undef IDX
}

/* ---- hitches: a draw that held the Render thread over 8 ms, said with what took its time (shaders loaded or patched
 * for a layout, textures decoded and uploaded, vertices converted); the first 60, then one in 20 ---- */
#ifdef GOW_GPU
void gxm_gpu_hitch_counters(uint64_t out[11]);
#endif
void gxm_soft_draw(GxmSoftState *s, uint32_t primitive, uint32_t index_type, uint32_t indices, uint32_t count)
{
#ifdef GOW_GPU
	uint64_t c0[11], t0 = tns(), rb0 = g_rb_bytes;
	gxm_gpu_hitch_counters(c0);
	static unsigned turn;
	g_timed = ++turn % TIMED_EVERY == 0u;
#endif
	gxm_soft_draw_body(s, primitive, index_type, indices, count);
#ifdef GOW_GPU
	uint64_t dt = tns() - t0;
	if (dt > 8000000u) {
		static unsigned n;
		if (n++ < 60u || n % 20u == 0u) {
			uint64_t c1[11];
			gxm_gpu_hitch_counters(c1);
			uint64_t rb = g_rb_bytes >= rb0 ? g_rb_bytes - rb0 : 0u;
			xsdk_log_write("gow: hitch: a draw took %.1f ms (frame %u, %u indices, vp %08X tex %08X %ux%u): shaders %.1f ms (%u), "
				"textures %.1f ms (%u: decode %.1f, HD %.1f, mips %.1f, upload %.1f), GPU waits %.1f ms, pool %.1f ms, lock %.1f ms, vertices converted %u KB", (double)dt / 1e6, (unsigned)gxm_gpu_frame(), (unsigned)count,
				s->vertex_program ? (unsigned)RD32(s->vertex_program) : 0u, (unsigned)s->textures[0][0],
				(unsigned)(s->textures[0][2] & 0xFFFFu), (unsigned)(s->textures[0][2] >> 16), (double)(c1[0] - c0[0]) / 1e6,
				(unsigned)(c1[1] - c0[1]), (double)(c1[2] - c0[2]) / 1e6, (unsigned)(c1[3] - c0[3]), (double)(c1[4] - c0[4]) / 1e6,
				(double)(c1[5] - c0[5]) / 1e6, (double)(c1[6] - c0[6]) / 1e6, (double)(c1[7] - c0[7]) / 1e6,
				(double)(c1[8] - c0[8]) / 1e6, (double)(c1[9] - c0[9]) / 1e6, (double)(c1[10] - c0[10]) / 1e6, (unsigned)(rb / 1024u));
		}
	}
#endif
}
