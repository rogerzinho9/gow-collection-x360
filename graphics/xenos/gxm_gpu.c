#include "gxm_gpu.h"

#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>

#include "gow_collection_shaders.h"
#include "xsdk/gpu.h"
#include "xsdk/log.h"
#include "xsdk/present.h"
#include "xsdk/shader.h"
#include "xsdk/texture.h"
#include "xsdk/thread.h"

/* ---- the lock: the game's threads draw, the platform's thread presented before the game did ---- */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_ready, g_active;
static uint32_t g_display_w, g_display_h;
static uint32_t g_frame = 1; /* presented frames */
#include <time.h>
static inline uint64_t now_ns(void) { return gow_clock_ns(); }
/* where the time goes: draws (ring writes and state), waits on the ring, texture uploads, presenting */
static uint64_t g_ns_draw, g_ns_ring_wait, g_ns_upload, g_ns_present, g_uploads, g_tris;
/* never reset (gxm_soft.c's hitch notes take differences): shader loads and layouts, texture uploads */
static uint64_t g_hitch_shader_ns, g_hitch_shaders, g_hitch_upload_ns, g_hitch_uploads;
static uint64_t g_hitch_lock_ns; /* time waited for the lock (another thread held it) */
static uint64_t g_hitch_tx[4]; /* a texture's time by step: decode, HD pack lookup, colours and mip levels, upload */
static uint64_t g_hitch_wait_ns, g_hitch_pool_ns; /* waits for the GPU; room made in the pool */
void gxm_gpu_hitch_counters(uint64_t out[11])
{
	out[10] = g_hitch_lock_ns;
	out[8] = g_hitch_wait_ns;
	out[9] = g_hitch_pool_ns;
	for (int k = 0; k < 4; ++k)
		out[4 + k] = g_hitch_tx[k];
	out[0] = g_hitch_shader_ns;
	out[1] = g_hitch_shaders;
	out[2] = g_hitch_upload_ns;
	out[3] = g_hitch_uploads;
}
static uint32_t g_msaa;
static NTSTATUS gpu_wait_timed(uint32_t fence, uint32_t ms)
{
	uint64_t t0 = now_ns();
	NTSTATUS st = xsdk_gpu_wait(fence, ms);
	g_hitch_wait_ns += now_ns() - t0;
	/* the GPU not done after a second with the anti-aliasing on: off for the rest of the session (the console froze
	 * loading a God of War II save with the first build that had it; a hang there now costs a second, not the game) */
	if (!NT_SUCCESS(st) && g_msaa > 1u) {
		g_msaa = 1u;
		xsdk_log_write("gow: GPU: the GPU didn't finish in %u ms with anti-aliasing on: anti-aliasing off", (unsigned)ms);
	}
	return st;
}

void gxm_gpu_lock(void)
{
	if (pthread_mutex_trylock(&g_lock) == 0)
		return;
	uint64_t t0 = now_ns();
	pthread_mutex_lock(&g_lock);
	g_hitch_lock_ns += now_ns() - t0;
}
void gxm_gpu_unlock(void) { pthread_mutex_unlock(&g_lock); }
bool gxm_gpu_stop(void)
{
	for (unsigned ms = 0; ms < 3000u; ++ms) {
		if (pthread_mutex_trylock(&g_lock) == 0)
			return true;
		xsdk_thread_sleep(1);
	}
	return false;
}
bool gxm_gpu_active(void) { return __atomic_load_n(&g_active, __ATOMIC_ACQUIRE); }
bool gxm_gpu_ready(void) { return g_ready; }

/* GPU memory is written with volatile 32-bit stores only (xsdk docs/PITFALLS.md) */
static inline uint32_t bits_of(float f)
{
	uint32_t u;
	memcpy(&u, &f, 4);
	return u;
}

/* ---- the ring of vertices, indices and uniform blocks: chunks, each fenced before it's written again ---- */
/* 16 MB: the busiest screen (the Power-Up menu, ~550 draws) takes ~110 KB a frame of vertices, and GoW II's combat up
 * to ~2 MB of uniform blocks; the console leaves a title 480 MB */
enum { RING_CHUNK = 1u << 20, RING_CHUNKS = 16, RING_BYTES = RING_CHUNK * RING_CHUNKS };
/* uniform blocks loaded by the GPU this period (gxm_gpu_uniform_space); uniform_cpu.txt beside the XEX turns it off */
static uint32_t g_uniform_loads;
static int g_uniform_off;
static volatile uint32_t *g_ring;
static uint32_t g_ring_gpu, g_ring_chunk, g_ring_used, g_chunk_fence[RING_CHUNKS]; /* the chunk written, its bytes taken */

/* bytes (multiple of 4, at most a chunk) of the ring, never across a chunk's end; NULL if the GPU didn't catch up */
static volatile uint32_t *ring_alloc(uint32_t bytes, uint32_t *gpu_address)
{
	bytes = (bytes + 63u) & ~63u;
	if (bytes > RING_CHUNK)
		return 0;
	/* (the chunk is kept, not worked out from a position: a chunk filled to its last byte put the position on the next
	 * one's start, which was then written without its fence, and after the last chunk past the ring altogether, over
	 * the GPU memory behind it, the fence going into other variables: minutes into a game, X360 Mobile and console) */
	if (g_ring_used + bytes > RING_CHUNK) {
		/* the next chunk: what was queued in this one is fenced; the next is written once the GPU passed its fence */
		g_chunk_fence[g_ring_chunk] = xsdk_gpu_fence();
		g_ring_chunk = (g_ring_chunk + 1u) % RING_CHUNKS;
		g_ring_used = 0;
		uint32_t fence = g_chunk_fence[g_ring_chunk];
		if (fence && !xsdk_gpu_fence_done(fence)) {
			uint64_t t0 = now_ns();
			NTSTATUS status = gpu_wait_timed(fence, 2000);
			g_ns_ring_wait += now_ns() - t0;
			if (!NT_SUCCESS(status)) {
				xsdk_log_write("gow: GPU: the vertex ring's wait failed: 0x%08X", (unsigned)status);
				g_ring_used = RING_CHUNK; /* still the GPU's: not written */
				return 0;
			}
		}
		g_chunk_fence[g_ring_chunk] = 0;
	}
	uint32_t at = g_ring_chunk * RING_CHUNK + g_ring_used;
	*gpu_address = g_ring_gpu + at;
	g_ring_used += bytes;
	return g_ring + at / 4u;
}

/* ---- the shaders and fixed states ---- */
static XsdkShader g_vs, g_ps, g_vs_mesh, g_ps_yuv, g_ps_fog, g_ps_present, g_ps_yuvp, g_ps_fxaa;
static bool g_have_fxaa;
static bool g_have_yuvp;
static bool g_have_present;
static XsdkRasterState g_raster[3]; /* cull none, clockwise, counter-clockwise (on screen) */
static XsdkSamplerState g_sampler[4]; /* wrap, clamp; point and clamped (the depth); the font's (sharper) */
/* (21 December, the console's photo of a dialogue: its letters, 18x11 on screen from the 512 font, were sampled a
 * level too small, soft and smeared) the font pack's texture, sampled from a finer level */
static uint32_t g_font_addr;
static XsdkDepthStencilState g_depth[2][8][2]; /* test, func, write */
static XsdkTexture g_white;
static XsdkTexture g_buttons[5];
static XsdkTexture g_controls_tex; /* the controls screen (tools/make_xbox_ui.py) */
static bool g_have_controls;
static XsdkTexture g_lang_tex; /* the language screen (tools/make_xbox_ui.py) */
static bool g_have_lang;
static XsdkTexture g_keys[2]; /* LB, RB */
static bool g_have_keys;
static XsdkTexture g_triggers[4]; /* LT, RT, LS, RS */
static bool g_have_triggers;
static XsdkTexture g_names[2]; /* the names LT, RT */
static bool g_have_names;
static XsdkTexture g_returns[3]; /* "= Collection Menu" in the three languages */
static bool g_have_returns;
static bool g_have_buttons;

static const XsdkVertexElement g_layout[] = {
	{.usage = XSDK_USAGE_POSITION, .format = XSDK_VERTEX_FLOAT4, .offset_bytes = 0},
	{.usage = XSDK_USAGE_COLOR, .format = XSDK_VERTEX_UBYTE4N, .offset_bytes = 16},
	{.usage = XSDK_USAGE_TEXCOORD, .format = XSDK_VERTEX_FLOAT2, .offset_bytes = 20},
};
enum { VERTEX_BYTES = 28 };
static const XsdkVertexElement g_mesh_layout[] = {
	{.usage = XSDK_USAGE_POSITION, .format = XSDK_VERTEX_FLOAT4, .offset_bytes = 0},
	{.usage = XSDK_USAGE_COLOR, .format = XSDK_VERTEX_HALF4, .offset_bytes = 16},
	{.usage = XSDK_USAGE_TEXCOORD, .format = XSDK_VERTEX_FLOAT2, .offset_bytes = 24},
	{.usage = XSDK_USAGE_TEXCOORD, .usage_index = 1, .format = XSDK_VERTEX_UBYTE4, .offset_bytes = 32},
	{.usage = XSDK_USAGE_TEXCOORD, .usage_index = 2, .format = XSDK_VERTEX_BYTE4N, .offset_bytes = 36},
};

/* ---- the texture pool: one block of GPU memory, in 4 KiB pages ---- */
enum { PAGE = 4096u, MAX_EXTENTS = 4096, MAX_PENDING = 4096 };
/* frames before memory the GPU read is used again (30 changed nothing on X360 Mobile: the menu's patches stayed) */
enum { REUSE_FRAMES = 3u };
static volatile uint32_t *g_pool;
static uint32_t g_pool_gpu;
static uint32_t g_pool_bytes;
static struct {
	uint32_t off, size;
} g_free[MAX_EXTENTS];
static int g_free_n;
static struct {
	uint32_t off, size, frame;
} g_pending[MAX_PENDING];
static int g_pending_n;

static void pool_release(uint32_t off, uint32_t size)
{
	int i = 0;
	while (i < g_free_n && g_free[i].off < off)
		++i;
	/* merge with the extents before and after */
	if (i > 0 && g_free[i - 1].off + g_free[i - 1].size == off) {
		g_free[i - 1].size += size;
		if (i < g_free_n && off + size == g_free[i].off) {
			g_free[i - 1].size += g_free[i].size;
			memmove(&g_free[i], &g_free[i + 1], (size_t)(g_free_n - i - 1) * sizeof g_free[0]);
			--g_free_n;
		}
		return;
	}
	if (i < g_free_n && off + size == g_free[i].off) {
		g_free[i].off = off;
		g_free[i].size += size;
		return;
	}
	if (g_free_n >= MAX_EXTENTS)
		return; /* lost: the pool is too fragmented to track */
	memmove(&g_free[i + 1], &g_free[i], (size_t)(g_free_n - i) * sizeof g_free[0]);
	g_free[i].off = off;
	g_free[i].size = size;
	++g_free_n;
}

/* memory the GPU may still read (drawn in the last frames): free once those frames are shown */
static void pool_free_later(uint32_t off, uint32_t size)
{
	if (g_pending_n >= MAX_PENDING) {
		gpu_wait_timed(xsdk_gpu_fence(), 1000);
		for (int i = 0; i < g_pending_n; ++i)
			pool_release(g_pending[i].off, g_pending[i].size);
		g_pending_n = 0;
	}
	g_pending[g_pending_n].off = off;
	g_pending[g_pending_n].size = size;
	g_pending[g_pending_n].frame = g_frame;
	++g_pending_n;
}

static void pool_collect(bool all)
{
	int k = 0;
	for (int i = 0; i < g_pending_n; ++i) {
		if (all || g_pending[i].frame + REUSE_FRAMES <= g_frame)
			pool_release(g_pending[i].off, g_pending[i].size);
		else
			g_pending[k++] = g_pending[i];
	}
	g_pending_n = k;
}

static bool pool_alloc(uint32_t size, uint32_t *off)
{
	size = (size + PAGE - 1u) & ~(PAGE - 1u);
	for (int i = 0; i < g_free_n; ++i)
		if (g_free[i].size >= size) {
			*off = g_free[i].off;
			g_free[i].off += size;
			g_free[i].size -= size;
			if (!g_free[i].size) {
				memmove(&g_free[i], &g_free[i + 1], (size_t)(g_free_n - i - 1) * sizeof g_free[0]);
				--g_free_n;
			}
			return true;
		}
	return false;
}

/* ---- textures the game loads: decoded by gxm_soft.c, uploaded once, checked once a frame ---- */
enum { TEX_SETS = 512, TEX_WAYS = 8 };
typedef struct {
	uint32_t key[5];
	XsdkTexture tex;
	uint32_t off, size;
	uint32_t hash, checked, used;
	/* a texture found unchanged 32 frames in a row is looked at an eighth a frame (gxm_soft_texture_part): each eighth's
	 * hash, taken beside a whole look; parts: which are there; parts_of: the hash they belong to */
	uint32_t part[8], parts_of;
	uint8_t parts, calm;
	uint32_t rewrites; /* times found changed: a texture rewritten often (a movie's, a render's) gets no mip levels */
	bool live;
} GpuTex;
static GpuTex g_tex[TEX_SETS][TEX_WAYS];

static uint32_t key_hash(const uint32_t k[5])
{
	uint32_t h = 2166136261u;
	for (int i = 0; i < 5; ++i)
		h = (h ^ k[i]) * 16777619u;
	return h ^ (h >> 15);
}

static void tex_drop(GpuTex *t)
{
	if (t->live) {
		pool_free_later(t->off, t->size);
		if (t->tex.address == g_font_addr)
			g_font_addr = 0;
	}
	t->live = false;
}

enum { BUF_SETS = 1024, BUF_WAYS = 4 };
static GxmGpuBuf g_buf[BUF_SETS][BUF_WAYS] __attribute__((aligned(128))); /* (two to a cache line) */
_Static_assert(sizeof(void *) != 4u || sizeof(GxmGpuBuf) == 64u, "two buffers to a cache line");

static void buf_drop(GxmGpuBuf *b)
{
	if (b->live && !b->ring)
		pool_free_later(b->gpu - g_pool_gpu, (b->bytes + PAGE - 1u) & ~(PAGE - 1u));
	b->live = false;
}

/* the least recently used texture or buffer not drawn in the last frames goes, to make room */
static bool tex_evict_one_aged(uint32_t age);
static bool tex_evict_one(void) { return tex_evict_one_aged(REUSE_FRAMES); }
/* the least recently used texture or buffer not drawn in the last age frames let go */
static bool tex_evict_one_aged(uint32_t age)
{
	GpuTex *lru = 0;
	for (int s = 0; s < TEX_SETS; ++s)
		for (int w = 0; w < TEX_WAYS; ++w) {
			GpuTex *t = &g_tex[s][w];
			if (t->live && t->used + age <= g_frame && (!lru || t->used < lru->used))
				lru = t;
		}
	GxmGpuBuf *blru = 0;
	for (int s = 0; s < BUF_SETS; ++s)
		for (int w = 0; w < BUF_WAYS; ++w) {
			GxmGpuBuf *b = &g_buf[s][w];
			if (b->live && b->used + age <= g_frame && (!blru || b->used < blru->used))
				blru = b;
		}
	if (blru && (!lru || blru->used < lru->used)) {
		buf_drop(blru);
		return true;
	}
	if (!lru)
		return false;
	tex_drop(lru);
	return true;
}

/* everything not drawn in the last age frames let go in one pass, its memory free at once (the GPU finished with it
 * long ago: no wait): the pool filled in fights and each item then went one by one, each with a pass over the tables
 * and the last ones with a wait for the GPU between them, a frame of 100-400 ms */
static uint32_t evict_older_than(uint32_t age)
{
	if (g_frame < age)
		return 0;
	uint32_t n = 0;
	for (int s = 0; s < TEX_SETS; ++s)
		for (int w = 0; w < TEX_WAYS; ++w) {
			GpuTex *t = &g_tex[s][w];
			if (t->live && t->used + age <= g_frame) {
				pool_release(t->off, t->size);
				t->live = false;
				++n;
			}
		}
	for (int s = 0; s < BUF_SETS; ++s)
		for (int w = 0; w < BUF_WAYS; ++w) {
			GxmGpuBuf *b = &g_buf[s][w];
			if (b->live && b->used + age <= g_frame) {
				if (!b->ring)
					pool_release(b->gpu - g_pool_gpu, (b->bytes + PAGE - 1u) & ~(PAGE - 1u));
				b->live = false;
				++n;
			}
		}
	return n;
}

/* a slice of the textures and buffers each frame: when the pool is getting full, those not drawn for two seconds let
 * go a few at a time, so that it seldom fills in play (filling made one long stall of 100-200 ms) */
static void pool_trim_step(void)
{
	static uint32_t cursor, free_bytes, counted;
	if (g_frame - counted >= 8u || !counted) {
		uint64_t f = 0;
		for (int i = 0; i < g_free_n; ++i)
			f += g_free[i].size;
		free_bytes = (uint32_t)f;
		counted = g_frame;
	}
	if (free_bytes >= g_pool_bytes / 4u || g_frame < 60u)
		return;
	enum { SLICE = 256 };
	const uint32_t age = 60u, ntex = TEX_SETS * TEX_WAYS, nall = ntex + BUF_SETS * BUF_WAYS;
	for (int k = 0; k < SLICE; ++k, cursor = (cursor + 1u) % nall) {
		if (cursor < ntex) {
			GpuTex *t = &g_tex[cursor / TEX_WAYS][cursor % TEX_WAYS];
			if (t->live && t->used + age <= g_frame) {
				pool_release(t->off, t->size);
				t->live = false;
				free_bytes += t->size;
			}
		} else {
			uint32_t j = cursor - ntex;
			GxmGpuBuf *b = &g_buf[j / BUF_WAYS][j % BUF_WAYS];
			if (b->live && b->used + age <= g_frame) {
				uint32_t sz = (b->bytes + PAGE - 1u) & ~(PAGE - 1u);
				if (!b->ring) {
					pool_release(b->gpu - g_pool_gpu, sz);
					free_bytes += sz;
				}
				b->live = false;
			}
		}
	}
}

/* pool memory, making room as textures do; false: none even after waiting for the GPU */
static bool pool_get_slow(uint32_t bytes, uint32_t *off);
static bool pool_get(uint32_t bytes, uint32_t *off)
{
	if (pool_alloc(bytes, off))
		return true;
	uint64_t t0 = now_ns();
	bool got = pool_get_slow(bytes, off);
	g_hitch_pool_ns += now_ns() - t0;
	return got;
}
static bool pool_get_slow(uint32_t bytes, uint32_t *off)
{
	bool got = false;
	if (!got) {
		/* first what hasn't been drawn for ~3 seconds, all at once; then the same for a second */
		/* (one pass each: letting go one at a time scanned every texture for each, 100-200 ms in a fight) */
		static const uint32_t ages[] = {90u, 30u, 10u, REUSE_FRAMES + 1u};
		uint32_t n = 0;
		for (unsigned a = 0; a < sizeof ages / sizeof ages[0] && !got; ++a) {
			n += evict_older_than(ages[a]);
			got = pool_alloc(bytes, off);
		}
		static unsigned said;
		if (n && said++ < 20u)
			xsdk_log_write("gow: GPU: pool full for %u bytes: %u textures and buffers not drawn lately let go (%s)",
				(unsigned)bytes, (unsigned)n, got ? "room made" : "not enough");
	}
	while (!got && tex_evict_one()) {
		pool_collect(false);
		got = pool_alloc(bytes, off);
	}
	if (!got) {
		gpu_wait_timed(xsdk_gpu_fence(), 1000);
		pool_collect(true);
		got = pool_alloc(bytes, off);
		while (!got && tex_evict_one()) {
			pool_collect(true);
			got = pool_alloc(bytes, off);
		}
		/* still none: what wasn't drawn this frame goes too (the GPU has finished with it after the wait), then the
		 * free memory is waited for again */
		if (!got) {
			static unsigned said;
			if (said++ < 20u)
				xsdk_log_write("gow: GPU: pool full for %u bytes: letting go of what the last frame drew", (unsigned)bytes);
		}
		while (!got) {
			/* 16 at a time between waits (one a wait: as many waits as items) */
			unsigned k = 0;
			while (k < 16u && tex_evict_one_aged(1u))
				++k;
			if (!k)
				break;
			gpu_wait_timed(xsdk_gpu_fence(), 1000);
			pool_collect(true);
			got = pool_alloc(bytes, off);
		}
	}
	return got;
}

static uint32_t *g_upload;
static uint32_t g_upload_texels;

/* set around a texture_of call for a Bink frame: its chroma planes (the texture is the three planes packed) */
static const uint32_t *g_yuv_cr, *g_yuv_cb;
static const float *g_yuv_k; /* its constants to decode the frame to colours on the CPU (unused: 0, packed planes;
                              * the GPU combines them, see shaders/gxm_yuv.frag) */

static uint32_t tex_hash_of(const uint32_t tex[4], uint32_t palette)
{
	uint32_t h = gxm_soft_texture_hash(tex, palette);
	if (g_yuv_cr)
		h ^= gxm_soft_texture_hash(g_yuv_cr, 0) * 31u ^ gxm_soft_texture_hash(g_yuv_cb, 0) * 7u;
	return h;
}

/* whether a texture in use is as it was made; *hash: the whole sample's, when it was read */
static bool texture_calm(GpuTex *t, const uint32_t tex[4], uint32_t palette, uint32_t *hash)
{
	const uint32_t p = g_frame & 7u, bit = 1u << p;
	if (t->parts_of != t->hash) { /* made again since */
		t->parts_of = t->hash;
		t->parts = t->calm = 0;
	}
	const bool eighths = t->calm >= 32u && !g_yuv_cr;
	uint32_t part = 0;
	if (eighths) {
		part = gxm_soft_texture_part(tex, palette, p);
		if (part && (t->parts & bit) && t->part[p] == part)
			return true;
	}
	*hash = tex_hash_of(tex, palette);
	if (*hash != t->hash)
		return false;
	if (part && (t->parts & bit)) /* (the eighth changed and the whole didn't: written between the two looks) */
		t->parts = t->calm = 0;
	else if (part) {
		t->part[p] = part;
		t->parts |= (uint8_t)bit;
	} else if (t->calm < 32u)
		++t->calm;
	return true;
}

/* the next texture_of's is a solid mesh's (GxmGpuNative.solid): its alpha, when hardly a texel of it is near transparent,
 * is gloss and becomes 1 in a copy of its own. (Not for DXT1, whose alpha is cover or nothing) */
static bool g_tex_solid;
enum { SOLID_KEY = 0x534F4C44u, SOLID_LOW = 24 };
/* a DXT5 texture's blocks (the HD textures') made opaque */
static void dxt5_solid(uint8_t *p, size_t blocks)
{
	for (; blocks--; p += 16) {
		p[0] = p[1] = 255u;
		memset(p + 2, 0, 6);
	}
}

/* ---- textures made on a thread of their own ----
 * A new texture's decoding, colours and mip levels took the drawing thread 5-45 ms (a 512x512 one ~23 ms): a frame
 * dropped whenever an enemy, an effect or a room came in, and a texture the game rewrites (streamed) cost it again each
 * time. Those of 128x128 and up are made on another hardware thread instead; the drawing thread only uploads the
 * finished levels (1-2 ms). Until then a rewritten texture is drawn as it was, a new one's draws are left out (a frame
 * or two). sync_textures.txt beside the XEX makes them all here, as before. */
enum { TEX_JOBS = 12, TEX_JOB_TEXELS = 128u * 128u, TEX_JOB_MAX_BYTES = 24u << 20 };
typedef struct {
	int state; /* 0 free, 1 waiting, 2 being made, 3 made, 4 failed */
	uint32_t key[5], tex[4], palette, hash, w, h, levels, asked;
	bool solid, gloss;
	uint32_t *rgba; /* the levels one after another, 0xAARRGGBB */
	size_t bytes;
} TexJob;
static TexJob g_jobs[TEX_JOBS];
static pthread_mutex_t g_jobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_jobs_cond = PTHREAD_COND_INITIALIZER;
static size_t g_jobs_bytes;
static int g_jobs_on = -1;
static XsdkTexture g_tex_later; /* texture_of's answer for a texture still being made: the draw is left out */

static bool tex_job_make(TexJob *j)
{
	uint32_t w = j->w, h = j->h;
	if (!gxm_soft_decode_texture_bg(j->tex, j->palette, j->rgba))
		return false;
	uint32_t *p = j->rgba;
	j->gloss = false;
	if (j->solid) {
		uint32_t lo = 255u, low = 0u;
		for (uint32_t i = 0, n = w * h; i < n; ++i) {
			uint32_t a = p[i] >> 24;
			lo = a < lo ? a : lo;
			low += a < (uint32_t)SOLID_LOW;
		}
		j->gloss = lo < 255u && low <= w * h / 16u;
	}
	uint32_t or_a = j->gloss ? 0xFF000000u : 0u;
	for (uint32_t i = 0, n = w * h; i < n; ++i) {
		uint32_t c = p[i];
		p[i] = (c & 0xFF00FF00u) | (c & 0xFFu) << 16 | (c >> 16 & 0xFFu) | or_a;
	}
	/* each level a 2x2 box of the one above (as texture_of's) */
	for (uint32_t level = 1, lw = w, lh = h; level < j->levels; ++level) {
		uint32_t nw = lw > 1u ? lw / 2u : 1u, nh = lh > 1u ? lh / 2u : 1u;
		uint32_t right = lw > 1u ? 1u : 0u, down = lh > 1u ? lw : 0u;
		const uint32_t *src = p;
		uint32_t *out = p + (size_t)lw * lh;
		p = out;
		for (uint32_t y = 0; y < nh; ++y) {
			const uint32_t *in = src + (size_t)y * 2u * lw;
			for (uint32_t x = 0; x < nw; ++x, in += 2) {
				uint32_t a = in[0], b = in[right], c = in[down], d = in[down + right];
				const uint32_t m = 0x00FF00FFu;
				uint32_t lo = (a & m) + (b & m) + (c & m) + (d & m) + 0x00020002u;
				uint32_t hi = (a >> 8 & m) + (b >> 8 & m) + (c >> 8 & m) + (d >> 8 & m) + 0x00020002u;
				*out++ = (lo >> 2 & m) | (hi >> 2 & m) << 8;
			}
		}
		lw = nw;
		lh = nh;
	}
	return true;
}

static void *tex_worker(void *arg)
{
	(void)arg;
#if defined(__PPC__) || defined(__powerpc__)
	xsdk_thread_move(5u); /* core 2's second thread, with the sound (core 0 is the main thread's, the game's busiest;
	                       * hardware thread 3 is the draw thread's) */
#endif
	pthread_mutex_lock(&g_jobs_lock);
	for (;;) {
		TexJob *j = 0;
		for (int i = 0; i < TEX_JOBS; ++i)
			if (g_jobs[i].state == 1 && (!j || g_jobs[i].asked < j->asked))
				j = &g_jobs[i];
		if (!j) {
			pthread_cond_wait(&g_jobs_cond, &g_jobs_lock);
			continue;
		}
		j->state = 2;
		pthread_mutex_unlock(&g_jobs_lock);
		bool made = tex_job_make(j);
		pthread_mutex_lock(&g_jobs_lock); /* (the levels' writes seen by the drawing thread, which reads under it) */
		j->state = made ? 3 : 4;
	}
	return 0;
}

static bool tex_jobs_on(void)
{
	if (g_jobs_on < 0) {
		FILE *f = fopen("sync_textures.txt", "rb");
		g_jobs_on = 0;
		if (f) {
			fclose(f);
			xsdk_log_write("gow: GPU: sync_textures.txt: textures made on the drawing thread");
		} else {
			pthread_t t;
			pthread_attr_t at;
			pthread_attr_init(&at);
			pthread_attr_setstacksize(&at, 128u << 10);
			g_jobs_on = pthread_create(&t, &at, tex_worker, 0) == 0;
			pthread_attr_destroy(&at);
			xsdk_log_write("gow: GPU: textures of 128x128 and up made on a thread of their own%s",
				g_jobs_on ? "" : " (not started: on the drawing thread)");
		}
	}
	return g_jobs_on > 0;
}

static void tex_job_free(TexJob *j)
{
	free(j->rgba);
	j->rgba = 0;
	g_jobs_bytes -= j->bytes;
	j->bytes = 0;
	j->state = 0;
}

/* (with g_jobs_lock) the finished levels into texture memory, in dst; 0: no memory */
static const XsdkTexture *tex_job_upload(TexJob *j, GpuTex *dst, uint32_t rewrites)
{
	extern unsigned gxm_gpu_debug;
	uint64_t up0 = now_ns();
	XsdkTexture nt;
	uint32_t off = 0;
	if (!NT_SUCCESS(xsdk_texture_init(&nt, XSDK_FORMAT_A8R8G8B8, j->w, j->h, j->levels, !(gxm_gpu_debug & 0x100000u))))
		return 0;
	if (!pool_get(nt.size_bytes, &off)) {
		static unsigned said;
		if (said++ < 8u)
			xsdk_log_write("gow: GPU: no texture memory for %ux%u (drawn white)", (unsigned)j->w, (unsigned)j->h);
		return 0;
	}
	tex_drop(dst);
	xsdk_texture_attach(&nt, g_pool + off / 4u);
	const uint32_t *p = j->rgba;
	for (uint32_t level = 0, lw = j->w, lh = j->h; level < nt.levels && level < j->levels; ++level) {
		xsdk_texture_upload(&nt, level, p, lw * 4u);
		p += (size_t)lw * lh;
		lw = lw > 1u ? lw / 2u : 1u;
		lh = lh > 1u ? lh / 2u : 1u;
	}
	xsdk_gpu_invalidate(nt.address, nt.size_bytes);
	memcpy(dst->key, j->key, sizeof dst->key);
	dst->tex = nt;
	dst->off = off;
	dst->size = (nt.size_bytes + PAGE - 1u) & ~(PAGE - 1u);
	dst->hash = j->hash;
	dst->checked = dst->used = g_frame;
	dst->rewrites = rewrites;
	dst->live = true;
	uint64_t dt = now_ns() - up0;
	g_hitch_tx[3] += dt;
	g_ns_upload += dt;
	g_hitch_upload_ns += dt;
	++g_uploads;
	++g_hitch_uploads;
	return &dst->tex;
}

/* the texture key made on the texture thread: its texture once made (into old, the one drawn so far, else victim);
 * while it's being made, old's or g_tex_later; 0: to be made here (not one for the thread, or no room) */
static const XsdkTexture *tex_job(const uint32_t key[5], const uint32_t tex[4], uint32_t palette, bool solid,
	uint32_t levels, uint32_t rewrites, uint32_t hash, GpuTex *old, GpuTex *victim)
{
	uint32_t w = tex[2] & 0xFFFFu, h = tex[2] >> 16;
	if (w * h < TEX_JOB_TEXELS || !tex_jobs_on())
		return 0;
	pthread_mutex_lock(&g_jobs_lock);
	TexJob *j = 0, *free_job = 0;
	for (int i = 0; i < TEX_JOBS; ++i) {
		TexJob *q = &g_jobs[i];
		if (q->state && !memcmp(q->key, key, 5 * sizeof key[0]))
			j = q;
		else if (q->state >= 3 && q->asked + 120u < g_frame)
			tex_job_free(q); /* made and never drawn again */
		if (!q->state && !free_job)
			free_job = q;
	}
	const XsdkTexture *r = 0;
	if (j && j->state == 3) {
		GpuTex *dst = old ? old : victim;
		r = tex_job_upload(j, dst, rewrites);
		tex_job_free(j);
		if (!free_job)
			free_job = j;
		if (!r) {
			pthread_mutex_unlock(&g_jobs_lock);
			return old ? &old->tex : &g_white;
		}
		/* still as asked for? otherwise it's made again from what's there now */
		if (dst->hash != hash) {
			dst->rewrites = rewrites;
			j = 0;
		} else {
			pthread_mutex_unlock(&g_jobs_lock);
			return r;
		}
	} else if (j && j->state == 4) {
		tex_job_free(j); /* (this thread makes it) */
		pthread_mutex_unlock(&g_jobs_lock);
		return 0;
	}
	if (!j) {
		size_t total = 0;
		for (uint32_t l = 0, lw = w, lh = h; l < levels; ++l, lw = lw > 1u ? lw / 2u : 1u, lh = lh > 1u ? lh / 2u : 1u)
			total += (size_t)lw * lh;
		total *= 4u;
		j = free_job && (free_job->state == 0) ? free_job : 0;
		if (j && g_jobs_bytes + total <= TEX_JOB_MAX_BYTES) {
			uint32_t *buf = malloc(total);
			if (buf) {
				memcpy(j->key, key, sizeof j->key);
				memcpy(j->tex, tex, sizeof j->tex);
				j->palette = palette;
				j->hash = hash;
				j->w = w;
				j->h = h;
				j->levels = levels;
				j->solid = solid;
				j->rgba = buf;
				j->bytes = total;
				j->asked = g_frame;
				g_jobs_bytes += total;
				j->state = 1;
				pthread_cond_signal(&g_jobs_cond);
			} else {
				j = 0;
			}
		} else {
			j = 0;
		}
		if (!j) {
			pthread_mutex_unlock(&g_jobs_lock);
			return r; /* (a made one drawn as it was; else made here) */
		}
	}
	j->asked = g_frame;
	pthread_mutex_unlock(&g_jobs_lock);
	if (r)
		return r; /* the last one made, while the newer is */
	return old ? &old->tex : &g_tex_later;
}

static const XsdkTexture *texture_of(const uint32_t tex[4], uint32_t palette)
{
	const bool solid = g_tex_solid && (tex[1] & 0xFF000000u) != 0x85000000u;
	g_tex_solid = false;
	uint32_t w = tex[2] & 0xFFFFu, h = tex[2] >> 16;
	if (!tex[0] || !w || !h || w > 4096u || h > 4096u)
		return &g_white;
	if (g_yuv_cr)
		palette = g_yuv_cr[0] ^ g_yuv_cb[0] * 3u ^ 0x59555600u; /* the packed planes: a key of their own */
	uint32_t key[5] = {tex[0], tex[1], tex[2], tex[3], solid ? palette ^ (uint32_t)SOLID_KEY : palette};
	GpuTex *set = g_tex[key_hash(key) % TEX_SETS], *t = 0, *victim = &set[0];
	for (int i = 0; i < TEX_WAYS; ++i) {
		if (set[i].live && !memcmp(set[i].key, key, sizeof key)) {
			t = &set[i];
			break;
		}
		if (!set[i].live || (victim->live && (victim->used == g_frame || set[i].used < victim->used) &&
				set[i].used != g_frame))
			victim = &set[i];
	}
	uint32_t rewrites = 0, hash = 0;
	if (t) {
		t->used = g_frame;
		if (t->checked == g_frame)
			return &t->tex;
		t->checked = g_frame;
		if (texture_calm(t, tex, palette, &hash))
			return &t->tex;
		/* rewritten (still loading, or streamed): uploaded again into memory of its own, the old freed later */
		rewrites = t->rewrites + 1u;
	}
	{
		/* on the texture thread: not a movie's frame, a pack's or an HD one's */
		extern unsigned gxm_gpu_debug;
		uint32_t jw = w, jh = h, jl = 1, pw0, ph0;
		const uint32_t *pk;
		bool pow2j = !(jw & (jw - 1u)) && !(jh & (jh - 1u));
		if (!g_yuv_cr && jw * jh >= TEX_JOB_TEXELS && !gxm_soft_texture_pack(tex, &pk, &pw0, &ph0) &&
			!gxm_soft_hd_present()) {
			if (rewrites < 4u && pow2j && !(gxm_gpu_debug & 0x100000u))
				for (uint32_t m = jw > jh ? jw : jh; m > 1u && jl < 12u; m >>= 1)
					++jl;
			if (!t)
				hash = tex_hash_of(tex, palette);
			const XsdkTexture *r = tex_job(key, tex, palette, solid, jl, rewrites, hash, t, victim);
			if (r)
				return r;
		}
	}
	if (t) {
		tex_drop(t);
		victim = t;
	} else {
		tex_drop(victim);
	}
	/* mip levels, as the Vita samples them: without, textures drawn small (distant scenery, particles) came out as
	 * scattered, flickering texels. A texture rewritten as it's used (a movie frame) gets its base level only; one
	 * rewritten a few times (streamed in as a level loads) keeps them (without, the scenery shimmered). */
	/* a texture pack's replacement (the Xbox font): its own size, uploaded in place of the game's */
	const uint32_t *pack = 0;
	uint32_t pw = 0, ph = 0;
	if (!g_yuv_cr && gxm_soft_texture_pack(tex, &pack, &pw, &ph)) {
		w = pw;
		h = ph;
		static unsigned said;
		if (said++ < 4u)
			xsdk_log_write("gow: GPU: texture %08X from its texture pack (%ux%u)", (unsigned)tex[0], (unsigned)w, (unsigned)h);
	}
	uint32_t levels = 1;
	extern unsigned gxm_gpu_debug; /* diagnostics: 0x100000 no mip levels */
	/* (none for a size not a power of two: the game's scenery is all powers of two; 720x480 is a movie frame, drawn
	 * full screen, whose levels cost 7-25 ms a frame on the console) */
	bool pow2 = !(w & (w - 1u)) && !(h & (h - 1u));
	if (rewrites < 4u && pow2 && !g_yuv_cr && !(gxm_gpu_debug & 0x100000u))
		for (uint32_t m = w > h ? w : h; m > 1u && levels < 12u; m >>= 1)
			++levels;
	XsdkTexture nt;
	if (!NT_SUCCESS(xsdk_texture_init(&nt, XSDK_FORMAT_A8R8G8B8, w, h, levels, !(gxm_gpu_debug & 0x100000u))))
		return &g_white;
	uint32_t off = 0;
	if (!pool_get(nt.size_bytes, &off)) {
		static unsigned said;
		if (said++ < 8u)
			xsdk_log_write("gow: GPU: no texture memory for %ux%u (drawn white)", (unsigned)w, (unsigned)h);
		return &g_white;
	}
	uint64_t up0 = now_ns();
	if (w * h > g_upload_texels) {
		free(g_upload);
		g_upload = malloc((size_t)w * h * 4u);
		g_upload_texels = g_upload ? w * h : 0;
		if (!g_upload) {
			pool_release(off, (nt.size_bytes + PAGE - 1u) & ~(PAGE - 1u));
			return &g_white;
		}
	}
	uint64_t st0 = now_ns();
	if (pack)
		memcpy(g_upload, pack, (size_t)w * h * 4u);
	else if (g_yuv_cr ? !gxm_soft_decode_yuv(tex, g_yuv_cr, g_yuv_cb, g_yuv_k, g_upload) : !gxm_soft_decode_texture(tex, palette, g_upload)) {
		pool_release(off, (nt.size_bytes + PAGE - 1u) & ~(PAGE - 1u));
		return &g_white;
	}
	uint64_t st1 = now_ns();
	g_hitch_tx[0] += st1 - st0;
	bool gloss = false;
	if (solid) {
		uint32_t lo = 255u, hi = 0u, low = 0u;
		for (uint32_t i = 0, n = w * h; i < n; ++i) {
			uint32_t a = g_upload[i] >> 24;
			lo = a < lo ? a : lo;
			hi = a > hi ? a : hi;
			low += a < (uint32_t)SOLID_LOW;
		}
		gloss = lo < 255u && low <= w * h / 16u;
		static unsigned said;
		if (lo < 255u && said++ < 60u)
			xsdk_log_write("gow: GPU: solid mesh's texture %08X, %ux%u, format %08X: alpha %u to %u, %u texels near 0: %s", (unsigned)tex[0],
				(unsigned)w, (unsigned)h, (unsigned)tex[1], (unsigned)lo, (unsigned)hi, (unsigned)low, gloss ? "gloss, drawn solid" : "cover");
	}
	if (!pack && !g_yuv_cr) {
		/* the Android port's HD texture for it (gxm_soft.c), DXT5 with its levels, at most twice the original's size
		 * a side and 512 (the GPU pool: as large as the original in RGBA) */
		uint32_t hw = 0, hh = 0, hl = 0, cap = 2u * (w > h ? w : h);
		cap = cap < 64u ? 64u : cap > 512u ? 512u : cap;
		uint8_t *hd = gxm_soft_hd_texture(tex, palette, g_upload, cap, &hw, &hh, &hl);
		XsdkTexture ht;
		uint32_t hoff = 0;
		if (hd && NT_SUCCESS(xsdk_texture_init(&ht, XSDK_FORMAT_DXT5, hw, hh, hl, true))) {
			pool_release(off, (nt.size_bytes + PAGE - 1u) & ~(PAGE - 1u));
			if (pool_get(ht.size_bytes, &hoff)) {
				xsdk_texture_attach(&ht, g_pool + hoff / 4u);
				if (gloss) {
					size_t blocks = 0;
					for (uint32_t l = 0, lw = hw, lh = hh; l < hl; ++l, lw = lw > 1u ? lw / 2u : 1u, lh = lh > 1u ? lh / 2u : 1u)
						blocks += (size_t)(lw / 4u ? lw / 4u : 1u) * (lh / 4u ? lh / 4u : 1u);
					dxt5_solid(hd, blocks);
				}
				const uint8_t *p = hd;
				for (uint32_t l = 0, lw = hw, lh = hh; l < hl; ++l) {
					uint32_t bw = lw / 4u ? lw / 4u : 1u, bh = lh / 4u ? lh / 4u : 1u;
					xsdk_texture_upload(&ht, l, p, bw * 16u);
					p += (size_t)bw * bh * 16u;
					lw = lw > 1u ? lw / 2u : 1u;
					lh = lh > 1u ? lh / 2u : 1u;
				}
				free(hd);
				xsdk_gpu_invalidate(ht.address, ht.size_bytes);
				memcpy(victim->key, key, sizeof key);
				victim->tex = ht;
				victim->off = hoff;
				victim->size = (ht.size_bytes + PAGE - 1u) & ~(PAGE - 1u);
				victim->hash = tex_hash_of(tex, palette);
				victim->checked = victim->used = g_frame;
				victim->rewrites = rewrites;
				victim->live = true;
				g_ns_upload += now_ns() - up0;
				g_hitch_upload_ns += now_ns() - up0;
				++g_uploads;
				++g_hitch_uploads;
				return &victim->tex;
			}
			free(hd);
			return &g_white;
		}
		free(hd);
	}
	uint64_t st2 = now_ns();
	g_hitch_tx[1] += st2 - st1;
	uint64_t st_up = 0;
	/* 0xAABBGGRR to the format's 0xAARRGGBB */
	for (uint32_t i = 0, n = w * h; i < n; ++i) {
		uint32_t c = g_upload[i];
		g_upload[i] = (c & 0xFF00FF00u) | (c & 0xFFu) << 16 | (c >> 16 & 0xFFu) | (gloss ? 0xFF000000u : 0u);
	}
	xsdk_texture_attach(&nt, g_pool + off / 4u);
	{
		uint64_t u0 = now_ns();
		xsdk_texture_upload(&nt, 0, g_upload, w * 4u);
		st_up += now_ns() - u0;
	}
	for (uint32_t level = 1, lw = w, lh = h; level < nt.levels; ++level) {
		/* each level a 2x2 box of the one above, in place (each written texel lies before those still to read); two
		 * channels at a time, 16 bits each (levels are only made for powers of two: a side is 1 or even) */
		uint32_t nw = lw > 1u ? lw / 2u : 1u, nh = lh > 1u ? lh / 2u : 1u;
		uint32_t right = lw > 1u ? 1u : 0u, down = lh > 1u ? lw : 0u;
		uint32_t *out = g_upload;
		for (uint32_t y = 0; y < nh; ++y) {
			const uint32_t *in = g_upload + (size_t)y * 2u * lw;
			for (uint32_t x = 0; x < nw; ++x, in += 2) {
				uint32_t a = in[0], b = in[right], c = in[down], d = in[down + right];
				const uint32_t m = 0x00FF00FFu;
				uint32_t lo = (a & m) + (b & m) + (c & m) + (d & m) + 0x00020002u;
				uint32_t hi = (a >> 8 & m) + (b >> 8 & m) + (c >> 8 & m) + (d >> 8 & m) + 0x00020002u;
				*out++ = (lo >> 2 & m) | (hi >> 2 & m) << 8;
			}
		}
		lw = nw;
		lh = nh;
		uint64_t u0 = now_ns();
		xsdk_texture_upload(&nt, level, g_upload, lw * 4u);
		st_up += now_ns() - u0;
	}
	xsdk_gpu_invalidate(nt.address, nt.size_bytes);
	g_hitch_tx[3] += st_up;
	g_hitch_tx[2] += now_ns() - st2 - st_up;
	memcpy(victim->key, key, sizeof key);
	victim->tex = nt;
	if (pack)
		g_font_addr = nt.address;
	victim->off = off;
	victim->size = (nt.size_bytes + PAGE - 1u) & ~(PAGE - 1u);
	victim->hash = tex_hash_of(tex, palette);
	victim->checked = victim->used = g_frame;
	victim->rewrites = rewrites;
	victim->live = true;
	g_ns_upload += now_ns() - up0;
	g_hitch_upload_ns += now_ns() - up0;
	++g_uploads;
	++g_hitch_uploads;
	return &victim->tex;
}

/* ---- a converted movie's frames (runtime/vita/movie.c): packed by its decoding thread, uploaded as they come into
 * textures of their own, three in turn (the GPU may still read the one before) ---- */
extern const uint32_t *gow_movie_packed(uint32_t *id, uint32_t *w, uint32_t *h);
extern int gow_movie_skip_decode(void);
static struct {
	XsdkTexture tex[3];
	bool made;
	uint32_t w, h, id[3];
	int cur;
} g_mvt;

static const XsdkTexture *movie_texture(const uint32_t *argb, uint32_t id, uint32_t w, uint32_t h)
{
	if (g_mvt.made && (g_mvt.w != w || g_mvt.h != h)) {
		gpu_wait_timed(xsdk_gpu_fence(), 1000);
		for (int k = 0; k < 3; ++k)
			xsdk_texture_free(&g_mvt.tex[k]);
		g_mvt.made = false;
	}
	if (!g_mvt.made) {
		for (int k = 0; k < 3; ++k)
			if (!NT_SUCCESS(xsdk_texture_create(&g_mvt.tex[k], XSDK_FORMAT_A8R8G8B8, w, h, 1, true))) {
				while (k--)
					xsdk_texture_free(&g_mvt.tex[k]);
				return 0;
			}
		g_mvt.made = true;
		g_mvt.w = w;
		g_mvt.h = h;
		g_mvt.id[0] = g_mvt.id[1] = g_mvt.id[2] = ~0u;
		xsdk_log_write("gow: GPU: movie frames: %ux%u textures, packed by the decoding thread", (unsigned)w, (unsigned)h);
	}
	if (g_mvt.id[g_mvt.cur] == id)
		return &g_mvt.tex[g_mvt.cur];
	uint64_t u0 = now_ns();
	g_mvt.cur = (g_mvt.cur + 1) % 3;
	XsdkTexture *t = &g_mvt.tex[g_mvt.cur];
	xsdk_texture_upload(t, 0, argb, w * 4u);
	xsdk_gpu_invalidate(t->address, t->size_bytes);
	g_mvt.id[g_mvt.cur] = id;
	uint64_t dt = now_ns() - u0;
	g_hitch_tx[3] += dt;
	g_ns_upload += dt;
	g_hitch_upload_ns += dt;
	++g_uploads;
	++g_hitch_uploads;
	return t;
}

/* a 1280x720 movie's frames (movie.c): its threads write each straight into the texture of a slot, its three planes in
 * one 8-bit texture (shaders/gxm_yuvp.frag). Made when one opens; let go once it's closed and no longer shown */
extern int gow_movie_hd(void);
extern int gow_movie_hd_slot(uint32_t *id);
enum { MOVIE_SLOTS = 5 };
static struct {
	pthread_mutex_t m;
	XsdkTexture tex[MOVIE_SLOTS];
	bool made[MOVIE_SLOTS];
	uint32_t id;
	uint32_t frame; /* the last picture (g_frame) with one drawn, and whether there was one */
	bool drawn;
} g_mvh = {.m = PTHREAD_MUTEX_INITIALIZER};
static uint32_t g_frame;

volatile uint8_t *gxm_gpu_movie_plane(int k, uint32_t *pitch)
{
	volatile uint8_t *p = 0;
	pthread_mutex_lock(&g_mvh.m);
	if (g_ready && g_have_yuvp && !g_mvh.made[k] && NT_SUCCESS(xsdk_texture_create(&g_mvh.tex[k], XSDK_FORMAT_R8, 1280, 1080, 1, false)))
		g_mvh.made[k] = true;
	if (g_mvh.made[k]) {
		p = (volatile uint8_t *)g_mvh.tex[k].texels;
		*pitch = g_mvh.tex[k].pitch;
	}
	pthread_mutex_unlock(&g_mvh.m);
	return p;
}

/* each picture shown: a movie closed a while ago lets its textures go (7 MB). After 9000 pictures (5 minutes at 30),
 * not 30: God of War II opens a movie every minute or so, and making the five again held each movie's start */
static void movie_let_go(void)
{
	static uint32_t since;
	if (gow_movie_hd() || (g_mvh.drawn && g_frame - g_mvh.frame < 30u)) {
		since = 0;
		return;
	}
	if (++since != 9000u)
		return;
	pthread_mutex_lock(&g_mvh.m);
	if (!gow_movie_hd() && g_mvh.made[0]) {
		gpu_wait_timed(xsdk_gpu_fence(), 1000);
		for (int k = 0; k < MOVIE_SLOTS; ++k)
			if (g_mvh.made[k]) {
				xsdk_texture_free(&g_mvh.tex[k]);
				g_mvh.made[k] = false;
			}
	}
	pthread_mutex_unlock(&g_mvh.m);
}

/* ---- render targets: a GXM colour surface each, in eDRAM while drawn, resolved into a texture ---- */
enum { MAX_RTS = 16 };
typedef struct {
	uint32_t addr, w, h, aw, ah;
	uint32_t pw, ph; /* the texture's size, which aw x ah of the game's pixels cover: the same, but for the target of a
	                  * 1280x720 movie, as large as the display */
	XsdkTexture tex;
	bool made, content;
	uint32_t color_tile, depth_tile;
	uint32_t used;
	uint32_t samples; /* 1, or the anti-aliasing's 2 or 4 for scenes with a depth surface (g_msaa) */
	XsdkTexture view; /* tex at the GXM texture's size (rt_view) */
	uint32_t view_w, view_h;
} Rt;
static Rt g_rts[MAX_RTS];
static Rt *g_cur;
static uint32_t g_edram_next;

static Rt *rt_of(uint32_t addr)
{
	for (int i = 0; i < MAX_RTS; ++i)
		if (g_rts[i].made && g_rts[i].addr == addr)
			return &g_rts[i];
	return 0;
}

/* (21 December, the console's photo of God of War II's cherub fountain: its stream a blotch of tiny screens; the fights'
 * heat and blows the same, glitter at the screen's middle) the programs that show the screen through them work out
 * where on it to read; left to the emulated path, its plain program read the sprite's own uv, the whole screen in each
 * sprite. For the game's own program: the surface's texture as a texture of the GXM texture's size over the same
 * memory (the same pitch, the rows below unread), so its coordinates land where the Vita's would. 0: not so (the
 * 1280x720 movie target, a size whose pitch differs, a surface not drawn yet) */
static const XsdkTexture *rt_view(Rt *rt, uint32_t tw, uint32_t th)
{
	if (!rt || !rt->content || !tw || !th)
		return 0;
	/* a surface drawn larger than the game's (1280x720 for a 720x408 one): the GXM texture's size scaled alike, so its
	 * coordinates land on the same picture */
	if (rt->pw != rt->aw || rt->ph != rt->ah) {
		tw = tw * rt->pw / rt->aw;
		th = th * rt->ph / rt->ah;
	}
	if (tw > rt->pw || th > rt->ph)
		return 0;
	if (rt->view_w == tw && rt->view_h == th && rt->view.address == rt->tex.address)
		return &rt->view;
	XsdkTexture v;
	if (!NT_SUCCESS(xsdk_texture_init(&v, XSDK_FORMAT_A8R8G8B8, tw, th, 1, rt->tex.tiled)) || v.pitch != rt->tex.pitch ||
		v.size_bytes > rt->tex.size_bytes)
		return 0;
	xsdk_texture_attach(&v, rt->tex.texels);
	rt->view = v;
	rt->view_w = tw;
	rt->view_h = th;
	static unsigned said;
	if (said++ < 8u)
		xsdk_log_write("gow: GPU: surface %08X (%ux%u, pitch %u) read as a %ux%u texture by the game's own program",
			(unsigned)rt->addr, (unsigned)rt->aw, (unsigned)rt->ah, (unsigned)rt->tex.pitch, (unsigned)tw, (unsigned)th);
	return &rt->view;
}

/* diagnostics: draws with no scene to go to, presents that waited for a scene, scenes, mesh draws */
static uint32_t g_lost, g_waited, g_nscenes, g_meshes, g_draws2d;
static uint32_t g_scene_id; /* scenes begun so far (never reset: the fog's depth and alpha are once a scene) */

/* where draws stand: what was last set, so a draw sets only what changed (a resolve or a target clears it) */
static struct {
	bool valid;
	int prog, raster;
	int32_t bias_factor, bias_units;
	bool yuv;
	const XsdkTexture *tex;
	uint32_t tex_address; /* the slot's texture is replaced in place (rewritten, evicted): its memory tells */
	int sampler;
	float alpha_ref;
	float premul, fkind, atest;
	uint32_t blend_key;
	int depth_key;
	uint32_t scissor[4];
} g_set;

static const XsdkShader *g_native_vs_set, *g_native_ps_set; /* the pair last set by a native draw (NULL: another) */
/* what the viewport's constants were last set for (gxm_gpu_draw_native): not set again while they stand */
static struct { const XsdkShader *vs; const Rt *rt; uint32_t seq; float vp[6]; } g_native_view;
static uint32_t g_state_seq; /* state_reset's count */
static void state_reset(void)
{
	++g_state_seq;
	memset(&g_set, 0, sizeof g_set);
	g_native_vs_set = g_native_ps_set = 0;
}

/* anti-aliasing (the user: "remove the jaggies"): the scenes drawn with a depth surface (the world, Kratos) take 2
 * samples a pixel in eDRAM, which the resolve into the surface's texture averages; the 2D surfaces (the display's,
 * the fog's factor, the HUD) stay at 1. 4 samples with antialias4.txt beside the XEX (a 720x408 scene then takes 1836
 * of eDRAM's 2048 tiles with its depth, so other surfaces are let go and drawn back more often), none with
 * no_antialias.txt */
/* the user, 23 December: "remove God of War II's jaggies". Its scenes are 720x408, enlarged to the TV's 1280x720: each
 * edge's steps 1.8 times as large, the anti-aliasing's 2 samples smoothing them only a little. Now God of War II draws
 * its 720x408 surfaces at 1280x720, as the movies' already were (the same scaling of viewport, scissor and the
 * surfaces read as textures): 3.1 times the pixels, the picture at the TV's own size. hd_scene.txt beside the XEX
 * turns it on (either game) */
static bool hd_scene(void)
{
	static int on = -1;
	if (on < 0) {
		/* (23 December, the console's log: God of War II's gameplay at 23 fps where it had 55, the GPU 26.6 ms a frame
		 * behind where it was 1.2: its full-screen passes at three times the pixels. Off unless hd_scene.txt is beside
		 * the XEX; the anti-aliasing's 2 samples smooth the edges at 720x408) */
		FILE *f = fopen("hd_scene.txt", "rb");
		if (f)
			fclose(f);
		on = f != 0;
		xsdk_log_write("gow: GPU: the 3D scenes drawn at %s", on ? "1280x720" : "720x408, enlarged at the end");
	}
	return on;
}

/* FXAA on the game's frame as it goes to the display (the user, 25 December: "fix the jaggies"), both games; off with
 * no_fxaa.txt beside the XEX */
static bool fxaa_on(void)
{
	static int on = -1;
	if (on < 0) {
		FILE *f = fopen("no_fxaa.txt", "rb");
		if (f)
			fclose(f);
		on = f == 0;
		xsdk_log_write("gow: GPU: FXAA on the frame to the display: %s", on ? "on (no_fxaa.txt for off)" : "off (no_fxaa.txt)");
	}
	return on;
}

static uint32_t msaa_samples(void)
{
	if (!g_msaa) {
		/* both games at 2 samples (the user, 23 December: "remove the jaggies from God of War II's character models").
		 * It was off in God of War II after a console freeze loading a save with its first build (cause never
		 * confirmed; the save machinery was fixed since): a GPU that doesn't finish now turns it off (gpu_wait_timed) */
		FILE *f = fopen("no_antialias.txt", "rb");
		g_msaa = 2u;
		if (f) {
			fclose(f);
			g_msaa = 1u;
		} else if ((f = fopen("antialias4.txt", "rb")) != 0) {
			fclose(f);
			g_msaa = 4u;
		}
		xsdk_log_write("gow: GPU: anti-aliasing: %u samples a pixel in the 3D scenes", (unsigned)g_msaa);
	}
	return g_msaa;
}

static void set_target(Rt *rt)
{
	uint32_t samples = rt->samples ? rt->samples : 1u;
	uint32_t tiles = xsdk_gpu_target_sample_tiles(rt->pw, rt->ph, samples), ct = rt->color_tile, dt = rt->depth_tile;
	if (ct + tiles > XSDK_EDRAM_TILES || dt + tiles > XSDK_EDRAM_TILES) {
		/* never by the allocation below: memory written over (ring_alloc once did), and xsdk's assertion would end the
		 * game */
		static unsigned said;
		if (said++ < 20u)
			xsdk_log_write("gow: GPU: BAD TILES: target %08X %ux%u, %u tiles, colour %u depth %u; read again: colour %u depth %u",
				(unsigned)rt->addr, (unsigned)rt->aw, (unsigned)rt->ah, (unsigned)tiles, (unsigned)ct, (unsigned)dt,
				(unsigned)*(volatile uint32_t *)&rt->color_tile, (unsigned)*(volatile uint32_t *)&rt->depth_tile);
		if (tiles > XSDK_EDRAM_TILES)
			return;
		if (ct + tiles > XSDK_EDRAM_TILES)
			ct = 0;
		if (dt + tiles > XSDK_EDRAM_TILES)
			dt = XSDK_EDRAM_TILES - tiles;
	}
	xsdk_gpu_set_target_samples_at(rt->pw, rt->ph, samples, ct, dt);
	state_reset();
}

/* eDRAM, in blocks: a colour block for each surface drawn, a depth block for each depth surface (and size). Depth
 * follows the game's depth surface, not the colour surface: GoW draws a frame over several colour surfaces sharing
 * one depth surface, loading what the scene before left (a block per colour surface lost it, and the water and rain
 * drawn after the models showed through them). Blocks are taken upward; when eDRAM is full, all are let go. */
enum { MAX_BLOCKS = 48 };
static struct {
	uint32_t kind, key, w, h, tile, tiles;
	bool live;
	uint32_t frame; /* the game's frame it was last drawn in (g_game_frame) */
	uint32_t samples;
} g_ed[MAX_BLOCKS];
/* the game's frames, counted where it ends one (gxm_gpu_frame_done). Not g_frame, the pictures shown: those come from
 * the game's display thread, at times between two scenes of the next frame, whose depth then passed for the frame
 * before's and was cleared: the far ground was drawn over the near one for a frame (God of War's ledge before Ares) */
static uint32_t g_game_frame;
void gxm_gpu_frame_done(void)
{
	gxm_gpu_lock();
	++g_game_frame;
	gxm_gpu_unlock();
}

static uint32_t g_depth_low = XSDK_EDRAM_TILES; /* depth blocks are taken downward from eDRAM's end */
static uint32_t g_edram_forgets;                  /* diagnostics: colour blocks let go, all blocks let go */
static uint32_t g_edram_resets;

static void edram_forget_all(void)
{
	memset(g_ed, 0, sizeof g_ed);
	g_edram_next = 0;
	g_depth_low = XSDK_EDRAM_TILES;
	++g_edram_resets;
}

/* the colour blocks let go (their surfaces' textures hold what they drew, drawn back when next used); depth kept */
static void edram_forget_colour(void)
{
	for (int i = 0; i < MAX_BLOCKS; ++i)
		if (g_ed[i].kind == 0u)
			g_ed[i].live = false;
	g_edram_next = 0;
	++g_edram_forgets;
}

/* kind 0 colour (key: the surface), 1 depth (key: the depth surface; 0xFFFFFFFF a scratch one for scenes without
 * depth, any block as large serving). Colour goes upward from eDRAM's start, depth downward from its end: when they
 * meet, colour is let go and depth kept (letting all go each time eDRAM filled up, the menu's 7 surfaces did it every
 * frame or so, and Kratos lost the depth he was being drawn against: patches of the fire behind him, tile by tile) */
static bool edram_block(uint32_t kind, uint32_t key, uint32_t w, uint32_t h, uint32_t samples, uint32_t tiles,
	uint32_t *tile, bool *fresh)
{
	int free_slot = -1;
	for (int i = 0; i < MAX_BLOCKS; ++i) {
		bool same = g_ed[i].live && g_ed[i].kind == kind && g_ed[i].key == key &&
			g_ed[i].samples == samples &&
			(key == 0xFFFFFFFFu ? g_ed[i].tiles >= tiles : g_ed[i].w == w && g_ed[i].h == h);
		if (same) {
			*tile = g_ed[i].tile;
			/* depth kept from a frame before isn't what the game loads: the Vita's depth surface was cleared or drawn
			 * by this frame's scenes (on other blocks, of other sizes) */
			*fresh = kind == 1u && g_ed[i].frame != g_game_frame;
			g_ed[i].frame = g_game_frame;
			return true;
		}
		if (!g_ed[i].live && free_slot < 0)
			free_slot = i;
	}
	if (free_slot < 0)
		return false;
	uint32_t at;
	if (kind == 1u) {
		if (g_depth_low < tiles || g_depth_low - tiles < g_edram_next)
			edram_forget_colour();
		if (g_depth_low < tiles || g_depth_low - tiles < g_edram_next)
			return false;
		g_depth_low -= tiles;
		at = g_depth_low;
	} else {
		if (g_edram_next + tiles > g_depth_low)
			edram_forget_colour();
		if (g_edram_next + tiles > g_depth_low)
			return false;
		at = g_edram_next;
		g_edram_next += tiles;
	}
	g_ed[free_slot] = (typeof(g_ed[0])){kind, key, w, h, at, tiles, true, g_game_frame, samples};
	*tile = at;
	*fresh = true;
	return true;
}

/* GXM blend factor (gxm_soft.c's factor_i) to Xenos */
static uint32_t xfactor(uint32_t f)
{
	static const uint32_t map[10] = {XSDK_BLEND_ZERO, XSDK_BLEND_ONE, XSDK_BLEND_SRC_COLOR,
		XSDK_BLEND_ONE_MINUS_SRC_COLOR, XSDK_BLEND_SRC_ALPHA, XSDK_BLEND_ONE_MINUS_SRC_ALPHA, XSDK_BLEND_DST_COLOR,
		XSDK_BLEND_ONE_MINUS_DST_COLOR, XSDK_BLEND_DST_ALPHA, XSDK_BLEND_ONE_MINUS_DST_ALPHA};
	return f < 10u ? map[f] : XSDK_BLEND_ONE;
}

static uint32_t xop(uint32_t func)
{
	switch (func) {
	case 2: return XSDK_BLEND_OP_SUBTRACT;
	case 3: return XSDK_BLEND_OP_REVERSE_SUBTRACT;
	case 4: return XSDK_BLEND_OP_MIN;
	case 5: return XSDK_BLEND_OP_MAX;
	default: return XSDK_BLEND_OP_ADD;
	}
}

/* key: bit 31 blending, the GXM blend info's factors and functions, then the Xenos write mask */
static void set_blend(bool blend, uint32_t info, uint32_t mask)
{
	uint32_t key = (blend ? 0x80000000u | (info & 0x7FFFFF00u) : 0u) | mask | 0x40000000u;
	if (g_set.valid && g_set.blend_key == key)
		return;
	g_set.blend_key = key;
	XsdkBlend b = {.color_source = XSDK_BLEND_ONE, .color_dest = XSDK_BLEND_ZERO, .color_op = XSDK_BLEND_OP_ADD,
		.alpha_source = XSDK_BLEND_ONE, .alpha_dest = XSDK_BLEND_ZERO, .alpha_op = XSDK_BLEND_OP_ADD,
		.write_mask = mask};
	if (blend) {
		uint32_t cf = (info >> 8) & 15u, af = (info >> 12) & 15u;
		if (cf) {
			b.color_source = xfactor((info >> 16) & 15u);
			b.color_dest = xfactor((info >> 20) & 15u);
			b.color_op = xop(cf);
		}
		if (af) {
			b.alpha_source = xfactor((info >> 24) & 15u);
			b.alpha_dest = xfactor((info >> 28) & 15u);
			b.alpha_op = xop(af);
		}
	}
	XsdkBlendState st;
	xsdk_gpu_blend_state(&st, &b);
	xsdk_gpu_set_blend(&st);
}

/* a scene with no depth surface drawn at 1280x720 (hd_scene): no depth block of its own (a scratch one as large as
 * the scene's depth didn't fit eDRAM beside it and its colour: every such pass let all eDRAM go, the scene's depth
 * with it, and the fog after it had no depth to read: the console's picture without its haze, 25 to 30 levels
 * darker on the phone). Depth and stencil are off for its draws, so its colour block stands in for the depth block */
static bool g_no_depth;

static void set_depth(bool test, uint32_t func, bool write)
{
	if (g_no_depth)
		test = write = false;
	int key = test ? 1 + (int)(func & 7u) * 2 + (write ? 1 : 0) : 0;
	if (g_set.valid && g_set.depth_key == key)
		return;
	g_set.depth_key = key;
	xsdk_gpu_set_depth_stencil(&g_depth[test][func & 7u][write]);
}

/* a draw's depth and stencil tests */
static void set_depth_stencil(const GxmGpuDraw *g)
{
	if (!g->stencil || g_no_depth) {
		set_depth(g->depth_test, g->depth_func, g->depth_write);
		return;
	}
	static struct {
		uint32_t depth, front, back, refs;
	} last;
	const uint32_t depth = (g->depth_test ? 1u : 0u) | (g->depth_write ? 2u : 0u) | (g->two_sided ? 4u : 0u) | (g->depth_func & 7u) << 3;
	const uint32_t refs = g->stencil_ref | (uint32_t)g->stencil_ref_back << 8;
	if (g_set.valid && g_set.depth_key == -2 && last.depth == depth && last.front == g->stencil && last.back == g->stencil_back &&
		last.refs == refs)
		return;
	g_set.depth_key = -2;
	last.depth = depth;
	last.front = g->stencil;
	last.back = g->stencil_back;
	last.refs = refs;
	const uint32_t f = g->stencil, k = g->stencil_back;
	XsdkDepthStencil d = {.depth_test = g->depth_test, .depth_write = g->depth_test && g->depth_write,
		.depth_compare = g->depth_func & 7u, .stencil_test = true, .stencil_compare = f & 7u, .stencil_fail = f >> 4 & 7u,
		.stencil_depth_fail = f >> 8 & 7u, .stencil_pass = f >> 12 & 7u, .stencil_reference = g->stencil_ref,
		.stencil_read_mask = (uint8_t)(f >> 16), .stencil_write_mask = (uint8_t)(f >> 24), .two_sided = g->two_sided,
		.back = {.compare = k & 7u, .fail = k >> 4 & 7u, .depth_fail = k >> 8 & 7u, .pass = k >> 12 & 7u,
			.reference = g->stencil_ref_back, .read_mask = (uint8_t)(k >> 16), .write_mask = (uint8_t)(k >> 24)}};
	XsdkDepthStencilState state;
	xsdk_gpu_depth_stencil_state(&state, &d);
	xsdk_gpu_set_depth_stencil(&state);
}

static void set_scissor(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
	if (!g_cur)
		return;
	if (x1 > g_cur->aw) x1 = g_cur->aw;
	if (y1 > g_cur->ah) y1 = g_cur->ah;
	if (x0 >= x1 || y0 >= y1) {
		x0 = y0 = 0;
		x1 = y1 = 1;
	}
	if (g_cur->pw != g_cur->aw || g_cur->ph != g_cur->ah) {
		x0 = x0 * g_cur->pw / g_cur->aw, x1 = (x1 * g_cur->pw + g_cur->aw - 1u) / g_cur->aw;
		y0 = y0 * g_cur->ph / g_cur->ah, y1 = (y1 * g_cur->ph + g_cur->ah - 1u) / g_cur->ah;
	}
	uint32_t s[4] = {x0, y0, x1, y1};
	if (g_set.valid && !memcmp(g_set.scissor, s, sizeof s))
		return;
	memcpy(g_set.scissor, s, sizeof s);
	xsdk_gpu_set_scissor(x0, y0, x1 - x0, y1 - y0);
}

/* the draw's depth bias (sceGxmSetFrontDepthBias; apply_state sets it): raster states with one, made as needed */
static int32_t g_bias_factor, g_bias_units;
static struct {
	int k;
	int32_t factor, units;
	XsdkRasterState st;
} g_biased[16];
static int g_nbiased;

static void set_raster(int k)
{
	int32_t f = g_bias_factor, u = g_bias_units;
	if (g_set.valid && g_set.raster == k && g_set.bias_factor == f && g_set.bias_units == u)
		return;
	g_set.raster = k;
	g_set.bias_factor = f;
	g_set.bias_units = u;
	if (!f && !u) {
		xsdk_gpu_set_raster(&g_raster[k]);
		return;
	}
	int i = 0;
	while (i < g_nbiased && !(g_biased[i].k == k && g_biased[i].factor == f && g_biased[i].units == u))
		++i;
	if (i == g_nbiased) {
		if (g_nbiased < 16)
			++g_nbiased;
		else
			i = 15;
		/* GXM's units (the depth's least step, 2^-24 of the 24-bit depth here: Xenos's offset is a depth, as Xenia's
		 * scaling of it by 2^24 shows) and slope factor; depth here is z' = (z + 1) / 2, the slope halved */
		XsdkRaster r = {.cull = k == 0 ? XSDK_CULL_NONE : k == 1 ? XSDK_CULL_FRONT : XSDK_CULL_BACK,
			.front_clockwise = true, .fill = XSDK_FILL_SOLID, .depth_bias = (float)u * (1.f / 16777216.f),
			.depth_bias_slope = 0.5f * (float)f};
		g_biased[i].k = k;
		g_biased[i].factor = f;
		g_biased[i].units = u;
		xsdk_gpu_raster_state(&g_biased[i].st, &r);
	}
	xsdk_gpu_set_raster(&g_biased[i].st);
}

/* prog 1: pre-transformed vertices (gxm_draw.vert), 2: GoW's vertex programs (gxm_mesh.vert) */
static float g_premul_next; /* the next set_program's premultiply flag (apply_state sets it) */
static float g_fkind_next, g_atest_next; /* and its fragment kind and alpha test (shaders/gxm_draw.frag) */
static void set_program_of(int prog, const XsdkTexture *tex, int sampler, float alpha_ref)
{
	float premul = g_premul_next, fkind = g_fkind_next, atest = g_atest_next;
	g_premul_next = g_fkind_next = g_atest_next = 0.f;
	if (!g_set.valid || g_set.prog != prog || g_set.yuv) {
		g_set.yuv = false;
		xsdk_gpu_set_shaders(prog == 2 ? &g_vs_mesh : &g_vs, &g_ps);
		xsdk_built_shader_set_literals(prog == 2 ? &gxm_mesh_vert : &gxm_draw_vert);
		xsdk_built_shader_set_literals(&gxm_draw_frag);
		g_set.prog = prog;
		g_native_vs_set = g_native_ps_set = 0;
	}
	if (!g_set.valid || g_set.tex != tex || g_set.tex_address != (uint32_t)tex->address || g_set.sampler != sampler) {
		xsdk_gpu_set_texture(GXM_DRAW_FRAG_SAMPLER_0_0, tex,
			&g_sampler[g_font_addr && tex->address == g_font_addr ? 3 : sampler]);
		g_set.tex = tex;
		g_set.tex_address = (uint32_t)tex->address;
		g_set.sampler = sampler;
	}
	if (!g_set.valid || g_set.alpha_ref != alpha_ref || g_set.premul != premul || g_set.fkind != fkind ||
		g_set.atest != atest) {
		float ref[4] = {alpha_ref, premul, fkind, atest};
		xsdk_gpu_set_pixel_constants(GXM_DRAW_FRAG_PUSH, ref, GXM_DRAW_FRAG_PUSH_REGISTERS);
		g_set.alpha_ref = alpha_ref;
		g_set.premul = premul;
		g_set.fkind = fkind;
		g_set.atest = atest;
	}
}

static void set_program(const XsdkTexture *tex, int sampler, float alpha_ref)
{
	if (g_set.valid)
		set_raster(0);
	set_program_of(1, tex, sampler, alpha_ref);
}

/* vertices (target pixels times w) into the ring as clip space for a target aw x ah; pixel centres are D3D9's on
 * Xenos and GL's on the Vita, so everything moves half a pixel up and left */
static bool put_triangles(const GxmGpuVertex *v, uint32_t nv, const uint32_t *idx, uint32_t ni, float us, float vs)
{
	uint32_t va, ia;
	volatile uint32_t *vp = ring_alloc(nv * VERTEX_BYTES, &va);
	if (!vp)
		return false;
	volatile uint32_t *ip = ring_alloc(ni * 4u, &ia);
	if (!ip)
		return false;
	const float sx = 2.f / (float)g_cur->aw, sy = 2.f / (float)g_cur->ah;
	/* half a pixel of the texture, in the game's */
	const float hx = 0.5f * (float)g_cur->aw / (float)g_cur->pw, hy = 0.5f * (float)g_cur->ah / (float)g_cur->ph;
	for (uint32_t i = 0; i < nv; ++i) {
		const GxmGpuVertex *s = &v[i];
		float w = s->w;
		vp[0] = bits_of((s->x - hx * w) * sx - w);
		vp[1] = bits_of(w - (s->y - hy * w) * sy);
		vp[2] = bits_of(0.5f * (s->z + w)); /* window depth -1..1 to Xenos's 0..1 (see gxm_gpu_draw_mesh) */
		vp[3] = bits_of(w);
		vp[4] = s->rgba;
		vp[5] = bits_of(s->u * us);
		vp[6] = bits_of(s->v * vs);
		vp += 7;
	}
	for (uint32_t i = 0; i < ni; ++i)
		ip[i] = idx[i];
	xsdk_gpu_invalidate(va, nv * VERTEX_BYTES);
	xsdk_gpu_invalidate(ia, ni * 4u);
	xsdk_gpu_set_vertices(0, va, nv * VERTEX_BYTES);
	/* in pieces of at most 65535 indices (xsdk's limit for a draw; a batch of the CPU path's went past it, and the
	 * assertion ended the game) */
	for (uint32_t off = 0; off + 3u <= ni;) {
		uint32_t k = ni - off > 65535u / 3u * 3u ? 65535u / 3u * 3u : (ni - off) / 3u * 3u;
		uint32_t at = ia + off * 4u;
		if (!k || k > 65535u || (at & 3u)) {
			static unsigned said;
			if (said++ < 8u)
				xsdk_log_write("gow: GPU: a CPU-path draw left out: %u indices at %08X (%u of %u, %u vertices)", (unsigned)k,
					(unsigned)at, (unsigned)off, (unsigned)ni, (unsigned)nv);
			break;
		}
		xsdk_gpu_draw_indexed(XSDK_PRIMITIVE_TRIANGLE_LIST, at, k, true);
		off += k;
	}
	if (!g_set.valid)
		g_set.raster = 0; /* the target's: none */
	g_set.valid = true;
	return true;
}

/* a rectangle in target pixels (z the window depth) */
static void quad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, float z, uint32_t rgba)
{
	GxmGpuVertex q[4] = {
		{x0, y0, z, 1.f, rgba, u0, v0},
		{x1, y0, z, 1.f, rgba, u1, v0},
		{x0, y1, z, 1.f, rgba, u0, v1},
		{x1, y1, z, 1.f, rgba, u1, v1},
	};
	static const uint32_t idx[6] = {0, 1, 2, 2, 1, 3};
	put_triangles(q, 4, idx, 6, 1.f, 1.f);
}

/* ---- set-up ---- */
static bool make_texture(XsdkTexture *t, uint32_t w, uint32_t h, const uint32_t *rgba)
{
	if (!NT_SUCCESS(xsdk_texture_create(t, XSDK_FORMAT_A8R8G8B8, w, h, 1, true)))
		return false;
	uint32_t *argb = malloc((size_t)w * h * 4u);
	if (!argb)
		return false;
	for (uint32_t i = 0; i < w * h; ++i) {
		uint32_t c = rgba[i];
		argb[i] = (c & 0xFF00FF00u) | (c & 0xFFu) << 16 | (c >> 16 & 0xFFu);
	}
	xsdk_texture_upload(t, 0, argb, w * 4u);
	free(argb);
	xsdk_gpu_invalidate(t->address, t->size_bytes);
	return true;
}

bool gxm_gpu_init(uint32_t display_width, uint32_t display_height)
{
	gxm_gpu_lock();
	g_display_w = display_width;
	g_display_h = display_height;
	NTSTATUS st = xsdk_shader_load(&g_vs, gxm_draw_vert.container, gxm_draw_vert.container_bytes);
	if (NT_SUCCESS(st))
		st = xsdk_shader_load(&g_ps, gxm_draw_frag.container, gxm_draw_frag.container_bytes);
	if (NT_SUCCESS(st))
		st = xsdk_shader_set_vertex_layout(&g_vs, g_layout, 3, (const uint32_t[]){VERTEX_BYTES});
	if (NT_SUCCESS(st))
		st = xsdk_shader_load(&g_ps_yuv, gxm_yuv_frag.container, gxm_yuv_frag.container_bytes);
	if (NT_SUCCESS(st))
		st = xsdk_shader_load(&g_ps_fog, gxm_fog_frag.container, gxm_fog_frag.container_bytes);
	if (NT_SUCCESS(st))
		g_have_present = NT_SUCCESS(xsdk_shader_load(&g_ps_present, gxm_present_frag.container,
			gxm_present_frag.container_bytes));
	if (NT_SUCCESS(st))
		g_have_fxaa = NT_SUCCESS(xsdk_shader_load(&g_ps_fxaa, gxm_fxaa_frag.container, gxm_fxaa_frag.container_bytes));
	if (NT_SUCCESS(st))
		g_have_yuvp = NT_SUCCESS(xsdk_shader_load(&g_ps_yuvp, gxm_yuvp_frag.container, gxm_yuvp_frag.container_bytes));
	if (NT_SUCCESS(st))
		st = xsdk_shader_load(&g_vs_mesh, gxm_mesh_vert.container, gxm_mesh_vert.container_bytes);
	if (NT_SUCCESS(st))
		st = xsdk_shader_set_vertex_layout(&g_vs_mesh, g_mesh_layout, 5, (const uint32_t[]){GXM_MESH_VERTEX_BYTES});
	if (!NT_SUCCESS(st)) {
		xsdk_log_write("gow: GPU: the GXM shaders didn't load: 0x%08X (CPU rasterizer kept)", (unsigned)st);
		gxm_gpu_unlock();
		return false;
	}
	g_ring = xsdk_gpu_alloc(RING_BYTES);
	{
		FILE *f = fopen("uniform_cpu.txt", "rb");
		g_uniform_off = f != 0;
		if (f)
			fclose(f);
		xsdk_log_write("gow: GPU: uniform blocks %s", g_uniform_off ? "set by the CPU (uniform_cpu.txt)" : "loaded by the GPU where they can be");
	}
	/* 48 MB first: 32 filled in fights (each time a stall of 100-400 ms). 64 with the rest once left the console short,
	 * before the game's memory got RAM only when touched (~200 MB stay free in play now).
	 * 80: 64 still filled on the console at the magics and in fights, with 110 MB (GoW II) and 140 MB free */
	static const uint32_t pools[] = {80u << 20, 64u << 20, 56u << 20, 48u << 20, 40u << 20, 32u << 20, 24u << 20, 16u << 20};
	for (unsigned i = 0; i < sizeof pools / sizeof pools[0] && !g_pool; ++i) {
		g_pool = xsdk_gpu_alloc(pools[i]);
		g_pool_bytes = g_pool ? pools[i] : 0;
	}
	uint32_t white = 0xFFFFFFFFu;
	if (!g_ring || !g_pool || !make_texture(&g_white, 1, 1, &white)) {
		xsdk_log_write("gow: GPU: no GPU memory for the GXM path (CPU rasterizer kept)");
		gxm_gpu_unlock();
		return false;
	}
	g_ring_gpu = xsdk_gpu_address(g_ring);
	g_pool_gpu = xsdk_gpu_address(g_pool);
	for (int k = 0; k < 3; ++k) {
		/* on screen (y down, as the Vita's): 1 culls clockwise triangles, 2 counter-clockwise ones */
		XsdkRaster r = {.cull = k == 0 ? XSDK_CULL_NONE : k == 1 ? XSDK_CULL_FRONT : XSDK_CULL_BACK,
			.front_clockwise = true, .fill = XSDK_FILL_SOLID};
		xsdk_gpu_raster_state(&g_raster[k], &r);
	}
	g_free[0].off = 0;
	g_free[0].size = g_pool_bytes;
	g_free_n = 1;
	for (int c = 0; c < 2; ++c) {
		/* anisotropic, 4 at most: floors and walls seen from the side stay sharp. The GPU has the time for it (the
		 * console's logs never have the CPU waiting for it) */
		XsdkSampler s = {.mag_filter = XSDK_FILTER_LINEAR, .min_filter = XSDK_FILTER_LINEAR, .max_anisotropy = 4u,
			.mip_filter = XSDK_FILTER_LINEAR, .address_u = c ? XSDK_ADDRESS_CLAMP : XSDK_ADDRESS_WRAP,
			.address_v = c ? XSDK_ADDRESS_CLAMP : XSDK_ADDRESS_WRAP};
		xsdk_texture_sampler_state(&g_sampler[c], &s);
	}
	{
		XsdkSampler s = {.mag_filter = XSDK_FILTER_POINT, .min_filter = XSDK_FILTER_POINT,
			.mip_filter = XSDK_FILTER_POINT, .address_u = XSDK_ADDRESS_CLAMP, .address_v = XSDK_ADDRESS_CLAMP};
		xsdk_texture_sampler_state(&g_sampler[2], &s);
	}
	{
		XsdkSampler s = {.mag_filter = XSDK_FILTER_LINEAR, .min_filter = XSDK_FILTER_LINEAR, .max_anisotropy = 4u,
			.mip_filter = XSDK_FILTER_LINEAR, .lod_bias = -0.75f, .address_u = XSDK_ADDRESS_CLAMP,
			.address_v = XSDK_ADDRESS_CLAMP};
		xsdk_texture_sampler_state(&g_sampler[3], &s);
	}
	for (int t = 0; t < 2; ++t)
		for (int f = 0; f < 8; ++f)
			for (int w = 0; w < 2; ++w) {
				XsdkDepthStencil d = {.depth_test = t != 0, .depth_write = t && w, .depth_compare = (uint32_t)f};
				xsdk_gpu_depth_stencil_state(&g_depth[t][f][w], &d);
			}
	/* the Xbox buttons: A, B, X, Y from the UI art (tools/make_xbox_ui.py); the plain dark disc drawn */
	{
		extern const unsigned gow_xbox_button_size;
		extern const uint32_t gow_xbox_buttons[];
		enum { BS = 64 };
		uint32_t n = gow_xbox_button_size;
		uint32_t *img = malloc(BS * BS * 4);
		g_have_buttons = img != 0;
		for (int b = 0; b < 4 && img; ++b) {
			memcpy(img, gow_xbox_buttons + (size_t)b * n * n, (size_t)n * n * 4u);
			g_have_buttons &= make_texture(&g_buttons[b], n, n, img);
		}
		if (img) {
			gxm_soft_button_image(-1, img, BS);
			g_have_buttons &= make_texture(&g_buttons[4], BS, BS, img);
		}
		free(img);
		extern const unsigned gow_xbox_key_w, gow_xbox_key_h;
		extern const uint32_t gow_xbox_keys[];
		g_have_keys = make_texture(&g_keys[0], gow_xbox_key_w, gow_xbox_key_h, gow_xbox_keys) &&
			make_texture(&g_keys[1], gow_xbox_key_w, gow_xbox_key_h, gow_xbox_keys + gow_xbox_key_w * gow_xbox_key_h);
		extern const unsigned gow_xbox_trigger_size;
		extern const uint32_t gow_xbox_triggers[];
		uint32_t ts = gow_xbox_trigger_size;
		g_have_triggers = true;
		for (unsigned k = 0; k < 4u; ++k)
			g_have_triggers = g_have_triggers && make_texture(&g_triggers[k], ts, ts, gow_xbox_triggers + (size_t)k * ts * ts);
		extern const unsigned gow_xbox_name_w, gow_xbox_name_h;
		extern const uint32_t gow_xbox_names[];
		g_have_names = make_texture(&g_names[0], gow_xbox_name_w, gow_xbox_name_h, gow_xbox_names) &&
			make_texture(&g_names[1], gow_xbox_name_w, gow_xbox_name_h, gow_xbox_names + gow_xbox_name_w * gow_xbox_name_h);
		extern const unsigned gow_xbox_return_w, gow_xbox_return_h;
		extern const uint32_t gow_xbox_returns[];
		g_have_returns = true;
		for (unsigned l = 0; l < 3u; ++l)
			g_have_returns = g_have_returns && make_texture(&g_returns[l], gow_xbox_return_w, gow_xbox_return_h,
				gow_xbox_returns + (size_t)l * gow_xbox_return_w * gow_xbox_return_h);
		extern const unsigned gow_xbox_controls_w, gow_xbox_controls_h;
		extern const uint32_t gow_xbox_controls[];
		g_have_controls = make_texture(&g_controls_tex, gow_xbox_controls_w, gow_xbox_controls_h, gow_xbox_controls);
		extern const unsigned gow_xbox_language_w, gow_xbox_language_h;
		extern const uint32_t gow_xbox_language[];
		g_have_lang = make_texture(&g_lang_tex, gow_xbox_language_w, gow_xbox_language_h, gow_xbox_language);
		xsdk_log_write("gow: GPU: controls screen image %ux%u %s", gow_xbox_controls_w, gow_xbox_controls_h,
			g_have_controls ? "ready" : "not made (no memory)");
	}
	g_ready = true;
	xsdk_log_write("gow: GPU: GXM draws on Xenos (texture pool %u MiB, vertex ring %u MiB)",
		(unsigned)(g_pool_bytes >> 20), (unsigned)(RING_BYTES >> 20));
	gxm_gpu_unlock();
	return true;
}

/* ---- scenes ---- */
void gxm_gpu_begin_scene(uint32_t target, uint32_t width, uint32_t height, uint32_t depth_key, bool load,
	float background)
{
	if (!g_ready || !target || !width || !height || width > 2048u || height > 2048u)
		return;
	gxm_gpu_lock();
	__atomic_store_n(&g_active, true, __ATOMIC_RELEASE);
	Rt *rt = rt_of(target);
	uint32_t aw = (width + 31u) & ~31u, ah = (height + 31u) & ~31u, pw = aw, ph = ah;
	static bool no_large; /* there was no memory for one */
	if (width == 720u && height == 408u && !no_large && ((g_mvh.drawn && g_frame - g_mvh.frame <= 2u) || hd_scene())) {
		/* a 1280x720 movie is playing: the picture as large as itself (and the subtitles drawn over it). God of War II:
		 * always (hd_scene) */
		aw = width, ah = height;
		pw = 1280u, ph = 720u;
	}
	static XsdkTexture old; /* the surface's texture at its size before, until its contents are drawn in the new one */
	static bool have_old;
	static uint32_t old_frame;
	float old_u = 1.f, old_v = 1.f;
	if (have_old && g_frame - old_frame > 3u) {
		gpu_wait_timed(xsdk_gpu_fence(), 1000);
		xsdk_texture_free(&old);
		have_old = false;
	}
	bool carry = false;
	if (rt && (rt->w != width || rt->h != height || rt->pw != pw || rt->ph != ph)) {
		/* the surface was made again at another size: its texture too (the GPU may still read the old one) */
		gpu_wait_timed(xsdk_gpu_fence(), 1000);
		if (rt->w == width && rt->h == height && rt->content) {
			if (have_old)
				xsdk_texture_free(&old);
			old = rt->tex;
			old_frame = g_frame;
			old_u = (float)width / (float)rt->aw, old_v = (float)height / (float)rt->ah;
			have_old = carry = true;
		} else
			xsdk_texture_free(&rt->tex);
		rt->made = false;
		rt = 0;
	}
	if (!rt) {
		Rt *slot = 0;
		for (int i = 0; i < MAX_RTS && !slot; ++i)
			if (!g_rts[i].made)
				slot = &g_rts[i];
		if (!slot) {
			slot = &g_rts[0];
			for (int i = 1; i < MAX_RTS; ++i)
				if (g_rts[i].used < slot->used)
					slot = &g_rts[i];
			gpu_wait_timed(xsdk_gpu_fence(), 1000);
			xsdk_texture_free(&slot->tex);
			slot->made = false;
		}
		memset(slot, 0, sizeof *slot);
		bool made = NT_SUCCESS(xsdk_texture_create(&slot->tex, XSDK_FORMAT_A8R8G8B8, pw, ph, 1, true));
		if (!made && pw != aw) {
			no_large = true;
			xsdk_log_write("gow: GPU: no memory for a 1280x720 target: the movies at 720x408");
			aw = pw = (width + 31u) & ~31u, ah = ph = (height + 31u) & ~31u;
			made = NT_SUCCESS(xsdk_texture_create(&slot->tex, XSDK_FORMAT_A8R8G8B8, pw, ph, 1, true));
		}
		if (!made) {
			xsdk_log_write("gow: GPU: no memory for a %ux%u render target", (unsigned)pw, (unsigned)ph);
			g_cur = 0;
			gxm_gpu_unlock();
			return;
		}
		slot->addr = target;
		slot->w = width;
		slot->h = height;
		slot->aw = aw;
		slot->ah = ah;
		slot->pw = pw;
		slot->ph = ph;
		slot->made = true;
		rt = slot;
		xsdk_log_write("gow: GPU: render target %08X, %ux%u%s", (unsigned)target, (unsigned)width, (unsigned)height,
			pw == aw ? "" : hd_scene() ? ", drawn at 1280x720" : ", at 1280x720 for a movie");
	}
	rt->used = g_frame;
	g_cur = rt;
	++g_nscenes;
	++g_scene_id;
	uint32_t samples = depth_key && aw >= 320u && ah >= 192u && pw == aw ? msaa_samples() : 1u;
	if (rt->samples != samples)
		rt->samples = samples; /* (its colour block at the other count isn't matched: a new one, drawn back from the texture) */
	uint32_t tiles = xsdk_gpu_target_sample_tiles(pw, ph, samples), ctile = 0, dtile = 0;
	bool cfresh = true, dfresh = true;
	g_no_depth = !depth_key && pw != aw;
	for (int attempt = 0; attempt < 2; ++attempt) {
		if (g_no_depth) {
			/* (see g_no_depth) its colour block for both */
			if (edram_block(0, target, pw, ph, samples, tiles, &ctile, &cfresh)) {
				dtile = ctile;
				break;
			}
			edram_forget_all();
			continue;
		}
		/* no depth surface: a scratch depth block (depth is off for such scenes) */
		/* depth first: making room for it lets colour go, the block just taken with it */
		if (edram_block(1, depth_key ? depth_key : 0xFFFFFFFFu, pw, ph, samples, tiles, &dtile, &dfresh) &&
			edram_block(0, target, pw, ph, samples, tiles, &ctile, &cfresh))
			break;
		edram_forget_all();
	}
	rt->color_tile = ctile;
	rt->depth_tile = dtile;
	if (g_frame >= 1000u && g_frame < 4000u && g_frame % 500u < 2u)
		xsdk_log_write("gow: GPU: scene f%u: target %08X %ux%u depth %08X load %d bg %.3f: colour tile %u%s, depth tile %u%s; "
			"next %u low %u", (unsigned)g_frame, (unsigned)target, (unsigned)width, (unsigned)height, (unsigned)depth_key,
			load, background, (unsigned)ctile, cfresh ? " fresh" : "", (unsigned)dtile, dfresh ? " fresh" : "",
			(unsigned)g_edram_next, (unsigned)g_depth_low);
	bool restore = carry || (cfresh && rt->content); /* what the surface held, drawn back into eDRAM */
	{
		extern unsigned gxm_gpu_debug;
		if ((gxm_gpu_debug & 0x1000u) && (load || cfresh) && g_frame % 150u < 24u)
			xsdk_log_write("gow: GPU: seq: f %u begin %08X depth %08X load %d: colour %s tile %u, depth %s tile %u",
				(unsigned)g_frame, (unsigned)target, (unsigned)depth_key, (int)load, cfresh ? "fresh" : "kept", (unsigned)ctile,
				dfresh ? "LOST" : "kept", (unsigned)dtile);
	}
	if (dfresh)
		load = false; /* nothing kept to load */
	bool depth = depth_key != 0;
	set_target(rt);
	set_scissor(0, 0, aw, ah);
	if (restore) {
		/* what the surface held: drawn back into eDRAM */
		set_blend(false, 0, XSDK_WRITE_ALL);
		set_depth(false, 0, false);
		extern unsigned gxm_gpu_debug; /* diagnostics: 0x200 magenta in place of what the surface held */
		set_program((gxm_gpu_debug & 0x200u) ? &g_white : carry ? &old : &rt->tex, 1, -1.f);
		quad(0, 0, carry ? (float)width : (float)aw, carry ? (float)height : (float)ah, 0.f, 0.f, old_u, old_v, 0.f, (gxm_gpu_debug & 0x200u) ? 0xFFFF00FFu : 0xFFFFFFFFu);
	}
	if (depth && !load) {
		/* the depth clear: a screen of the background depth, written always, no colour */
		float z = background < 0.f ? 0.f : background > 1.f ? 1.f : background;
		set_blend(false, 0, 0);
		set_depth_stencil(&(GxmGpuDraw){.depth_test = true, .depth_func = XSDK_COMPARE_ALWAYS, .depth_write = true, .stencil = 0xFFFF2227u}); /* and the stencil: 0 */
		set_program(&g_white, 0, -1.f);
		quad(0, 0, (float)aw, (float)ah, 0.f, 0.f, 1.f, 1.f, z, 0xFFFFFFFFu);
	}
	gxm_gpu_unlock();
}

static bool present_locked(uint32_t base, uint32_t width, uint32_t height);
/* a present waiting for the scene being drawn to end (gxm_gpu_present) */
static struct {
	bool on;
	uint32_t base, width, height;
} g_present_wait;
void gxm_gpu_end_scene(void)
{
	if (!g_ready)
		return;
	gxm_gpu_lock();
	if (g_cur) {
		/* the surface into its texture; eDRAM kept as it is, so the next scene on it goes on from there */
		xsdk_gpu_set_resolve_clears(false, false);
		xsdk_gpu_resolve_texture(&g_cur->tex, 0);
		g_cur->content = true;
		/* a resolve leaves no target behind: set again for whatever draws next */
		set_target(g_cur);
	}
	g_cur = 0;
	if (g_present_wait.on) {
		g_present_wait.on = false;
		present_locked(g_present_wait.base, g_present_wait.width, g_present_wait.height);
	}
	gxm_gpu_unlock();
}

/* GXM's colour mask (R 8, G 4, B 2, A 1) to Xenos's (R 1, G 2, B 4, A 8) */
static uint32_t xmask(uint32_t m)
{
	return (m & 8u ? XSDK_WRITE_RED : 0u) | (m & 4u ? XSDK_WRITE_GREEN : 0u) | (m & 2u ? XSDK_WRITE_BLUE : 0u) |
		(m & 1u ? XSDK_WRITE_ALPHA : 0u);
}

/* ---- GoW's fog ----
 * Fog.psp2fx draws a factor from the scene's depth into a surface of its own (its fragment program samples the depth
 * surface as a texture: eDRAM's depth, resolved here into a D24S8 texture), then the fog layers, each its texture times
 * the vertex colour times that factor, blended ONE, 1 - SA with the factor as alpha: f C T + dst (1 - f). Two samplers
 * read one texture on the console (see shaders/gxm_yuv.frag), so a layer goes in two steps: the factor into the
 * target's alpha, then C T blended DST_ALPHA, 1 - DST_ALPHA, alpha left alone. */
static struct {
	XsdkTexture tex;
	bool made;
	uint32_t key, w, h, scene;
} g_dt;
static uint32_t g_draw_seq; /* draws so far: a layer right after another needs no factor written again */
static struct {
	uint32_t seq, scene, tex;
	float off[2];
} g_fog_alpha;

/* the depth surface key's eDRAM depth as a texture, resolved once a scene; 0 if eDRAM no longer holds it */
static const XsdkTexture *depth_texture_of(uint32_t key)
{
	int b = -1;
	for (int i = 0; i < MAX_BLOCKS && b < 0; ++i)
		if (g_ed[i].live && g_ed[i].kind == 1u && g_ed[i].key == key)
			b = i;
	if (b < 0 || !g_cur)
		return 0;
	uint32_t w = g_ed[b].w, h = g_ed[b].h;
	if (g_dt.made && (g_dt.w != w || g_dt.h != h)) {
		gpu_wait_timed(xsdk_gpu_fence(), 1000);
		xsdk_texture_free(&g_dt.tex);
		g_dt.made = false;
	}
	if (!g_dt.made) {
		if (!NT_SUCCESS(xsdk_texture_create(&g_dt.tex, XSDK_FORMAT_D24S8, w, h, 1, true)))
			return 0;
		g_dt.made = true;
		g_dt.w = w;
		g_dt.h = h;
		g_dt.scene = ~0u;
		xsdk_log_write("gow: GPU: fog: depth %08X as a %ux%u texture", (unsigned)key, (unsigned)w, (unsigned)h);
	}
	if (g_dt.scene != g_scene_id || g_dt.key != key) {
		/* colour on the depth's own tiles, unwritten: a colour block elsewhere, w x h from it, could run past eDRAM */
		xsdk_gpu_set_target_samples_at(w, h, g_ed[b].samples ? g_ed[b].samples : 1u, g_ed[b].tile, g_ed[b].tile);
		xsdk_gpu_set_resolve_clears(false, false);
		xsdk_gpu_resolve_depth_texture(&g_dt.tex); /* (sample 0 of each pixel at 2 and 4) */
		set_target(g_cur);
		g_dt.scene = g_scene_id;
		g_dt.key = key;
	}
	return &g_dt.tex;
}

static bool apply_state_of(int prog, const GxmGpuDraw *d, const XsdkTexture **tex, float *us, float *vs)
{
	++g_draw_seq;
	g_bias_factor = g_bias_units = 0; /* until the draw's own state below: what draws first (the fog's) has none */
	if (d->fog == 2) {
		Rt *f = rt_of(d->fog_tex);
		{
			static int said;
			if (said++ < 6)
				xsdk_log_write("gow: GPU: fog layer: factor texture %08X -> surface %ux%u content %d, target %08X, offset %.4f %.4f",
					(unsigned)d->fog_tex, f ? (unsigned)f->w : 0u, f ? (unsigned)f->h : 0u, f ? f->content : 0,
					g_cur ? (unsigned)g_cur->addr : 0u, d->fog_c[0], d->fog_c[1]);
		}
		if (!f || !f->content || !g_cur)
			return false;
		if (g_fog_alpha.seq + 1u != g_draw_seq || g_fog_alpha.scene != g_scene_id || g_fog_alpha.tex != d->fog_tex ||
			g_fog_alpha.off[0] != d->fog_c[0] || g_fog_alpha.off[1] != d->fog_c[1]) {
			/* the factor into the target's alpha: texcoord = the screen's 0..1 plus gfogscreenoffset */
			float sx = (float)f->w / (float)f->aw, sy = (float)f->h / (float)f->ah;
			{
				extern unsigned gxm_gpu_debug; /* diagnostics: 0x80000000 the factor shown as grey, the layers left out */
				set_blend(false, 0, (gxm_gpu_debug & 0x80000000u) ? XSDK_WRITE_ALL : XSDK_WRITE_ALPHA);
			}
			set_depth(false, 0, false);
			set_scissor(0, 0, g_cur->aw, g_cur->ah);
			set_program(&f->tex, 1, -1.f);
			/* (a factor of the target's size is read pixel for pixel: gfogscreenoffset, half a pixel, with the factor
			 * pass's own offsets moved the fog a pixel off what it lies on: dark rims beside the snowflakes) */
			bool same = f->w == g_cur->w && f->h == g_cur->h;
			float ox = same ? 0.f : d->fog_c[0], oy = same ? 0.f : d->fog_c[1];
			quad(0.f, 0.f, (float)g_cur->w, (float)g_cur->h, ox * sx, oy * sy, (1.f + ox) * sx, (1.f + oy) * sy, 0.f,
				0xFFFFFFFFu);
			g_fog_alpha.scene = g_scene_id;
			g_fog_alpha.tex = d->fog_tex;
			g_fog_alpha.off[0] = d->fog_c[0];
			g_fog_alpha.off[1] = d->fog_c[1];
		}
		{
			extern unsigned gxm_gpu_debug;
			if (gxm_gpu_debug & 0x80000000u) {
				g_fog_alpha.seq = g_draw_seq;
				return false;
			}
		}
		GxmGpuDraw o = *d;
		o.fog = 0;
		o.blend = true;
		/* DST_ALPHA, 1 - DST_ALPHA, add; red, green, blue. The magics' fog (GoW I's Poseidon's Rage) is ONE, ONE, reverse
		 * subtract: it darkens what is far; drawn as the usual one it laid its colour over the whole screen */
		uint32_t fn = d->blend ? (d->blend_info >> 8) & 15u : 1u, cd = d->blend ? (d->blend_info >> 20) & 15u : 5u;
		o.blend_info = (cd == 1u ? 1u : 9u) << 20 | 8u << 16 | (fn ? fn : 1u) << 8 | 0xEu;
		o.premultiply = false;
		o.alpha_ref = -1.f;
		bool ok = apply_state_of(prog, &o, tex, us, vs);
		g_fog_alpha.seq = g_draw_seq;
		return ok;
	}
	if (d->fog == 1) {
		const XsdkTexture *t = depth_texture_of(d->tex[0]);
		if (!t)
			return false;
		uint32_t tw = d->tex[2] & 0xFFFFu, th = d->tex[2] >> 16;
		/* (the depth of a surface drawn larger than the game's: its coordinates in the game's pixels) */
		float dw = g_cur->pw == g_dt.w ? (float)g_cur->aw : (float)g_dt.w, dh = g_cur->ph == g_dt.h ? (float)g_cur->ah : (float)g_dt.h;
		*us = tw ? (float)tw / dw : 1.f;
		*vs = th ? (float)th / dh : 1.f;
		*tex = t;
		set_blend(d->blend, d->blend_info, d->blend ? xmask(d->blend_info & 0xFu) : XSDK_WRITE_ALL);
		set_depth(false, 0, false);
		set_scissor(d->clip_x0, d->clip_y0, d->clip_x1, d->clip_y1);
		if (!g_set.valid || g_set.prog != prog || !g_set.yuv) {
			xsdk_gpu_set_shaders(prog == 2 ? &g_vs_mesh : &g_vs, &g_ps_fog);
			g_native_vs_set = g_native_ps_set = 0;
			xsdk_built_shader_set_literals(prog == 2 ? &gxm_mesh_vert : &gxm_draw_vert);
			xsdk_built_shader_set_literals(&gxm_fog_frag);
			g_set.prog = prog;
		}
		g_set.yuv = true; /* a pixel shader of its own: the next draw sets its own again */
		if (prog == 1)
			set_raster(0);
		xsdk_gpu_set_texture(GXM_FOG_FRAG_SAMPLER_0_0, t, &g_sampler[2]);
		/* the two samples a pixel apart are for a factor smaller than the depth: at its size, the pixel's own depth */
		float k = g_cur && tw == g_cur->w && th == g_cur->h ? 0.f : 1.f;
		float c[8] = {d->fog_c[0], d->fog_c[1], d->fog_c[2], d->fog_c[3], d->fog_c[4] * *us * k, d->fog_c[5] * *us * k,
			d->fog_c[6] * *vs * k, 0.f};
		xsdk_gpu_set_pixel_constants(GXM_FOG_FRAG_PUSH, c, GXM_FOG_FRAG_PUSH_REGISTERS);
		g_set.tex = 0;
		g_set.alpha_ref = -12345.f;
		static int said;
		if (said++ < 4)
			xsdk_log_write("gow: GPU: fog factor: depth %08X (%ux%u), p %.4f %.4f %.4f %.4f, offsets %.4f %.4f %.4f",
				(unsigned)d->tex[0], (unsigned)tw, (unsigned)th, c[0], c[1], c[2], c[3], d->fog_c[4], d->fog_c[5],
				d->fog_c[6]);
		return true;
	}
	*us = *vs = 1.f;
	const XsdkTexture *t = &g_white;
	if (d->textured && !d->yuv) { /* (a movie's planes: below) */
		Rt *rt = rt_of(d->tex[0]);
		uint32_t tw = d->tex[2] & 0xFFFFu, th = d->tex[2] >> 16;
		if (rt && rt->content) {
			/* a surface drawn earlier: its texture, the coordinates scaled from the GXM texture's size. Also when it's
			 * the surface being drawn: its texture holds it as the last scene left it, which is what the Vita's scene
			 * reads (guest memory never receives the GPU's pixels, so reading it there showed stale frames) */
			t = &rt->tex;
			*us = tw ? (float)tw / (float)rt->aw : 1.f;
			*vs = th ? (float)th / (float)rt->ah : 1.f;
		} else {
			/* a texture inside a surface but not at its start (a part of it): not read from the GPU yet; said once */
			for (int i = 0; i < MAX_RTS; ++i) {
				Rt *o = &g_rts[i];
				if (o->made && d->tex[0] > o->addr && d->tex[0] < o->addr + o->w * o->h * 4u) {
					static uint32_t said[16];
					int k = 0;
					while (k < 16 && said[k] && said[k] != d->tex[0])
						++k;
					if (k < 16 && !said[k]) {
						said[k] = d->tex[0];
						xsdk_log_write("gow: GPU: texture %08X (%ux%u, format %08X) lies inside render target %08X",
							(unsigned)d->tex[0], (unsigned)tw, (unsigned)th, (unsigned)d->tex[1], (unsigned)o->addr);
					}
				}
			}
			t = texture_of(d->tex, d->palette);
			if (t == &g_tex_later)
				return false; /* (still being made: left out) */
		}
	}
	*tex = t;
	if (d->yuv) {
		/* Bink: its own pixel shader; the three planes packed into one texture */
		uint32_t mid = 0, mw = 0, mh = 0, hd_id = 0;
		int hd = gow_movie_hd_slot(&hd_id);
		t = 0;
		if (hd >= 0 && g_mvh.made[hd]) {
			t = &g_mvh.tex[hd];
			if (!g_mvh.drawn || g_mvh.id != hd_id)
				xsdk_gpu_invalidate(t->address, t->size_bytes); /* (written by movie.c's threads) */
			g_mvh.id = hd_id;
			g_mvh.frame = g_frame;
			g_mvh.drawn = true;
		} else {
			hd = -1;
			const uint32_t *argb = gow_movie_packed(&mid, &mw, &mh);
			if (argb && mw == (d->tex[2] & 0xFFFFu) && mh == d->tex[2] >> 16)
				t = movie_texture(argb, mid, mw, mh);
		}
		if (!t) {
			g_yuv_cr = d->yuv_tex[0];
			g_yuv_cb = d->yuv_tex[1];
			t = texture_of(d->tex, 0);
		}
		g_yuv_cr = g_yuv_cb = 0;
		g_yuv_k = 0;
		*tex = t;
		set_blend(d->blend, d->blend_info, d->blend ? xmask(d->blend_info & 0xFu) : XSDK_WRITE_ALL);
		set_depth(d->depth_test, d->depth_func, d->depth_write);
		set_scissor(d->clip_x0, d->clip_y0, d->clip_x1, d->clip_y1);
		{
			/* (set each time: the 1280x720 movies' has another, and the fog's counts as one too) */
			xsdk_gpu_set_shaders(prog == 2 ? &g_vs_mesh : &g_vs, hd >= 0 ? &g_ps_yuvp : &g_ps_yuv);
			g_native_vs_set = g_native_ps_set = 0;
			xsdk_built_shader_set_literals(prog == 2 ? &gxm_mesh_vert : &gxm_draw_vert);
			xsdk_built_shader_set_literals(hd >= 0 ? &gxm_yuvp_frag : &gxm_yuv_frag);
			g_set.prog = prog;
			g_set.yuv = true;
		}
		if (prog == 1)
			set_raster(0);
		xsdk_gpu_set_texture(GXM_YUV_FRAG_SAMPLER_0_0, t, &g_sampler[1]);
		xsdk_gpu_set_pixel_constants(GXM_YUV_FRAG_PUSH, d->yuv_c, GXM_YUV_FRAG_PUSH_REGISTERS);
		g_set.tex = 0;
		g_set.alpha_ref = -12345.f; /* the movie's constants are over the alpha reference's register */
		return true;
	}
	g_bias_factor = d->bias_factor;
	g_bias_units = d->bias_units;
	uint32_t mask = d->depth_only ? 0u : d->blend ? xmask(d->blend_info & 0xFu) : XSDK_WRITE_ALL;
	set_blend(d->blend, d->blend_info, mask);
	set_depth_stencil(d);
	set_scissor(d->clip_x0, d->clip_y0, d->clip_x1, d->clip_y1);
	g_premul_next = d->premultiply ? 1.f : 0.f;
	g_fkind_next = (float)d->fkind;
	g_atest_next = (float)d->atest;
	{
		extern unsigned gxm_gpu_debug; /* diagnostics: 0x8000000 the models drawn with a white texture */
		if (prog == 2 && (gxm_gpu_debug & 0x8000000u))
			t = &g_white;
	}
	if (prog == 1)
		set_program(t, d->clamp ? 1 : 0, d->alpha_ref);
	else
		set_program_of(prog, t, d->clamp ? 1 : 0, d->alpha_ref);
	return true;
}

static bool apply_state(const GxmGpuDraw *d, const XsdkTexture **tex, float *us, float *vs)
{
	return apply_state_of(1, d, tex, us, vs);
}

void gxm_gpu_draw(const GxmGpuDraw *d, const GxmGpuVertex *v, uint32_t nv, const uint32_t *idx, uint32_t ni)
{
	if (!g_ready || !nv || ni < 3u)
		return;
	gxm_gpu_lock();
	uint64_t t0 = now_ns();
	if (g_cur) {
		const XsdkTexture *t;
		float us, vs;
		if (apply_state(d, &t, &us, &vs) && !put_triangles(v, nv, idx, ni, us, vs))
			++g_lost;
		g_bias_factor = g_bias_units = 0;
		g_tris += ni / 3u;
		++g_draws2d;
	} else {
		++g_lost;
	}
	g_ns_draw += now_ns() - t0;
	gxm_gpu_unlock();
}

void gxm_gpu_button(float x0, float y0, float x1, float y1, int button, float alpha, const GxmGpuDraw *state)
{
	if (!g_ready || !g_have_buttons)
		return;
	gxm_gpu_lock();
	if (g_cur) {
		/* the image is the disc's square; a little larger than the box, as the CPU path draws it */
		float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f, r = ((x1 - x0) + (y1 - y0)) * 0.25f;
		if (r < 3.f)
			r = 3.f;
		r = r * 1.2f + 1.f; /* the art's buttons have a rim and shadow around the disc */
		set_blend(true, 0x54541100u,XSDK_WRITE_RED | XSDK_WRITE_GREEN | XSDK_WRITE_BLUE); /* SA, 1 - SA, add */
		set_depth(false, 0, false);
		set_scissor(state->clip_x0, state->clip_y0, state->clip_x1, state->clip_y1);
		set_program(&g_buttons[button < 0 ? 4 : button & 3], 1, -1.f);
		uint32_t a = (uint32_t)((alpha < 0.f ? 0.f : alpha > 1.f ? 1.f : alpha) * 255.f + 0.5f);
		quad(cx - r, cy - r, cx + r, cy + r, 0.f, 0.f, 1.f, 1.f, 0.f, a << 24 | 0xFFFFFFu);
	}
	gxm_gpu_unlock();
}

void gxm_gpu_key(float x0, float y0, float x1, float y1, int key, float alpha, const GxmGpuDraw *state)
{
	if (!g_ready || !g_have_keys)
		return;
	gxm_gpu_lock();
	if (g_cur) {
		/* the art is 2:1 with a shadow around: centred on the Vita key's box, a little larger */
		float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f, hh = (y1 - y0) * 0.8f + 2.f, hw = hh * 2.f;
		set_blend(true, 0x54541100u, XSDK_WRITE_RED | XSDK_WRITE_GREEN | XSDK_WRITE_BLUE);
		set_depth(false, 0, false);
		set_scissor(state->clip_x0, state->clip_y0, state->clip_x1, state->clip_y1);
		set_program(&g_keys[key & 1], 1, -1.f);
		uint32_t a = (uint32_t)((alpha < 0.f ? 0.f : alpha > 1.f ? 1.f : alpha) * 255.f + 0.5f);
		quad(cx - hw, cy - hh, cx + hw, cy + hh, 0.f, 0.f, 1.f, 1.f, 0.f, a << 24 | 0xFFFFFFu);
	}
	gxm_gpu_unlock();
}

/* the Xbox LT (0) or RT (1), square, centred on the box given (the Vita's touch prompt it stands for); LS (2), RS (3) */
void gxm_gpu_trigger(float x0, float y0, float x1, float y1, int which, float alpha, const GxmGpuDraw *state)
{
	if (!g_ready || !g_have_triggers)
		return;
	gxm_gpu_lock();
	if (g_cur) {
		float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f, w = x1 - x0, hgt = y1 - y0, h = (w > hgt ? w : hgt) * 0.5f;
		set_blend(true, 0x54541100u, XSDK_WRITE_RED | XSDK_WRITE_GREEN | XSDK_WRITE_BLUE);
		set_depth(false, 0, false);
		set_scissor(state->clip_x0, state->clip_y0, state->clip_x1, state->clip_y1);
		set_program(&g_triggers[which & 3], 1, -1.f);
		uint32_t a = (uint32_t)((alpha < 0.f ? 0.f : alpha > 1.f ? 1.f : alpha) * 255.f + 0.5f);
		quad(cx - h, cy - h, cx + h, cy + h, 0.f, 0.f, 1.f, 1.f, 0.f, a << 24 | 0xFFFFFFu);
	}
	gxm_gpu_unlock();
}

/* an animated Xbox prompt (the quick time events'): kind 0 a button (0 A, 1 B, 2 X, 3 Y), 1 a trigger (0 LT, 1 RT),
 * centred on cx, cy with half sizes rx, ry (rx smaller than ry: the button turning round, as GoW's own circle turns);
 * with the state's depth_test, at window depth z and behind what's nearer */
void gxm_gpu_icon(float cx, float cy, float rx, float ry, int kind, int which, float alpha, float z, const GxmGpuDraw *state)
{
	if (!g_ready || (kind ? !g_have_triggers : !g_have_buttons))
		return;
	gxm_gpu_lock();
	if (g_cur) {
		float a = alpha < 0.f ? 0.f : alpha > 1.f ? 1.f : alpha;
		set_blend(true, 0x54541100u, XSDK_WRITE_RED | XSDK_WRITE_GREEN | XSDK_WRITE_BLUE);
		set_depth(state->depth_test, XSDK_COMPARE_LESS_EQUAL, false);
		set_scissor(state->clip_x0, state->clip_y0, state->clip_x1, state->clip_y1);
		set_program(kind ? &g_triggers[which & 1] : &g_buttons[which & 3], 1, -1.f);
		float sx = kind ? 1.f : 1.2f; /* the buttons' art has a rim and shadow around the disc */
		quad(cx - rx * sx, cy - ry * sx, cx + rx * sx, cy + ry * sx, 0.f, 0.f, 1.f, 1.f, z,
			(uint32_t)(a * 255.f + 0.5f) << 24 | 0xFFFFFFu);
	}
	gxm_gpu_unlock();
}

/* the name LT (0) or RT (1) on a dark key, over the box given */
void gxm_gpu_name(float x0, float y0, float x1, float y1, int which, float alpha, const GxmGpuDraw *state)
{
	if (!g_ready || !g_have_names)
		return;
	gxm_gpu_lock();
	if (g_cur) {
		set_blend(true, 0x54541100u, XSDK_WRITE_RED | XSDK_WRITE_GREEN | XSDK_WRITE_BLUE);
		set_depth(false, 0, false);
		set_scissor(state->clip_x0, state->clip_y0, state->clip_x1, state->clip_y1);
		set_program(&g_names[which & 1], 1, -1.f);
		uint32_t a = (uint32_t)((alpha < 0.f ? 0.f : alpha > 1.f ? 1.f : alpha) * 255.f + 0.5f);
		quad(x0, y0, x1, y1, 0.f, 0.f, 1.f, 1.f, 0.f, a << 24 | 0xFFFFFFu);
	}
	gxm_gpu_unlock();
}

/* the port's words in the game's letters (runtime/vita/ui_text.inc), over the images made at the start; before their
 * first draw, the lock held */
static void ui_words(XsdkTexture *t, uint32_t w, uint32_t h, const uint32_t *rgba, int language, bool (*words)(uint32_t *, int, int, int))
{
	uint32_t *img = malloc((size_t)w * h * 4u);
	if (!img)
		return;
	memcpy(img, rgba, (size_t)w * h * 4u);
	if (words(img, (int)w, (int)h, language)) {
		for (uint32_t i = 0; i < w * h; ++i)
			img[i] = (img[i] & 0xFF00FF00u) | (img[i] & 0xFFu) << 16 | (img[i] >> 16 & 0xFFu);
		xsdk_texture_upload(t, 0, img, w * 4u);
		xsdk_gpu_invalidate(t->address, t->size_bytes);
	}
	free(img);
}
bool gow_ui_return_label(uint32_t *img, int w, int h, int language);
bool gow_ui_controls(uint32_t *img, int w, int h, int language);

/* "= Collection Menu" (the games' title screens) */
void gxm_gpu_return_label(float x0, float y0, float x1, float y1, int language, float alpha, const GxmGpuDraw *state)
{
	if (!g_ready || !g_have_returns)
		return;
	gxm_gpu_lock();
	language = language < 0 || language > 2 ? 0 : language;
	static bool words[3];
	if (!words[language]) {
		extern const unsigned gow_xbox_return_w, gow_xbox_return_h;
		extern const uint32_t gow_xbox_returns[];
		words[language] = true;
		ui_words(&g_returns[language], gow_xbox_return_w, gow_xbox_return_h,
			gow_xbox_returns + (size_t)language * gow_xbox_return_w * gow_xbox_return_h, language, gow_ui_return_label);
	}
	if (g_cur) {
		set_blend(true, 0x54541100u, XSDK_WRITE_RED | XSDK_WRITE_GREEN | XSDK_WRITE_BLUE);
		set_depth(false, 0, false);
		set_scissor(state->clip_x0, state->clip_y0, state->clip_x1, state->clip_y1);
		set_program(&g_returns[language], 1, -1.f);
		uint32_t a = (uint32_t)((alpha < 0.f ? 0.f : alpha > 1.f ? 1.f : alpha) * 255.f + 0.5f);
		quad(x0, y0, x1, y1, 0.f, 0.f, 1.f, 1.f, 0.f, a << 24 | 0xFFFFFFu);
	}
	gxm_gpu_unlock();
}

void gxm_gpu_controls(float x0, float y0, float x1, float y1, int language, const GxmGpuDraw *state)
{
	if (!g_ready || !g_have_controls)
		return;
	gxm_gpu_lock();
	static bool words;
	if (!words) {
		extern const unsigned gow_xbox_controls_w, gow_xbox_controls_h;
		extern const uint32_t gow_xbox_controls[];
		words = true;
		ui_words(&g_controls_tex, gow_xbox_controls_w, gow_xbox_controls_h, gow_xbox_controls, language, gow_ui_controls);
	}
	if (g_cur) {
		set_blend(true, 0x54541100u, XSDK_WRITE_RED | XSDK_WRITE_GREEN | XSDK_WRITE_BLUE); /* SA, 1 - SA, add */
		set_depth(false, 0, false);
		set_scissor(state->clip_x0, state->clip_y0, state->clip_x1, state->clip_y1);
		set_program(&g_controls_tex, 1, -1.f);
		quad(x0, y0, x1, y1, 0.f, 0.f, 1.f, 1.f, 0.f, 0xFFFFFFFFu);
	}
	gxm_gpu_unlock();
}

/* the language screen (before the collection starts, hle_sys.c gow_lang_choose), presented on its own: the art
 * filling the display, a frame around the flag chosen and the A button by "Confirm"; the lock held */
bool gxm_gpu_language_screen(int sel)
{
	if (!g_ready || !g_have_lang)
		return false;
	extern const unsigned gow_xbox_language_w, gow_xbox_language_h;
	extern const int gow_xbox_language_boxes[4][4]; /* the three flags (hle_sys.c's order), the A button */
	uint32_t address;
	if (!NT_SUCCESS(xsdk_present_begin(&address, 1000)))
		return false;
	edram_forget_all();
	xsdk_gpu_set_target(g_display_w, g_display_h);
	state_reset();
	Rt display = {.aw = g_display_w, .ah = g_display_h, .pw = g_display_w, .ph = g_display_h};
	g_cur = &display;
	set_blend(false, 0, XSDK_WRITE_ALL);
	set_depth(false, 0, false);
	set_scissor(0, 0, g_display_w, g_display_h);
	/* 16:9 in the display, centred */
	float k = (float)g_display_w / (float)gow_xbox_language_w;
	if ((float)gow_xbox_language_h * k > (float)g_display_h)
		k = (float)g_display_h / (float)gow_xbox_language_h;
	float ox = ((float)g_display_w - (float)gow_xbox_language_w * k) * 0.5f;
	float oy = ((float)g_display_h - (float)gow_xbox_language_h * k) * 0.5f;
	set_program(&g_lang_tex, 1, -1.f);
	quad(ox, oy, ox + (float)gow_xbox_language_w * k, oy + (float)gow_xbox_language_h * k, 0.f, 0.f, 1.f, 1.f, 0.f,
		0xFFFFFFFFu);
	const int *b = gow_xbox_language_boxes[sel < 0 || sel > 2 ? 0 : sel];
	float x0 = ox + (float)b[0] * k, y0 = oy + (float)b[1] * k, x1 = ox + (float)b[2] * k, y1 = oy + (float)b[3] * k;
	/* the frame: pulsing a little, white */
	static unsigned tick;
	++tick;
	float t = (float)(tick % 60u) / 60.f, g = (t < 0.5f ? t : 1.f - t) * 2.f;
	float m = 6.f + 3.f * g, w = 5.f;
	set_program(&g_white, 1, -1.f);
	quad(x0 - m, y0 - m, x1 + m, y0 - m + w, 0.f, 0.f, 1.f, 1.f, 0.f, 0xFFFFFFFFu);
	quad(x0 - m, y1 + m - w, x1 + m, y1 + m, 0.f, 0.f, 1.f, 1.f, 0.f, 0xFFFFFFFFu);
	quad(x0 - m, y0 - m, x0 - m + w, y1 + m, 0.f, 0.f, 1.f, 1.f, 0.f, 0xFFFFFFFFu);
	quad(x1 + m - w, y0 - m, x1 + m, y1 + m, 0.f, 0.f, 1.f, 1.f, 0.f, 0xFFFFFFFFu);
	if (g_have_buttons) {
		const int *a = gow_xbox_language_boxes[3];
		set_blend(true, 0x54541100u, XSDK_WRITE_RED | XSDK_WRITE_GREEN | XSDK_WRITE_BLUE);
		set_program(&g_buttons[0], 1, -1.f);
		quad(ox + (float)a[0] * k, oy + (float)a[1] * k, ox + (float)a[2] * k, oy + (float)a[3] * k, 0.f, 0.f, 1.f,
			1.f, 0.f, 0xFFFFFFFFu);
	}
	xsdk_gpu_set_resolve_clears(true, true);
	xsdk_gpu_resolve(address, g_display_w, g_display_h, 0xFF000000u);
	xsdk_present_end();
	g_cur = 0;
	state_reset();
	return true;
}

/* the present itself, the lock held */
/* ---- the frame's times, in the log: the game's CPU, the draw path, the GPU submission and the waits apart ---- */
static struct {
	uint64_t last_ns, second_start;
	uint32_t frames;
	double min_ms, max_ms, sum_ms;
	/* the last second's figures, shown */
	double fps, avg_ms, lo_ms, hi_ms, draw_ms, gpu_ms, upload_ms, tris, meshes, draws2d, native, wait_ms, rwait_ms, pwait_ms, spun, slept, lw_ms;
	uint64_t prev_wait_ns, prev_rwait_ns, prev_pwait_ns, prev_spun, prev_slept, prev_lw_us, prev_draw_ns, prev_draws, prev_native, prev_gns, prev_upns, prev_tris, prev_meshes, prev_2d;
	bool have;
} g_ov;

static bool g_ov_reset; /* a counter was zeroed within this window (the 5 s log does): its figures are short */
static uint64_t ov_delta(uint64_t now, uint64_t *prev)
{
	uint64_t d = now >= *prev ? now - *prev : now;
	g_ov_reset |= now < *prev;
	*prev = now;
	return d;
}

/* once a present: the frame's time, and once a second the figures, one line in 5 seconds in the log */
static void times_update(void)
{
	uint64_t now = now_ns();
	if (g_ov.last_ns) {
		double ms = (double)(now - g_ov.last_ns) / 1e6;
		if (!g_ov.frames || ms < g_ov.min_ms)
			g_ov.min_ms = ms;
		if (!g_ov.frames || ms > g_ov.max_ms)
			g_ov.max_ms = ms;
		g_ov.sum_ms += ms;
		g_ov.frames++;
	}
	g_ov.last_ns = now;
	if (!g_ov.second_start)
		g_ov.second_start = now;
	if (now - g_ov.second_start < 1000000000ull || !g_ov.frames)
		return;
	double f = (double)g_ov.frames, secs = (double)(now - g_ov.second_start) / 1e9;
	uint64_t dns, dn, nat;
	gxm_soft_counters(&dns, &dn, &nat);
	g_ov.fps = f / secs;
	g_ov.avg_ms = g_ov.sum_ms / f;
	g_ov.lo_ms = g_ov.min_ms;
	g_ov.hi_ms = g_ov.max_ms;
	g_ov.draw_ms = (double)ov_delta(dns, &g_ov.prev_draw_ns) / 1e6 / f;
	{
		extern uint64_t gow_hle_main_wait_ns(void);
		g_ov.wait_ms = (double)ov_delta(gow_hle_main_wait_ns(), &g_ov.prev_wait_ns) / 1e6 / f;
		extern uint64_t gow_hle_render_wait_ns(void);
		g_ov.rwait_ms = (double)ov_delta(gow_hle_render_wait_ns(), &g_ov.prev_rwait_ns) / 1e6 / f;
		extern uint64_t gow_hle_particle_wait_ns(void);
		g_ov.pwait_ms = (double)ov_delta(gow_hle_particle_wait_ns(), &g_ov.prev_pwait_ns) / 1e6 / f;
		extern void gow_hle_lock_stats(uint32_t *spun, uint32_t *slept, uint64_t *lw_main_us);
		uint32_t spun, slept;
		uint64_t lw_us;
		gow_hle_lock_stats(&spun, &slept, &lw_us);
		g_ov.lw_ms = (double)ov_delta(lw_us, &g_ov.prev_lw_us) / 1e3 / f;
		g_ov.spun = (double)ov_delta(spun, &g_ov.prev_spun) / f;
		g_ov.slept = (double)ov_delta(slept, &g_ov.prev_slept) / f;
	}
	(void)ov_delta(dn, &g_ov.prev_draws);
	g_ov.native = (double)ov_delta(nat, &g_ov.prev_native) / f;
	g_ov.gpu_ms = (double)ov_delta(g_ns_draw, &g_ov.prev_gns) / 1e6 / f;
	g_ov.upload_ms = (double)ov_delta(g_ns_upload, &g_ov.prev_upns) / 1e6 / f;
	g_ov.tris = (double)ov_delta(g_tris, &g_ov.prev_tris) / f;
	g_ov.meshes = (double)ov_delta(g_meshes, &g_ov.prev_meshes) / f;
	g_ov.draws2d = (double)ov_delta(g_draws2d, &g_ov.prev_2d) / f;
	g_ov.have = true;
	g_ov.frames = 0;
	g_ov.sum_ms = 0;
	g_ov.second_start = now;
	static uint64_t said;
	static double frames_said; /* frames since the last log line, for the main thread's calls per frame */
	frames_said += f;
	bool reset = g_ov_reset;
	g_ov_reset = false;
	if (reset || now - said < 5000000000ull)
		return;
	said = now;
	{
		extern void gow_vita_log_main_calls(double frames);
		gow_vita_log_main_calls(frames_said);
		frames_said = 0;
	}
	/* two threads side by side: the game's main thread (its logic) and its Render thread, whose busy time the draw
	 * path is part of. The frame takes the longer of the two, not their sum */
	double n = g_ov.avg_ms;
	xsdk_log_write("gow: times: %.1f fps, frame %.1f ms (%.1f-%.1f); main thread busy %.1f ms, waiting %.1f; Render busy %.1f ms, "
		"waiting %.1f, of it draw path %.1f ms (GPU submit %.1f, uploads %.1f); Particle busy %.1f ms; %.0f meshes (%.0f native), "
		"%.0f 2d, %.0f triangles; runtime lock collisions %.1f a frame (%.1f slept); main in lwmutex calls %.2f ms",
		g_ov.fps, n, g_ov.lo_ms, g_ov.hi_ms, n - g_ov.wait_ms, g_ov.wait_ms, n - g_ov.rwait_ms, g_ov.rwait_ms, g_ov.draw_ms,
		g_ov.gpu_ms, g_ov.upload_ms, n - g_ov.pwait_ms, g_ov.meshes, g_ov.native, g_ov.draws2d, g_ov.tris, g_ov.spun, g_ov.slept, g_ov.lw_ms);
}

static bool present_locked(uint32_t base, uint32_t width, uint32_t height)
{
	Rt *rt = rt_of(base);
	if (!rt || !rt->content) {
		return false;
	}
	uint32_t address;
	uint64_t p0 = now_ns();
	NTSTATUS st = xsdk_present_begin(&address, 1000);
	if (!NT_SUCCESS(st)) {
		static unsigned said;
		if (said++ < 8u)
			xsdk_log_write("gow: GPU: xsdk_present_begin failed: 0x%08X", (unsigned)st);
		return false;
	}
	/* the display target takes eDRAM from tile 0: the surfaces there are drawn back from their textures. The depth
	 * blocks, at eDRAM's other end, are left: the game's next frame may be half drawn, and no texture has its depth */
	uint32_t dtiles = xsdk_gpu_target_tiles(g_display_w, g_display_h);
	bool keep_depth = dtiles <= g_depth_low;
	if (keep_depth)
		edram_forget_colour();
	else
		edram_forget_all();
	xsdk_gpu_set_target_at(g_display_w, g_display_h, 0, XSDK_EDRAM_TILES - dtiles);
	state_reset();
	Rt display = {.aw = g_display_w, .ah = g_display_h, .pw = g_display_w, .ph = g_display_h};
	g_cur = &display;
	set_blend(false, 0, XSDK_WRITE_ALL);
	set_depth(false, 0, false);
	set_scissor(0, 0, g_display_w, g_display_h);
	uint32_t w = width && width <= rt->w ? width : rt->w, h = height && height <= rt->h ? height : rt->h;
	/* a movie playing: enlarged bicubic and sharpened (shaders/gxm_present.frag); the game itself as it was */
	extern unsigned gxm_gpu_debug; /* diagnostics: 0x40000000 movies enlarged as the game is */
	if (g_have_present && gow_movie_skip_decode() && !(gxm_gpu_debug & 0x40000000u) && g_display_w > w && rt->pw == rt->aw) {
		xsdk_gpu_set_shaders(&g_vs, &g_ps_present);
		xsdk_built_shader_set_literals(&gxm_draw_vert);
		xsdk_built_shader_set_literals(&gxm_present_frag);
		xsdk_gpu_set_texture(GXM_PRESENT_FRAG_SAMPLER_0_0, &rt->tex, &g_sampler[1]);
		float pc[8] = {(float)rt->aw, (float)rt->ah, 1.f / (float)rt->aw, 1.f / (float)rt->ah, 0.35f, 0.f, 0.f, 0.f};
		xsdk_gpu_set_pixel_constants(GXM_PRESENT_FRAG_PUSH, pc, GXM_PRESENT_FRAG_PUSH_REGISTERS);
		g_set.valid = false;
	} else if (g_have_fxaa && fxaa_on() && rt->pw == rt->aw) {
		/* the game: FXAA on the way to the display (shaders/gxm_fxaa.frag) */
		xsdk_gpu_set_shaders(&g_vs, &g_ps_fxaa);
		xsdk_built_shader_set_literals(&gxm_draw_vert);
		xsdk_built_shader_set_literals(&gxm_fxaa_frag);
		xsdk_gpu_set_texture(GXM_FXAA_FRAG_SAMPLER_0_0, &rt->tex, &g_sampler[1]);
		float pc[8] = {(float)rt->aw, (float)rt->ah, 1.f / (float)rt->aw, 1.f / (float)rt->ah, 0.166f, 0.0625f, 8.f, 0.6f};
		xsdk_gpu_set_pixel_constants(GXM_FXAA_FRAG_PUSH, pc, GXM_FXAA_FRAG_PUSH_REGISTERS);
		g_set.valid = false;
	} else {
		set_program(&rt->tex, 1, -1.f);
	}
	quad(0, 0, (float)g_display_w, (float)g_display_h, 0.f, 0.f, (float)w / (float)rt->aw, (float)h / (float)rt->ah,
		0.f, 0xFFFFFFFFu);
	times_update();
	xsdk_gpu_set_resolve_clears(true, !keep_depth);
	xsdk_gpu_resolve(address, g_display_w, g_display_h, 0xFF000000u);
	xsdk_present_end();
	g_ns_present += now_ns() - p0;
	g_cur = 0;
	state_reset();
	pool_trim_step();
	++g_frame;
	movie_let_go();
	{
		static uint64_t last;
		uint64_t now = now_ns();
		if (!last)
			last = now;
		if (now - last > 5000000000ull) {
			double frames = 1.0;
			static uint32_t last_frame;
			frames = g_frame - last_frame ? (double)(g_frame - last_frame) : 1.0;
			last_frame = g_frame;
			xsdk_log_write("gow: GPU: per frame: draw %.1f ms (ring wait %.1f), uploads %.1f ms (%.1f), present %.1f ms, "
				"%.0f triangles; %.1f scenes, %.1f meshes (%.1f uniform loads), %.1f 2d draws, %u lost, %u presents waited; eDRAM colour let go %u, all %u",
				g_ns_draw / 1e6 / frames,
				g_ns_ring_wait / 1e6 / frames, g_ns_upload / 1e6 / frames, g_uploads / frames, g_ns_present / 1e6 / frames,
				g_tris / frames, g_nscenes / frames, g_meshes / frames, g_uniform_loads / frames, g_draws2d / frames, (unsigned)g_lost,
				(unsigned)g_waited, (unsigned)g_edram_forgets, (unsigned)g_edram_resets);
			g_edram_forgets = g_edram_resets = 0;
			g_lost = g_waited = g_nscenes = g_meshes = g_draws2d = g_uniform_loads = 0;
			g_ns_draw = g_ns_ring_wait = g_ns_upload = g_ns_present = g_uploads = g_tris = 0;
			{
				/* vsync: frames shown, vblanks a frame wasn't ready (or a late flip was put off to the next one, so
				 * as not to tear), flips that still came while the screen was being scanned (a tear) */
				static XsdkPresentStats was;
				XsdkPresentStats ps;
				xsdk_present_stats(&ps);
				xsdk_log_write("gow: vsync: %u flips over %u vblanks, %u repeated or put off, %u late (tearing; the first at "
					"line %u)", (unsigned)(ps.flips - was.flips), (unsigned)(ps.vblanks - was.vblanks),
					(unsigned)(ps.missed - was.missed), (unsigned)(ps.late - was.late), (unsigned)ps.first_late_line);
				was = ps;
			}
			char line[640];
			gxm_soft_stats(line, sizeof line, frames);
			xsdk_log_write("gow: GXM per frame: %s", line);
			last = now;
		}
	}
	pool_collect(false);
	return true;
}

/* sceDisplaySetFrameBuf comes from the game's display thread, at times while another thread's scene is being drawn:
 * presenting then took eDRAM from that scene and left it without a target, and the rest of its draws (the menu's
 * text, drawn last) were lost, a different number of letters each frame. It waits for the scene's end. */
bool gxm_gpu_present(uint32_t base, uint32_t width, uint32_t height)
{
	if (!g_ready)
		return false;
	gxm_gpu_lock();
	bool ok = true;
	if (g_cur) {
		++g_waited;
		g_present_wait.on = true;
		g_present_wait.base = base;
		g_present_wait.width = width;
		g_present_wait.height = height;
	} else {
		g_present_wait.on = false;
		ok = present_locked(base, width, height);
	}
	gxm_gpu_unlock();
	return ok;
}

/* ---- cached buffers ---- */
uint32_t gxm_gpu_frame(void) { return g_frame; }

/* a key's place: the BUF_WAYS slots of four sets in a row. A draw of text is a letter, each with buffers of its own:
 * with a set's four slots taken in a frame, a new buffer pushed out one the frame still used (the draw's own index
 * buffer at times), and letters went missing */
enum { BUF_SPAN = 4 };
static inline uint32_t buf_set(const uint32_t key[4])
{
	return key_hash((const uint32_t[5]){key[0], key[1], key[2], key[3], 0x42554621u}) % BUF_SETS;
}
static inline GxmGpuBuf *buf_slot(uint32_t set, int i)
{
	return &g_buf[(set + (uint32_t)(i / BUF_WAYS)) % BUF_SETS][i % BUF_WAYS];
}

static GxmGpuBuf *buffer_find_locked(const uint32_t key[4])
{
	uint32_t set = buf_set(key);
	for (uint32_t k = 0; k < BUF_SPAN; ++k) {
		GxmGpuBuf *b = g_buf[(set + k) % BUF_SETS];
		for (int w = 0; w < BUF_WAYS; ++w, ++b)
			if (b->key[0] == key[0] && b->key[1] == key[1] && b->key[2] == key[2] && b->key[3] == key[3] && b->live) {
				b->used = g_frame;
				return b;
			}
	}
	return 0;
}

GxmGpuBuf *gxm_gpu_buffer_find(const uint32_t key[4])
{
	gxm_gpu_lock();
	GxmGpuBuf *found = buffer_find_locked(key);
	gxm_gpu_unlock();
	return found;
}

void gxm_gpu_buffer_find2(const uint32_t ka[4], const uint32_t kb[4], GxmGpuBuf **a, GxmGpuBuf **b)
{
	gxm_gpu_lock();
	*a = buffer_find_locked(ka);
	*b = buffer_find_locked(kb);
	gxm_gpu_unlock();
}

static GxmGpuBuf *buffer_alloc_locked(const uint32_t key[4], uint32_t bytes, uint32_t hash, bool frame);
GxmGpuBuf *gxm_gpu_buffer_alloc(const uint32_t key[4], uint32_t bytes, uint32_t hash)
{
	if (!g_ready || !bytes || bytes > (g_pool_bytes >> 2))
		return 0;
	gxm_gpu_lock();
	return buffer_alloc_locked(key, bytes, hash, false);
}

GxmGpuBuf *gxm_gpu_buffer_alloc_frame(const uint32_t key[4], uint32_t bytes, uint32_t hash)
{
	if (!g_ready || !bytes || bytes > (g_pool_bytes >> 2))
		return 0;
	gxm_gpu_lock();
	return buffer_alloc_locked(key, bytes, hash, bytes <= RING_CHUNK / 8u);
}

static GxmGpuBuf *buffer_alloc_locked(const uint32_t key[4], uint32_t bytes, uint32_t hash, bool frame)
{
	GxmGpuBuf *victim = 0, *same = 0;
	const uint32_t set = buf_set(key); /* (once: it was worked out again for each of the 16 slots) */
	for (int i = 0; i < BUF_WAYS * BUF_SPAN; ++i) {
		GxmGpuBuf *b = buf_slot(set, i);
		if (b->live && b->key[0] == key[0] && b->key[1] == key[1] && b->key[2] == key[2] && b->key[3] == key[3]) {
			same = b;
			break;
		}
		/* a free slot first, then the least recently used one not used this frame */
		if (!b->live) {
			if (!victim || victim->live)
				victim = b;
		} else if (b->used != g_frame && (!victim || (victim->live && (victim->used == g_frame || b->used < victim->used)))) {
			victim = b;
		}
	}
	bool dynamic = same && same->dynamic, midframe = same && same->midframe;
	if (same)
		victim = same;
	if (!victim) {
		/* all used this frame: a buffer of its own outside the table can't be had, so the oldest goes */
		victim = buf_slot(set, 0);
		for (int i = 1; i < BUF_WAYS * BUF_SPAN; ++i)
			if (buf_slot(set, i)->used < victim->used)
				victim = buf_slot(set, i);
	}
	buf_drop(victim);
	uint32_t off = 0, rgpu = 0;
	volatile uint32_t *rp = frame ? ring_alloc(bytes, &rgpu) : 0;
	if (!rp && !pool_get(bytes, &off)) {
		static unsigned said;
		if (said++ < 8u)
			xsdk_log_write("gow: GPU: no memory for a %u-byte vertex or index buffer", (unsigned)bytes);
		gxm_gpu_unlock();
		return 0;
	}
	memcpy(victim->key, key, sizeof victim->key);
	victim->ring = rp != 0;
	victim->idx16 = false;
	victim->data = rp ? rp : g_pool + off / 4u;
	victim->gpu = rp ? rgpu : g_pool_gpu + off;
	victim->bytes = bytes;
	victim->hash = hash;
	victim->checked = victim->used = g_frame;
	victim->user = 0;
	victim->stable = 0;
	victim->bones = 0;
	victim->alpha_min = 1.f;
	victim->full = 0;
	victim->bones = victim->bone_at = 0;
	victim->dynamic = dynamic;
	victim->midframe = midframe;
	victim->fresh = 0;
	victim->live = true;
	gxm_gpu_unlock();
	return victim;
}

void gxm_gpu_buffer_written(GxmGpuBuf *b)
{
	gxm_gpu_lock();
	xsdk_gpu_invalidate(b->gpu, b->bytes);
	gxm_gpu_unlock();
}

void gxm_gpu_draw_mesh(const GxmGpuMesh *m)
{
	if (!g_ready || !m->vertices || !m->indices || m->index_count < 3u)
		return;
	gxm_gpu_lock();
	uint64_t t0 = now_ns();
	++g_meshes;
	if (!g_cur) {
		++g_lost;
		gxm_gpu_unlock();
		return;
	}
	{
		extern unsigned gxm_gpu_debug; /* gxm_soft.c's diagnostic switch: 0x100 every state set again each draw */
		if (gxm_gpu_debug & 0x100u)
			state_reset();
	}
	const XsdkTexture *t;
	float us, vs;
	if (!apply_state_of(2, &m->st, &t, &us, &vs)) {
		gxm_gpu_unlock();
		return;
	}
	set_raster(m->cull == 1 ? 1 : m->cull == 2 ? 2 : 0);
	enum { REGS = 83, SMALL = 19 };
	static float c[REGS * 4];
	memcpy(c, m->rows, sizeof m->rows);
	memcpy(c + 16, m->ucol, 16);
	c[20] = m->matrix ? 1.f : 0.f;
	c[21] = m->skinned ? 1.f : 0.f;
	c[22] = m->flat ? 1.f : 0.f;
	c[23] = m->premultiply ? 1.f : 0.f;
	/* the viewport to clip space for this target, half a pixel up and left (Xenos's pixel centres are D3D9's) */
	float aw = (float)g_cur->aw, ah = (float)g_cur->ah;
	c[24] = 2.f * m->vp[0] / aw;
	c[25] = (2.f * m->vp[1] - aw / (float)g_cur->pw) / aw - 1.f;
	c[26] = -2.f * m->vp[2] / ah;
	c[27] = 1.f - (2.f * m->vp[3] - ah / (float)g_cur->ph) / ah;
	float fz = m->vp[4] + m->vp[5];
	/* GXM's window depth may run from -1 (GoW's viewport is GL's): Xenos clips below 0, which cut away the nearer
	 * half of Kratos. Every depth goes through z' = (z + 1) / 2, which keeps their order and equalities. */
	c[28] = 0.5f * m->vp[4];
	c[29] = 0.5f * (m->vp[5] + 1.f);
	c[30] = 0.5f * ((fz > 0.999999f ? 0.999999f : fz < -1.f ? -1.f : fz) + 1.f);
	c[31] = 0.f;
	c[32] = m->uvx[0], c[33] = m->uvx[1], c[34] = m->uvx[2], c[35] = 0.f;
	c[36] = m->uvx[3], c[37] = m->uvx[4], c[38] = m->uvx[5], c[39] = 0.f;
	c[40] = us, c[41] = vs, c[42] = m->lit ? 1.f : 0.f, c[43] = m->vcolor_x2 ? 1.f : 0.f;
	memcpy(c + 44, m->light, sizeof m->light);
	uint32_t nb = m->skinned && m->bones ? (m->bone_count && m->bone_count <= 16u ? m->bone_count : 16u) : 0u;
	if (nb)
		memcpy(c + SMALL * 4, m->bones, nb * 16u * sizeof(float));
	/* every bone register set each skinned draw, those it doesn't use zero: left as the draw before set them, the
	 * shader's indexed reads (bones[int(index)]) could reach them on X360 Mobile */
	uint32_t regs = SMALL;
	if (nb) {
		memset(c + (SMALL + nb * 4u) * 4u, 0, (16u - nb) * 16u * sizeof(float));
		regs = REGS;
	}
	xsdk_gpu_set_vertex_constants(GXM_MESH_VERT_UNIFORM_0_0, c, regs);
	xsdk_gpu_set_vertices(0, m->vertices->gpu, m->vertices->bytes);
	uint32_t n = m->index_count, ia = m->indices->gpu;
	bool i32 = !m->indices->idx16;
	uint32_t isz = i32 ? 4u : 2u;
	switch (m->prim) {
	case 0:
		for (uint32_t off = 0; off + 3u <= n;) {
			uint32_t k = n - off > 65535u / 3u * 3u ? 65535u / 3u * 3u : (n - off) / 3u * 3u;
			xsdk_gpu_draw_indexed(XSDK_PRIMITIVE_TRIANGLE_LIST, ia + off * isz, k, i32);
			off += k;
		}
		break;
	case 3:
		for (uint32_t off = 0; off + 2u < n;) {
			uint32_t k = n - off > 65534u ? 65534u : n - off;
			xsdk_gpu_draw_indexed(XSDK_PRIMITIVE_TRIANGLE_STRIP, ia + off * isz, k, i32);
			if (off + k >= n)
				break;
			off += k - 2u; /* even: the strip's winding goes on as it was */
		}
		break;
	case 4:
		if (n <= 65535u)
			xsdk_gpu_draw_indexed(XSDK_PRIMITIVE_TRIANGLE_FAN, ia, n, i32);
		break;
	default:
		break;
	}
	g_set.valid = true;
	g_bias_factor = g_bias_units = 0;
	g_tris += n / 3u;
	g_ns_draw += now_ns() - t0;
	gxm_gpu_unlock();
}

/* ---- the game's own shaders (gxm_gpu.h): its programs as the Android port translated them, compiled for Xenos ----
 * The pack (tools/build_shader_pack.py): "GXSP", version 1, count, then {u64 hash, u32 offset, u32 size} sorted by
 * hash; each shader: stage (0 vertex, 1 pixel), the container's size and the container, its literal constants
 * {register, 4 floats}, its resources {kind (0 block, 1 sampler), set, binding, register, registers}. Block set 0
 * binding 0 is the default uniform buffer (word n in register + n / 4), binding 1 the viewport (tools/spv2glsl.py);
 * sampler binding n the texture unit n. Shaders are read from the file as programs are first drawn. */
#include <stdio.h>

typedef struct {
	uint64_t hash;
	uint32_t off, size;
} PackEntry;
static FILE *g_pack;
static PackEntry *g_pack_index;
static uint8_t *g_pack_mem; /* the whole pack, read once in the background (gxm_gpu_shader_pack_fill) */
static pthread_mutex_t g_pack_lock = PTHREAD_MUTEX_INITIALIZER; /* opening it */
static uint32_t g_pack_mem_size;
static uint32_t g_pack_count;

enum { NATIVE_SLOTS = 4096, NATIVE_LAYOUTS = 8 };
struct GxmGpuShader {
	uint64_t hash;
	bool used, ok;
	uint32_t stage;
	uint32_t *blob;
	const uint32_t *container;
	uint32_t container_bytes;
	uint32_t nlit;
	float *lit_run;    /* the same as floats, when their registers are one run from lit_first (NULL: native_literals' way) */
	uint32_t lit_first;
	const uint8_t *lit; /* {u32 register, 4 floats} each, in the blob (little-endian) */
	int ureg, uregs, xreg;
	int load_first, load_count; /* the uniform block as whole groups of 4 the GPU loads; load_count 0: set by the CPU */
	int sreg[4];
	XsdkShader ps; /* a pixel shader's */
	struct {
		uint32_t key;
		XsdkShader sh;
		bool ok;
	} lay[NATIVE_LAYOUTS];
	uint32_t nlay;
};
static GxmGpuShader g_native[NATIVE_SLOTS];

static uint32_t le32_at(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static float lef_at(const uint8_t *p)
{
	uint32_t u = le32_at(p);
	float f;
	memcpy(&f, &u, 4);
	return f;
}

static bool pack_open_locked(const char *path)
{
	if (g_pack)
		return true;
	FILE *f = fopen(path, "rb");
	if (!f)
		return false;
	uint8_t h[12];
	if (fread(h, 1, 12, f) != 12 || memcmp(h, "GXSP", 4) || le32_at(h + 4) != 1u) {
		fclose(f);
		return false;
	}
	uint32_t n = le32_at(h + 8);
	PackEntry *ix = n ? malloc(sizeof *ix * n) : 0;
	uint8_t *raw = n ? malloc(16u * n) : 0;
	if (!ix || !raw || fread(raw, 16, n, f) != n) {
		free(ix);
		free(raw);
		fclose(f);
		return false;
	}
	for (uint32_t i = 0; i < n; ++i) {
		ix[i].hash = (uint64_t)le32_at(raw + 16u * i) | (uint64_t)le32_at(raw + 16u * i + 4) << 32;
		ix[i].off = le32_at(raw + 16u * i + 8);
		ix[i].size = le32_at(raw + 16u * i + 12);
	}
	free(raw);
	g_pack = f;
	g_pack_index = ix;
	g_pack_count = n;
	xsdk_log_write("gow: GPU: the game's shaders: %u in %s", (unsigned)n, path);
	return true;
}

bool gxm_gpu_shader_pack_open(const char *path)
{
	pthread_mutex_lock(&g_pack_lock);
	bool ok = pack_open_locked(path);
	pthread_mutex_unlock(&g_pack_lock);
	return ok;
}

void gxm_gpu_shader_pack_fill(const char *path)
{
	if (g_pack_mem)
		return;
	/* the whole pack in memory: a shader first drawn mid-game was read from the USB stick then (a seek and a read on
	 * the Render thread, the GPU's lock held), and the frame stalled for it (the hitches when a new enemy or effect
	 * first showed up). In the background, 128 KB a read: the game's own reads get their turn, and stdio's
	 * small buffer (a trip to the USB stick for each) isn't in the way; read at the first 3D draw it froze the game ~3.8 s as God of War II's menu opened */
	uint64_t t0 = now_ns();
	int f = open(path, O_RDONLY);
	if (f < 0)
		return;
	bool ok = false;
	off_t size = lseek(f, 0, SEEK_END);
	if (size > 0 && size < (64l << 20) && lseek(f, 0, SEEK_SET) == 0) {
		uint8_t *mem = malloc((size_t)size);
		size_t got = 0;
		while (mem && got < (size_t)size) {
			size_t left = (size_t)size - got;
			ssize_t n = read(f, mem + got, left > 131072u ? 131072u : left);
			if (n <= 0)
				break;
			got += (size_t)n;
		}
		ok = mem && got == (size_t)size;
		if (ok) {
			g_pack_mem_size = (uint32_t)size;
			__atomic_store_n(&g_pack_mem, mem, __ATOMIC_RELEASE);
		} else {
			free(mem);
		}
	}
	close(f);
	xsdk_log_write("gow: GPU: the game's shaders %s (%.0f ms, in the background)",
		ok ? "all in memory" : "not in memory: read from the file one by one", (double)(now_ns() - t0) / 1e6);
}

static bool native_load(GxmGpuShader *s)
{
	uint32_t lo = 0, hi = g_pack_count;
	while (lo < hi) {
		uint32_t mid = (lo + hi) / 2u;
		if (g_pack_index[mid].hash < s->hash)
			lo = mid + 1u;
		else
			hi = mid;
	}
	if (lo >= g_pack_count || g_pack_index[lo].hash != s->hash)
		return false;
	uint32_t size = g_pack_index[lo].size;
	uint8_t *b = malloc((size + 3u) & ~3u);
	if (!b)
		return false;
	const uint8_t *mem = __atomic_load_n(&g_pack_mem, __ATOMIC_ACQUIRE);
	if (mem) {
		if (size < 12u || g_pack_index[lo].off > g_pack_mem_size || size > g_pack_mem_size - g_pack_index[lo].off) {
			free(b);
			return false;
		}
		memcpy(b, mem + g_pack_index[lo].off, size);
	} else if (fseek(g_pack, (long)g_pack_index[lo].off, SEEK_SET) != 0 || fread(b, 1, size, g_pack) != size || size < 12u) {
		free(b);
		return false;
	}
	s->blob = (uint32_t *)b;
	s->stage = le32_at(b);
	uint32_t cb = le32_at(b + 4), o = 8u + cb;
	if (o + 8u > size) {
		free(b);
		return false;
	}
	/* the container as words in the host's order (xsdk_shader_load reads it as such): xost writes it big-endian */
	uint32_t *cont = malloc((cb + 3u) & ~3u);
	if (!cont) {
		free(b);
		return false;
	}
	for (uint32_t i = 0; i < cb / 4u; ++i)
		cont[i] = (uint32_t)b[8u + 4u * i] << 24 | (uint32_t)b[9u + 4u * i] << 16 | (uint32_t)b[10u + 4u * i] << 8 |
			b[11u + 4u * i];
	s->container = cont;
	s->container_bytes = cb;
	s->nlit = le32_at(b + o);
	s->lit = b + o + 4u;
	o += 4u + 20u * s->nlit;
	uint32_t nres = o + 4u <= size ? le32_at(b + o) : 0u;
	o += 4u;
	s->ureg = s->xreg = -1;
	s->uregs = 0;
	for (int k = 0; k < 4; ++k)
		s->sreg[k] = -1;
	for (uint32_t i = 0; i < nres && o + 20u <= size; ++i, o += 20u) {
		uint32_t kind = le32_at(b + o), set = le32_at(b + o + 4), binding = le32_at(b + o + 8);
		uint32_t reg = le32_at(b + o + 12), regs = le32_at(b + o + 16);
		if (kind == 0u && set == 0u && binding == 0u) {
			s->ureg = (int)reg;
			s->uregs = (int)regs;
		} else if (kind == 0u && set == 0u && binding == 1u) {
			s->xreg = (int)reg;
		} else if (kind == 1u && binding < 4u) {
			s->sreg[binding] = (int)reg;
		}
	}
	/* every constant within the stage's 256 (a vertex shader whose 128-register uniform block left its literals past
	 * them ended the game on xsdk's assertion): one that isn't keeps the emulated path */
	bool fits = (s->ureg < 0 || s->ureg + s->uregs <= XSDK_FLOAT_CONSTANTS) && (s->xreg < 0 || s->xreg + 2 <= XSDK_FLOAT_CONSTANTS);
	for (uint32_t i = 0; i < s->nlit && fits; ++i)
		fits = le32_at(s->lit + 20u * i) < XSDK_FLOAT_CONSTANTS;
	if (!fits) {
		static unsigned said;
		if (said++ < 8u)
			xsdk_log_write("gow: GPU: the game's shader %016llx needs constants past %u: left to the emulated path",
				(unsigned long long)s->hash, (unsigned)XSDK_FLOAT_CONSTANTS);
		return false;
	}
	/* nearly every shader's literals are one run of registers: made floats once, not at every change of shaders (a byte at
	 * a time, each word through memory into a float register, ~700 times a frame in fights) */
	s->lit_run = 0;
	if (s->nlit && s->nlit <= 64u) {
		s->lit_first = le32_at(s->lit);
		bool run = true;
		for (uint32_t i = 1; i < s->nlit && run; ++i)
			run = le32_at(s->lit + 20u * i) == s->lit_first + i;
		if (run && (s->lit_run = malloc(s->nlit * 16u)) != 0)
			for (uint32_t i = 0; i < s->nlit * 4u; ++i)
				s->lit_run[i] = lef_at(s->lit + 20u * (i / 4u) + 4u + 4u * (i % 4u));
	}
	if (s->stage == 1u && !NT_SUCCESS(xsdk_shader_load(&s->ps, s->container, s->container_bytes)))
		return false;
	/* the uniform block loaded by the GPU, in whole groups of 4 registers from a multiple of 4: only where none of the
	 * groups holds a literal or the viewport constants, which the CPU sets (xsdk's setters write whole groups from
	 * their own copy, which doesn't hold loaded values: either would overwrite the other), and for a pixel shader below
	 * xsdk's own group */
	s->load_first = s->load_count = 0;
	if (s->ureg >= 0 && s->uregs > 0) {
		int first = s->ureg & ~3, end = (s->ureg + s->uregs + 3) & ~3;
		bool ok = end <= (s->stage == 1u ? XSDK_PIXEL_CONSTANTS : XSDK_FLOAT_CONSTANTS);
		if (s->xreg >= 0 && s->xreg + 2 > first && s->xreg < end)
			ok = false;
		for (uint32_t i = 0; i < s->nlit && ok; ++i) {
			int reg = (int)le32_at(s->lit + 20u * i);
			ok = reg < first || reg >= end;
		}
		if (ok) {
			s->load_first = first;
			s->load_count = end - first;
		}
	}
	return true;
}

const GxmGpuShader *gxm_gpu_shader(uint64_t hash)
{
	if (!g_pack || !hash)
		return 0;
	gxm_gpu_lock();
	uint32_t i = (uint32_t)(hash ^ hash >> 29) & (NATIVE_SLOTS - 1u);
	while (g_native[i].used && g_native[i].hash != hash)
		i = (i + 1u) & (NATIVE_SLOTS - 1u);
	GxmGpuShader *s = &g_native[i];
	if (!s->used) {
		s->used = true;
		s->hash = hash;
		uint64_t l0 = now_ns();
		s->ok = native_load(s);
		g_hitch_shader_ns += now_ns() - l0;
		g_hitch_shaders++;
		static unsigned said;
		if (said++ < 40u)
			xsdk_log_write("gow: GPU: the game's shader %016llx: %s", (unsigned long long)hash, s->ok ? "loaded" : "not in the pack");
	}
	gxm_gpu_unlock();
	return s->ok ? s : 0;
}

uint32_t gxm_gpu_shader_uniform_regs(const GxmGpuShader *s) { return s && s->uregs > 0 ? (uint32_t)s->uregs : 0u; }

volatile uint32_t *gxm_gpu_uniform_space(const GxmGpuShader *s, uint32_t regs, uint32_t *gpu_address, uint32_t *skip,
	uint32_t *words, uint32_t *load_regs)
{
	if (!s || !s->load_count || g_uniform_off)
		return 0;
	uint32_t n = (uint32_t)s->load_count;
	if (regs && regs < (uint32_t)s->uregs)
		n = ((uint32_t)(s->ureg - s->load_first) + regs + 3u) & ~3u;
	gxm_gpu_lock();
	volatile uint32_t *p = g_ready ? ring_alloc(n * 16u, gpu_address) : 0;
	gxm_gpu_unlock();
	if (!p)
		return 0;
	*skip = (uint32_t)(s->ureg - s->load_first) * 4u;
	*words = n * 4u;
	*load_regs = n;
	return p;
}
bool gxm_gpu_shader_samples(const GxmGpuShader *s, unsigned unit) { return s && unit < 4u && s->sreg[unit] >= 0; }

/* a vertex shader patched for a layout: one copy for each layout it's drawn with (patching one the GPU may run isn't
 * allowed) */
static XsdkShader *native_vs_make(GxmGpuShader *s, const GxmGpuNative *n, uint32_t key);
static XsdkShader *native_vs(GxmGpuShader *s, const GxmGpuNative *n)
{
	uint32_t key = n->layout_key;
	for (uint32_t i = 0; i < s->nlay; ++i)
		if (s->lay[i].key == key)
			return s->lay[i].ok ? &s->lay[i].sh : 0;
	if (s->nlay >= NATIVE_LAYOUTS)
		return 0;
	uint64_t l0 = now_ns();
	XsdkShader *made = native_vs_make(s, n, key);
	g_hitch_shader_ns += now_ns() - l0;
	g_hitch_shaders++;
	return made;
}

static XsdkShader *native_vs_make(GxmGpuShader *s, const GxmGpuNative *n, uint32_t key)
{
	uint32_t i = s->nlay++;
	s->lay[i].key = key;
	s->lay[i].ok = false;
	if (!NT_SUCCESS(xsdk_shader_load(&s->lay[i].sh, s->container, s->container_bytes)))
		return 0;
	XsdkVertexElement el[16];
	memset(el, 0, sizeof el);
	for (uint32_t k = 0; k < n->nattrs; ++k) {
		el[k].usage = n->attrs[k].usage;
		el[k].usage_index = n->attrs[k].usage_index;
		el[k].format = n->attrs[k].format;
		el[k].stream = n->attrs[k].stream;
		el[k].offset_bytes = n->attrs[k].offset;
	}
	uint32_t strides[XSDK_VERTEX_STREAMS];
	memset(strides, 0, sizeof strides);
	for (uint32_t k = 0; k < n->nstreams; ++k)
		strides[k] = n->strides[k];
	NTSTATUS st = xsdk_shader_set_vertex_layout(&s->lay[i].sh, el, n->nattrs, strides);
	if (!NT_SUCCESS(st)) {
		static unsigned said;
		if (said++ < 12u)
			xsdk_log_write("gow: GPU: shader %016llx refused its vertex layout (%08X)", (unsigned long long)s->hash, (unsigned)st);
		return 0;
	}
	s->lay[i].ok = true;
	return &s->lay[i].sh;
}

/* the shader's literal constants, a call for each run of consecutive registers (a call each cost a packet each) */
static void native_literals(const GxmGpuShader *s, bool pixel)
{
	if (!s->nlit)
		return;
	if (s->lit_run) {
		if (pixel)
			xsdk_gpu_set_pixel_constants(s->lit_first, s->lit_run, s->nlit);
		else
			xsdk_gpu_set_vertex_constants(s->lit_first, s->lit_run, s->nlit);
		return;
	}
	float run[64 * 4];
	uint32_t first = 0, n = 0;
	for (uint32_t i = 0; i <= s->nlit; ++i) {
		const uint8_t *p = i < s->nlit ? s->lit + 20u * i : 0;
		uint32_t reg = p ? le32_at(p) : ~0u;
		if (n && (reg != first + n || n == 64u)) {
			if (first + n > XSDK_FLOAT_CONSTANTS) {
				/* checked when the shader was loaded: memory written over since (ring_alloc once did), and xsdk's
				 * assertion would end the game */
				static unsigned said;
				if (said++ < 20u) {
					const uint8_t *q = s->lit + 20u * (i - n);
					xsdk_log_write("gow: GPU: BAD LITERALS: shader %016llx %s, literals %u, at %u: first %u count %u; read again: first %u",
						(unsigned long long)s->hash, pixel ? "pixel" : "vertex", (unsigned)s->nlit, (unsigned)i, (unsigned)first,
						(unsigned)n, i >= n && i <= s->nlit ? (unsigned)le32_at(q) : 0u);
				}
			} else if (pixel)
				xsdk_gpu_set_pixel_constants(first, run, n);
			else
				xsdk_gpu_set_vertex_constants(first, run, n);
			n = 0;
		}
		if (!p)
			break;
		if (!n)
			first = reg;
		for (int k = 0; k < 4; ++k)
			run[n * 4u + (uint32_t)k] = lef_at(p + 4 + 4 * k);
		n++;
	}
}

/* diagnostics: why a model draw went back to the emulated path (that path transforms with 16 bones at most: a model
 * with more, the user's "deformed Pegasus" in GoW II, would come out wrong there) */
static void native_refused(const char *why, const GxmGpuNative *n)
{
	static struct { uint32_t vs; const char *why; } seen[48];
	static unsigned nseen;
	uint32_t vs = (uint32_t)(uintptr_t)n->vs;
	for (unsigned k = 0; k < nseen; ++k)
		if (seen[k].vs == vs && seen[k].why == why)
			return;
	if (nseen >= 48u)
		return;
	seen[nseen].vs = vs;
	seen[nseen].why = why;
	++nseen;
	xsdk_log_write("gow: GPU: a model draw left to the emulated path: %s (shader %08X, %u indices)", why, (unsigned)vs,
		(unsigned)n->index_count);
}

bool gxm_gpu_reads_target(const GxmGpuShader *ps, uint32_t textures[][4])
{
	bool found = false;
	for (unsigned u = 0; u < 4u && !found; ++u) {
		/* (no surface is under 128 pixels wide or high: the lock and the search spared for the models' small textures) */
		if (ps->sreg[u] < 0 || !textures[u][0] || (textures[u][2] & 0xFFFFu) < 128u || textures[u][2] >> 16 < 128u)
			continue;
		gxm_gpu_lock();
		Rt *rt = rt_of(textures[u][0]);
		found = rt && !rt_view(rt, textures[u][2] & 0xFFFFu, textures[u][2] >> 16);
		gxm_gpu_unlock();
	}
	return found;
}

bool gxm_gpu_draw_native(const GxmGpuNative *n)
{
	if (!g_ready || !n->vs || !n->ps || !n->indices || n->index_count < 3u || n->vs->stage != 0u || n->ps->stage != 1u)
		return false;
	gxm_gpu_lock();
	uint64_t t0 = now_ns();
	if (!g_cur) {
		gxm_gpu_unlock();
		return false;
	}
	/* textures: a render target's is left to the emulated path (it scales its coordinates: the target's texture is
	 * larger than the surface) */
	const XsdkTexture *tx[4] = {0, 0, 0, 0};
	for (unsigned u = 0; u < 4u; ++u) {
		if (n->ps->sreg[u] < 0)
			continue;
		Rt *rt = n->tex[u][0] ? rt_of(n->tex[u][0]) : 0;
		if (rt) {
			tx[u] = rt_view(rt, n->tex[u][2] & 0xFFFFu, n->tex[u][2] >> 16);
			if (!tx[u]) {
				gxm_gpu_unlock();
				native_refused("a render target as texture", n);
				return false;
			}
			/* (21 December, the console's videos: the cherub's stream and the water spouts of God of War II a whitish
			 * cloud each, read through the game's own program) left out for now, as they'd be with no distortion;
			 * what each is, for the next look. Those read the very surface being drawn to (the console's log); the
			 * passes that read another (God of War II's afterimage on Pegasus: the picture and the frame before) are
			 * drawn */
			if (rt != g_cur)
				continue;
			static struct { uint64_t ps; } seen_rt[8];
			static unsigned nseen_rt;
			bool known = false;
			for (unsigned k = 0; k < nseen_rt; ++k)
				known |= seen_rt[k].ps == n->ps->hash;
			if (!known && nseen_rt < 8u) {
				seen_rt[nseen_rt++].ps = n->ps->hash;
				xsdk_log_write("gow: GPU: screen-reading draw left out: fragment %016llX vertex %016llX, texture %u (%ux%u) of "
					"surface %08X%s, blend %d info %08X, %u indices",
					(unsigned long long)n->ps->hash, (unsigned long long)n->vs->hash, u, (unsigned)(n->tex[u][2] & 0xFFFFu),
					(unsigned)(n->tex[u][2] >> 16), (unsigned)rt->addr, rt == g_cur ? " (the one drawn to)" : "",
					(int)n->st.blend, (unsigned)n->st.blend_info, (unsigned)n->index_count);
			}
			gxm_gpu_unlock();
			return true;
		}
		g_tex_solid = u == 0u && n->solid;
		tx[u] = n->tex[u][0] ? texture_of(n->tex[u], n->palette[u]) : &g_white;
		if (tx[u] == &g_tex_later) {
			gxm_gpu_unlock(); /* still being made: left out this frame (drawn: not to be drawn the slow way) */
			return true;
		}
	}
	XsdkShader *vs = native_vs((GxmGpuShader *)n->vs, n);
	if (!vs) {
		gxm_gpu_unlock();
		native_refused("no vertex shader made", n);
		return false;
	}
	++g_meshes;
	++g_draw_seq;
	g_bias_factor = n->st.bias_factor;
	g_bias_units = n->st.bias_units;
	uint32_t mask = n->st.depth_only ? 0u : n->st.blend ? xmask(n->st.blend_info & 0xFu) : XSDK_WRITE_ALL;
	set_blend(n->st.blend, n->st.blend_info, mask);
	set_depth_stencil(&n->st);
	set_scissor(n->st.clip_x0, n->st.clip_y0, n->st.clip_x1, n->st.clip_y1);
	set_raster(n->cull == 1 ? 1 : n->cull == 2 ? 2 : 0);
	const XsdkShader *ps = &((GxmGpuShader *)n->ps)->ps;
	if (g_native_vs_set != vs || g_native_ps_set != ps) {
		xsdk_gpu_set_shaders(vs, ps);
		/* (a stage's constants stay while its shader does) */
		if (g_native_vs_set != vs) {
			native_literals(n->vs, false);
			g_native_view.vs = 0;
		}
		if (g_native_ps_set != ps)
			native_literals(n->ps, true);
		g_native_vs_set = vs;
		g_native_ps_set = ps;
	}
	if (n->vu_gpu) {
		xsdk_gpu_load_vertex_constants((uint32_t)n->vs->load_first, n->vu_gpu, n->vu_regs);
		++g_uniform_loads;
	} else if (n->vs->ureg >= 0 && n->vs->uregs > 0 && n->vu)
		xsdk_gpu_set_vertex_constants((uint32_t)n->vs->ureg, n->vu, (uint32_t)n->vs->uregs);
	if (n->fu_gpu) {
		xsdk_gpu_load_pixel_constants((uint32_t)n->ps->load_first, n->fu_gpu, n->fu_regs);
		++g_uniform_loads;
	} else if (n->ps->ureg >= 0 && n->ps->uregs > 0 && n->fu)
		xsdk_gpu_set_pixel_constants((uint32_t)n->ps->ureg, n->fu, (uint32_t)n->ps->uregs);
	if (n->vs->xreg >= 0 && (g_native_view.vs != vs || g_native_view.seq != g_state_seq || g_native_view.rt != g_cur ||
			memcmp(g_native_view.vp, n->vp, sizeof g_native_view.vp))) {
		g_native_view.vs = vs;
		g_native_view.seq = g_state_seq;
		g_native_view.rt = g_cur;
		memcpy(g_native_view.vp, n->vp, sizeof g_native_view.vp);
		/* the viewport to clip space for this target, as gxm_gpu_draw_mesh's */
		float aw = (float)g_cur->aw, ah = (float)g_cur->ah, c[8];
		c[0] = 2.f * n->vp[0] / aw;
		c[1] = (2.f * n->vp[1] - aw / (float)g_cur->pw) / aw - 1.f;
		c[2] = -2.f * n->vp[2] / ah;
		c[3] = 1.f - (2.f * n->vp[3] - ah / (float)g_cur->ph) / ah;
		c[4] = 0.5f * n->vp[4];
		c[5] = 0.5f * (n->vp[5] + 1.f);
		c[6] = c[7] = 0.f;
		xsdk_gpu_set_vertex_constants((uint32_t)n->vs->xreg, c, 2);
	}
	for (unsigned u = 0; u < 4u; ++u)
		if (n->ps->sreg[u] >= 0)
			xsdk_gpu_set_texture((uint32_t)n->ps->sreg[u], tx[u],
				&g_sampler[g_font_addr && tx[u]->address == g_font_addr ? 3 : n->clamp[u] ? 1 : 0]);
	for (uint32_t k = 0; k < n->nstreams; ++k)
		xsdk_gpu_set_vertices(k, n->streams[k]->gpu, n->streams[k]->bytes);
	uint32_t cnt = n->index_count, ia = n->indices->gpu;
	bool i32 = !n->indices->idx16;
	uint32_t isz = i32 ? 4u : 2u;
	switch (n->prim) {
	case 0:
		for (uint32_t off = 0; off + 3u <= cnt;) {
			uint32_t k = cnt - off > 65535u / 3u * 3u ? 65535u / 3u * 3u : (cnt - off) / 3u * 3u;
			xsdk_gpu_draw_indexed(XSDK_PRIMITIVE_TRIANGLE_LIST, ia + off * isz, k, i32);
			off += k;
		}
		break;
	case 3:
		for (uint32_t off = 0; off + 2u < cnt;) {
			uint32_t k = cnt - off > 65534u ? 65534u : cnt - off;
			xsdk_gpu_draw_indexed(XSDK_PRIMITIVE_TRIANGLE_STRIP, ia + off * isz, k, i32);
			if (off + k >= cnt)
				break;
			off += k - 2u;
		}
		break;
	case 4:
		if (cnt <= 65535u)
			xsdk_gpu_draw_indexed(XSDK_PRIMITIVE_TRIANGLE_FAN, ia, cnt, i32);
		break;
	default:
		break;
	}
	/* the emulated path's shaders, texture and constants are set again by its next draw (blend, depth, scissor and
	 * raster stay as recorded: set through the same calls) */
	g_set.prog = -1;
	g_set.tex = 0;
	g_set.alpha_ref = -12345.f;
	g_bias_factor = g_bias_units = 0;
	g_tris += cnt / 3u;
	g_ns_draw += now_ns() - t0;
	gxm_gpu_unlock();
	return true;
}
