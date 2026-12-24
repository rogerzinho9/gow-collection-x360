/* Vita HLE: GXM, the Vita's GPU API, over a software rasterizer (runtime/vita/gxm_soft.c).
 *
 * The objects are the game's: programs are its own .gxp blobs (their parameter tables are read in place), uniform
 * buffers and vertex streams are guest memory, textures and surfaces are the game's structures, which this file fills
 * with its own layout (only this file reads them back). Each sceGxmDraw is rasterized at once into the scene's
 * colour surface; sceGxmDisplayQueueAddEntry calls the game's display callback, which hands the finished surface to
 * sceDisplaySetFrameBuf.
 *
 * Shaders are not interpreted: a program is recognised by its parameters (a position transformed by a 4x4 matrix,
 * an optional vertex colour and texture coordinate; a fragment program that samples a texture or not, with an optional
 * alpha test). That covers the collection menu's 2D programs; the games' 3D ones need the real shader translation. */
#include "vita_runtime.h"
#ifdef GOW_GPU
#include "../../graphics/xenos/gxm_gpu.h"
#endif
#include "gxm_soft.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <time.h>

#include "../../memory/guest_memory.h"
#include "xsdk/log.h"
#if defined(__PPC__) || defined(__powerpc__)
#include "xsdk/thread.h"
#endif

#define GXM_OK 0u
#define GXM_ERROR_INVALID_POINTER 0x805B0005u

static uint64_t g_frames_shown; /* GXM frames drawn (the watchdog in source/main.c reads it) */
unsigned gow_hle_gxm_frames(void) { return (unsigned)__atomic_load_n(&g_frames_shown, __ATOMIC_RELAXED); }

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

/* a uniform reservation's bytes: GoW's skinned programs use up to 316 words (16 bones of 16, from word 60). At 0x400
 * bytes their last bones lay over the next reservation, the fragment program's or the next draw's */
#define UNIFORM_SLICE 0x800u

/* ---- the context's state ---- */
static uint32_t g_display_callback, g_display_data_size;
static GxmSoftState g_state;
static uint32_t g_uniform_ring, g_uniform_ring_size, g_uniform_next;
static uint64_t g_draws, g_scenes, g_draw_ns;

/* frame skipping: the games time their animations in frames, so a slow frame slows the game. When the game's vblank
 * clock (hle_sys.c) runs more than a vblank behind real time, a scene into a frame buffer is not drawn (the game still runs it); its frame is then not
 * shown (hle_sys.c keeps the last one up). At most GXM_MAX_SKIP in a row, so the screen keeps moving. Scenes into
 * other surfaces (render to texture) are always drawn. */
enum { GXM_MAX_SKIP = 4 };
static bool g_skip_scene;
static unsigned g_skipped_in_row;
static uint64_t g_skipped_total;
static uint32_t g_skipped_surface[8];

bool gow_hle_gxm_surface_skipped(uint32_t base)
{
	for (int i = 0; i < 8; ++i)
		if (g_skipped_surface[i] == base)
			return base != 0;
	return false;
}

static void mark_skipped(uint32_t base, bool skipped)
{
	int free_slot = -1;
	for (int i = 0; i < 8; ++i) {
		if (g_skipped_surface[i] == base) {
			if (!skipped)
				g_skipped_surface[i] = 0;
			return;
		}
		if (!g_skipped_surface[i] && free_slot < 0)
			free_slot = i;
	}
	if (skipped && free_slot >= 0)
		g_skipped_surface[free_slot] = base;
}

static uint32_t zalloc(uint32_t size)
{
	uint32_t a = gow_guest_alloc(size, 16);
	if (!a)
		gow_vita_stop("GXM: guest heap full");
	return a;
}

/* ---- programs (.gxp): header +0x24 parameter count, +0x28 offset (from the field) to 16-byte parameters ---- */
static bool gxp_ok(uint32_t gxp)
{
	return gxp && RD32(gxp) == 0x00505847u; /* "GXP\0" */
}

static uint32_t gxp_param_count(uint32_t gxp)
{
	return gxp_ok(gxp) ? RD32(gxp + 0x24) : 0;
}

static uint32_t gxp_param(uint32_t gxp, uint32_t i)
{
	return gxp + 0x28 + RD32(gxp + 0x28) + 16u * i;
}

static void gxp_param_name(uint32_t param, char *out, size_t size)
{
	uint32_t a = param + RD32(param);
	size_t n = 0;
	for (; n + 1 < size; ++n) {
		uint8_t ch = RD8(a + (uint32_t)n);
		if (!ch)
			break;
		out[n] = (char)ch;
	}
	out[n] = 0;
}

static uint32_t gxp_param_category(uint32_t param)
{
	return RD16(param + 4) & 15u;
}

static uint32_t gxp_param_resource(uint32_t param)
{
	return RD32(param + 12);
}

static uint32_t gxp_param_array(uint32_t param)
{
	return RD32(param + 8);
}

/* sceGxmProgramFindParameterByName(program, name) */
static void h_find_param(Cpu *c)
{
	char want[64], got[64];
	uint32_t n = 0;
	for (; n + 1 < sizeof want; ++n) {
		uint8_t ch = RD8(A1 + n);
		if (!ch)
			break;
		want[n] = (char)ch;
	}
	want[n] = 0;
	uint32_t count = gxp_param_count(A0);
	for (uint32_t i = 0; i < count; ++i) {
		uint32_t p = gxp_param(A0, i);
		gxp_param_name(p, got, sizeof got);
		if (!strcmp(got, want)) {
			RET(p);
			return;
		}
	}
	RET(0);
}

static void h_param_resource(Cpu *c) { RET(A0 ? gxp_param_resource(A0) : 0); }
static void h_param_category(Cpu *c) { RET(A0 ? gxp_param_category(A0) : 0); }
static void h_param_count(Cpu *c) { RET(gxp_param_count(A0)); }
static void h_get_param(Cpu *c) { RET(A1 < gxp_param_count(A0) ? gxp_param(A0, A1) : 0); }
static void h_param_array(Cpu *c) { RET(A0 ? gxp_param_array(A0) : 0); }
static void h_param_components(Cpu *c) { RET(A0 ? (RD16(A0 + 4) >> 8) & 15u : 0); }
static void h_program_size(Cpu *c) { RET(gxp_ok(A0) ? RD32(A0 + 8) : 0); }
static void h_program_is_fragment(Cpu *c) { RET(gxp_ok(A0) ? (RD8(A0 + 0x10) & 1u) : 0); }

/* ---- shader patcher: a registered program's id is the program itself ---- */
static void h_patcher_create(Cpu *c)
{
	if (!A1) {
		RET(GXM_ERROR_INVALID_POINTER);
		return;
	}
	WR32(A1, zalloc(0x40));
	RET(GXM_OK);
}

/* sceGxmShaderPatcherRegisterProgram(patcher, program, id*) */
static void h_register_program(Cpu *c)
{
	if (A2)
		WR32(A2, A1);
	RET(GXM_OK);
}

static void h_program_from_id(Cpu *c) { RET(A0); }

/* a vertex program object: +0 gxp, +4 attribute count, +8 stream count, then attributes (8 bytes) and streams (4) */
#define VP_ATTRS 16u
#define VP_STREAMS 4u

/* The patcher hands back the same object for the same request (GoW asks for its programs again and again, and the
 * guest heap is a bump allocator that never frees): objects are kept by content. */
#define PROG_WORDS (4u + VP_ATTRS * 2u + VP_STREAMS)
#define PROG_CACHE 4096u
static struct {
	uint32_t words[PROG_WORDS];
	uint32_t n, obj;
} g_progs[PROG_CACHE];
static pthread_mutex_t g_prog_lock = PTHREAD_MUTEX_INITIALIZER;

/* the guest object holding these words (n of them), made once */
static uint32_t program_object(const uint32_t *w, uint32_t n, uint32_t size)
{
	uint32_t h = 2166136261u;
	for (uint32_t i = 0; i < n; ++i)
		h = (h ^ w[i]) * 16777619u;
	/* (nearly always there already, and never changed once it is: found without the lock) */
	for (uint32_t k = 0, known; k < PROG_CACHE; ++k) {
		uint32_t i = (h + k) % PROG_CACHE;
		if (!(known = __atomic_load_n(&g_progs[i].obj, __ATOMIC_ACQUIRE)))
			break;
		if (g_progs[i].n == n && !memcmp(g_progs[i].words, w, n * 4u))
			return known;
	}
	pthread_mutex_lock(&g_prog_lock);
	uint32_t obj = 0;
	for (uint32_t k = 0; k < PROG_CACHE; ++k) {
		uint32_t i = (h + k) % PROG_CACHE;
		if (!g_progs[i].obj) {
			obj = zalloc(size);
			if (obj) {
				for (uint32_t j = 0; j < n; ++j)
					WR32(obj + j * 4u, w[j]);
				memcpy(g_progs[i].words, w, n * 4u);
				g_progs[i].n = n;
				__atomic_store_n(&g_progs[i].obj, obj, __ATOMIC_RELEASE);
			}
			break;
		}
		if (g_progs[i].n == n && !memcmp(g_progs[i].words, w, n * 4u)) {
			obj = g_progs[i].obj;
			break;
		}
	}
	if (!obj) { /* table full: a fresh one */
		obj = zalloc(size);
		for (uint32_t j = 0; obj && j < n; ++j)
			WR32(obj + j * 4u, w[j]);
	}
	pthread_mutex_unlock(&g_prog_lock);
	return obj;
}

/* sceGxmShaderPatcherCreateVertexProgram(patcher, id, attributes*, count, streams*, count, out*) */
static void h_create_vertex_program(Cpu *c)
{
	uint32_t attrs = A2, nattr = A3, streams = SARG(0), nstream = SARG(1), out = SARG(2);
	if (!out) {
		RET(GXM_ERROR_INVALID_POINTER);
		return;
	}
	if (nattr > VP_ATTRS)
		nattr = VP_ATTRS;
	if (nstream > VP_STREAMS)
		nstream = VP_STREAMS;
	uint32_t w[PROG_WORDS] = {A1, nattr, nstream, 0};
	for (uint32_t i = 0; i < nattr * 2u; ++i)
		w[4 + i] = RD32(attrs + i * 4u);
	for (uint32_t i = 0; i < nstream; ++i)
		w[4 + VP_ATTRS * 2u + i] = RD32(streams + i * 4u);
	WR32(out, program_object(w, PROG_WORDS, PROG_WORDS * 4u));
	RET(GXM_OK);
}

/* a fragment program object: +0 gxp, +4 blend info (4 bytes, 0: none), +8 has blend */
/* sceGxmShaderPatcherCreateFragmentProgram(patcher, id, output format, multisample, blend*, vertex gxp, out*) */
static void h_create_fragment_program(Cpu *c)
{
	uint32_t blend = SARG(0), out = SARG(2);
	if (!out) {
		RET(GXM_ERROR_INVALID_POINTER);
		return;
	}
	uint32_t w[4] = {A1, blend ? RD32(blend) : 0, blend ? 1u : 0u, 0xF0F0F0F0u /* tells it from a vertex one */};
	WR32(out, program_object(w, 4, 16));
	RET(GXM_OK);
}

static void h_vertex_program_gxp(Cpu *c) { RET(A0 ? RD32(A0) : 0); }

/* ---- textures: the 16-byte SceGxmTexture holds data, format, width|height<<16, stride|flags<<16 here ---- */
enum { TEX_TILED = 1u << 0, TEX_LINEAR_FILTER = 1u << 1, TEX_CLAMP = 1u << 2, TEX_SWIZZLED = 1u << 3 };

static void tex_init(uint32_t tex, uint32_t data, uint32_t format, uint32_t w, uint32_t h, uint32_t stride,
	uint32_t flags)
{
	if (!tex)
		return;
	WR32(tex, data);
	WR32(tex + 4, format);
	WR32(tex + 8, (w & 0xFFFFu) | (h << 16));
	WR32(tex + 12, (stride & 0xFFFFu) | (flags << 16));
}

/* sceGxmTextureInitLinear(tex, data, format, width, height, mips) */
static void h_tex_init_linear(Cpu *c)
{
	tex_init(A0, A1, A2, A3, SARG(0), 0, TEX_LINEAR_FILTER);
	RET(GXM_OK);
}

static void h_tex_init_tiled(Cpu *c)
{
	tex_init(A0, A1, A2, A3, SARG(0), 0, TEX_TILED | TEX_LINEAR_FILTER);
	RET(GXM_OK);
}

static void h_tex_init_swizzled(Cpu *c)
{
	tex_init(A0, A1, A2, A3, SARG(0), 0, TEX_SWIZZLED | TEX_LINEAR_FILTER);
	RET(GXM_OK);
}

/* sceGxmTextureInitLinearStrided(tex, data, format, width, height, byte stride) */
static void h_tex_init_strided(Cpu *c)
{
	tex_init(A0, A1, A2, A3, SARG(0), SARG(1), TEX_LINEAR_FILTER);
	RET(GXM_OK);
}

static void tex_flag(uint32_t tex, uint32_t flag, bool on)
{
	if (!tex)
		return;
	uint32_t w = RD32(tex + 12);
	uint32_t f = w >> 16;
	f = on ? (f | flag) : (f & ~flag);
	WR32(tex + 12, (w & 0xFFFFu) | (f << 16));
}

/* filters: 0 point, 1 linear; address modes: 0 repeat, 1 mirror, 2 clamp... */
static void h_tex_mag(Cpu *c) { tex_flag(A0, TEX_LINEAR_FILTER, A1 != 0); RET(GXM_OK); }
static void h_tex_u(Cpu *c) { tex_flag(A0, TEX_CLAMP, A1 >= 2); RET(GXM_OK); }
static void h_tex_data(Cpu *c) { if (A0) WR32(A0, A1); RET(GXM_OK); }
static void h_tex_get_data(Cpu *c) { RET(A0 ? RD32(A0) : 0); }
static void h_tex_width(Cpu *c) { RET(A0 ? RD32(A0 + 8) & 0xFFFFu : 0); }
static void h_tex_height(Cpu *c) { RET(A0 ? RD32(A0 + 8) >> 16 : 0); }
static void h_tex_format(Cpu *c) { RET(A0 ? RD32(A0 + 4) : 0); }
static void h_tex_palette(Cpu *c)
{
	/* the palette address goes in a side table keyed by the texture */
	gxm_soft_set_palette(A0, A1);
	RET(GXM_OK);
}

/* ---- surfaces ---- */
/* sceGxmColorSurfaceInit(surface, format, type, scale, output size, width, height, stride px, data): own layout:
 * +0 data, +4 format, +8 width|height<<16, +12 stride in pixels */
static void h_color_surface_init(Cpu *c)
{
	uint32_t s = A0;
	if (!s) {
		RET(GXM_ERROR_INVALID_POINTER);
		return;
	}
	for (uint32_t i = 0; i < 32; i += 4)
		WR32(s + i, 0);
	WR32(s, SARG(4));
	WR32(s + 4, A1);
	WR32(s + 8, (SARG(1) & 0xFFFFu) | (SARG(2) << 16));
	WR32(s + 12, SARG(3));
	RET(GXM_OK);
}

static void h_color_surface_data(Cpu *c) { RET(A0 ? RD32(A0) : 0); }
static void h_color_surface_set_data(Cpu *c) { if (A0) WR32(A0, A1); RET(GXM_OK); }

/* ---- memory, contexts, sync: nothing to do but hand out objects ---- */
/* sceGxmInitialize(SceGxmInitializeParams {flags, max pending, display callback, callback data size, ...}) */
static void h_initialize(Cpu *c)
{
	if (A0) {
		g_display_callback = RD32(A0 + 8);
		g_display_data_size = RD32(A0 + 12);
	}
	g_uniform_ring_size = 4u << 20;
	g_uniform_ring = zalloc(g_uniform_ring_size);
	gxm_soft_init(&g_state);
	xsdk_log_write("vita: GXM initialised (software rasterizer): display callback 0x%08X, %u bytes of data",
		(unsigned)g_display_callback, (unsigned)g_display_data_size);
	RET(GXM_OK);
}

static void h_out_object(Cpu *c, uint32_t out, uint32_t size)
{
	if (!out) {
		RET(GXM_ERROR_INVALID_POINTER);
		return;
	}
	WR32(out, zalloc(size));
	RET(GXM_OK);
}

static void h_create_context(Cpu *c) { h_out_object(c, A1, 0x100); }
static void h_create_render_target(Cpu *c) { h_out_object(c, A1, 0x40); }
static void h_sync_create(Cpu *c) { h_out_object(c, A0, 0x10); }
static void h_rt_mem_size(Cpu *c)
{
	if (A1)
		WR32(A1, 0x1000);
	RET(GXM_OK);
}
static void h_ok(Cpu *c) { RET(GXM_OK); }

#ifdef GOW_GPU
/* ---- the draw thread ----
 * As the Vita's GPU did, the draws of a frame are worked through beside the game: Render queues each scene and draw
 * with the state it was made with, and a thread on the console's third core takes them through gxm_soft.c to Xenos. On
 * Render itself that was ~22 of its ~48 ms a frame in fights, with the game's main thread (~45-50 ms) waiting for it.
 * What a queued draw reads later:
 *  - the context's state: copied. The uniform buffers too, as far as the programs' parameters reach: GoW rewrites some
 *    of its own between draws (left to be read at the scene's end, the menu's Kratos lost his face).
 *  - vertices, indices and textures: read from the game's memory, which a GXM game leaves alone until the GPU has
 *    drawn the scene (its notification, written by this thread in turn).
 * Every frame ends with the queue empty (sceGxmDisplayQueueAddEntry), before it's shown. Only one thread runs
 * gxm_soft.c at a time: a scene drawn the old way waits for the queue first.
 * On the console, on 5, the draw path took about twice as long (21.6 -> 46.6 ms a frame in God of War II's 600-800 mesh
 * scenes, 19.8 -> 16.2 fps): that core's other thread is the particles'. 3 (Render's own core) and 1 (the main thread's)
 * share theirs too, so which gains depends on the scene. Both games start on 3: God of War's console log of 2026-12-14
 * found it quicker (36 ms a frame, 42 on Render), and God of War II's of 2026-12-17, the first timed by the frame's
 * work, in 9 of 11 trials against 1 (3 to 16% less; one scene was 30% slower on it). dq_tune tries the others where the game runs under 30 fps and keeps what is
 * quicker. draw_thread.txt beside the XEX fixes it: 1, 3 or 5 in it is the hardware thread to use, 0
 * leaves the draws on Render. */
typedef struct {
	enum { DQ_BEGIN, DQ_DRAW, DQ_END } kind;
	uint32_t a[4];     /* begin: depth key, load; draw: primitive, index type, indices, count; end: 2 x address, value */
	float background;
	uint32_t snap_end; /* the uniform copies up to here are done with after this */
	GxmSoftState s;
} DrawCmd;
enum { DQ_SIZE = 1024, DQ_SNAP_BYTES = 4 << 20 };
static DrawCmd *g_dq;
static int g_dq_on = -1;                       /* -1 not started, 0 off, 1 on */
static bool g_dq_started, g_dq_auto;           /* the thread is there; dq_tune decides */
static const unsigned g_dq_places[3] = {0u, 3u, 1u}; /* 0 Render itself */
static unsigned g_dq_at;                       /* where the draws are now, of those */
static unsigned g_dq_hw;                       /* the console's hardware thread for it */
static bool g_scene_queued;
static uint32_t g_dq_head, g_dq_tail;          /* commands queued and done (running counts) */
static uint32_t g_snap, g_snap_head, g_snap_tail; /* uniform copies: guest memory, running byte counts */
static pthread_mutex_t g_dq_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_dq_work = PTHREAD_COND_INITIALIZER, g_dq_done = PTHREAD_COND_INITIALIZER;
static uint32_t g_dq_sleeping, g_dq_waiting, g_dq_wait_for;
static uint64_t g_dq_wait_ns;

static uint64_t dq_now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static inline void dq_relax(void)
{
#if defined(__PPC__) || defined(__powerpc__)
	__asm__ volatile("or 31,31,31"); /* db16cyc: the core's other thread gets these cycles */
#endif
}

static void dq_run(const DrawCmd *q)
{
	GxmSoftState *s = (GxmSoftState *)&q->s;
	switch (q->kind) {
	case DQ_BEGIN:
		gxm_gpu_begin_scene(s->target, s->target_width, s->target_height, q->a[0], q->a[1] != 0, q->background);
		break;
	case DQ_DRAW:
		gxm_soft_draw(s, q->a[0], q->a[1], q->a[2], q->a[3]);
		break;
	case DQ_END:
		gxm_soft_end_scene(s);
		gxm_soft_forget_range(s->target, s->target + s->target_stride * s->target_height * 4u);
		gxm_gpu_end_scene();
		if (q->a[0])
			WR32(q->a[0], q->a[1]);
		if (q->a[2])
			WR32(q->a[2], q->a[3]);
		break;
	}
}

static void *dq_main(void *arg)
{
	(void)arg;
#if defined(__PPC__) || defined(__powerpc__)
	unsigned hw = __atomic_load_n(&g_dq_hw, __ATOMIC_ACQUIRE);
	xsdk_thread_move(hw);
	/* under the sound (5) and the files (3), which must not wait */
	xsdk_thread_set_priority(XSDK_CURRENT_THREAD, -2, 0);
#endif
	uint32_t tail = 0;
	for (;;) {
		unsigned spins = 0;
		while (__atomic_load_n(&g_dq_head, __ATOMIC_ACQUIRE) == tail) {
			if (++spins < 4000u) {
				dq_relax();
				continue;
			}
			pthread_mutex_lock(&g_dq_lock);
			__atomic_store_n(&g_dq_sleeping, 1u, __ATOMIC_SEQ_CST);
			while (__atomic_load_n(&g_dq_head, __ATOMIC_SEQ_CST) == tail)
				pthread_cond_wait(&g_dq_work, &g_dq_lock);
			__atomic_store_n(&g_dq_sleeping, 0u, __ATOMIC_SEQ_CST);
			pthread_mutex_unlock(&g_dq_lock);
		}
#if defined(__PPC__) || defined(__powerpc__)
		unsigned want = __atomic_load_n(&g_dq_hw, __ATOMIC_ACQUIRE);
		if (want != hw) {
			hw = want;
			xsdk_thread_move(hw);
		}
#endif
		const DrawCmd *q = &g_dq[tail % DQ_SIZE];
		uint64_t t0 = dq_now_ns();
		dq_run(q);
		g_draw_ns += dq_now_ns() - t0;
		__atomic_store_n(&g_snap_tail, q->snap_end, __ATOMIC_RELEASE);
		__atomic_store_n(&g_dq_tail, ++tail, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&g_dq_waiting, __ATOMIC_SEQ_CST)) {
			pthread_mutex_lock(&g_dq_lock);
			if (g_dq_waiting && (int32_t)(tail - g_dq_wait_for) >= 0) {
				g_dq_waiting = 0;
				pthread_cond_broadcast(&g_dq_done);
			}
			pthread_mutex_unlock(&g_dq_lock);
		}
	}
	return 0;
}

/* until the draw thread has done the commands before count */
static void dq_wait(uint32_t count)
{
	for (unsigned spins = 0; spins < 500u; ++spins) {
		if ((int32_t)(__atomic_load_n(&g_dq_tail, __ATOMIC_ACQUIRE) - count) >= 0)
			return;
		dq_relax();
	}
	uint64_t t0 = dq_now_ns();
	gow_hle_block_begin(); /* (counted as waiting) */
	pthread_mutex_lock(&g_dq_lock);
	for (;;) {
		if (!g_dq_waiting || (int32_t)(count - g_dq_wait_for) < 0)
			g_dq_wait_for = count;
		__atomic_store_n(&g_dq_waiting, 1u, __ATOMIC_SEQ_CST);
		if ((int32_t)(__atomic_load_n(&g_dq_tail, __ATOMIC_SEQ_CST) - count) >= 0)
			break;
		pthread_cond_wait(&g_dq_done, &g_dq_lock);
	}
	pthread_mutex_unlock(&g_dq_lock);
	gow_hle_block_end();
	g_dq_wait_ns += dq_now_ns() - t0;
}

/* every draw queued so far done */
static void dq_drain(void)
{
	if (g_dq_on > 0)
		dq_wait(__atomic_load_n(&g_dq_head, __ATOMIC_ACQUIRE));
}

static bool dq_make(void)
{
	if (g_dq_started)
		return true;
	if (!g_dq)
		g_dq = calloc(DQ_SIZE, sizeof *g_dq);
	if (!g_snap)
		g_snap = gow_guest_alloc(DQ_SNAP_BYTES, 4096);
	if (!g_dq || !g_snap || !gow_guest_host_ptr(g_snap, DQ_SNAP_BYTES)) {
		xsdk_log_write("vita: GXM: no memory for the draw thread: draws on the Render thread");
		return false;
	}
	pthread_t t;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, 1u << 20);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	g_dq_started = pthread_create(&t, &at, dq_main, 0) == 0;
	pthread_attr_destroy(&at);
	if (!g_dq_started)
		xsdk_log_write("vita: GXM: the draw thread didn't start: draws on the Render thread");
	return g_dq_started;
}

static void dq_start(void)
{
	g_dq_on = 0;
	g_dq_hw = 3u;
	FILE *f = fopen("draw_thread.txt", "rb");
	if (!f) {
		unsigned at = 1u; /* hardware thread 3 */
		if (!dq_make()) /* (said) */
			return;
		g_dq_auto = true;
		g_dq_at = at;
		__atomic_store_n(&g_dq_hw, g_dq_places[at], __ATOMIC_RELEASE);
		g_dq_on = 1;
		xsdk_log_write("vita: GXM: draws on a thread of their own, hardware thread %u; others tried in heavy scenes", g_dq_hw);
		return;
	}
	int at = fgetc(f);
	fclose(f);
	if (at == '1' || at == '3' || at == '5')
		g_dq_hw = (unsigned)(at - '0');
	if (at != '0' && dq_make())
		g_dq_on = 1;
	if (g_dq_on)
		xsdk_log_write("vita: GXM: draws on a thread of their own, hardware thread %u (draw_thread.txt)", g_dq_hw);
	else
		xsdk_log_write("vita: GXM: draws on the Render thread (draw_thread.txt)");
}

/* Where the draws are quickest, measured as the game runs: called between two frames, the queue empty. While frames
 * take over 17.5 ms (under 60 fps: since the 30 to 60 fps step of 2026-12-16 a frame isn't held to 33 ms, so the
 * light scenes, where the main thread is the limit and a draw thread beside it on core 0 slows it, are timed too;
 * before, only scenes over 35 ms were, and the place found there stayed: hardware thread 1 most of a long console
 * session of God of War), now and then the present place (a), another (b) and the present one again are timed over 30 frames
 * each; b is kept when its frames are 4% shorter than both. A scene that changed meanwhile (the two a's apart) says
 * nothing, and one back at 60 fps after the first a ends the trial (there is nothing to gain, and b may lose). b is the
 * other hardware thread; Render itself, the slowest in every trial of the console's, one time in four. */
uint32_t gow_gxm_draw_hw(void) { return g_dq_on > 0 ? __atomic_load_n(&g_dq_hw, __ATOMIC_RELAXED) : 0u; }
extern uint32_t gow_hle_particle_hw(void);

static void dq_tune(uint64_t now)
{
	enum { SKIP = 5, TIMED = 30 };
	const unsigned *places = g_dq_places;
	static uint64_t last, next;
	static unsigned trying, step, n, pause_s = 10, turn;
	const unsigned at = g_dq_at;
	static float avg = 33.f, sum[3];
	if (!g_dq_auto || g_dq_on < 0)
		return;
	float ms = last ? (float)(now - last) * 0.001f : 33.f;
	last = now;
	if (ms > 120.f) { /* something loading: start over */
		if (step)
			goto back;
		return;
	}
	/* (17 December) timed by the frame's work, not its length: at the fixed cadences (30 most of the time, 20, 60)
	 * every frame lasts 33.3 or 50 ms whatever the draw thread's place, and the console's trials all came out the
	 * same ("33.3 and 33.3, on 3: 33.3"): nothing was ever learned in GoW II's heavy scenes. The work is the busier of
	 * the main thread (on core 0 beside hardware thread 1), Render (on core 1 beside 3), their waits left out, and the
	 * draw path */
	extern float gow_hle_last_work_ms(void);
	ms = gow_hle_last_work_ms();
	{ /* and the draw path, when it is the longest (the main thread then waits for Render, Render for the draws) */
		static uint64_t draw_was;
		uint64_t dns, dn, nat;
		gxm_soft_counters(&dns, &dn, &nat);
		float draw = draw_was && dns >= draw_was ? (float)(dns - draw_was) * 1e-6f : 0.f;
		draw_was = dns;
		if (draw > ms && draw < 120.f)
			ms = draw;
	}
	avg += (ms - avg) * 0.05f;
	if (!step) {
		if (avg < 15.f || now < next)
			return;
		if (!dq_make()) {
			g_dq_auto = false;
			return;
		}
		trying = !at ? 1u + turn++ % 2u : turn++ % 4u == 3u ? 0u : 3u - at;
		if (places[trying] && places[trying] == gow_hle_particle_hw()) { /* the particles' place: not tried */
			next = now + pause_s * 1000000ull;
			return;
		}
		step = 1, n = 0;
		sum[0] = sum[1] = sum[2] = 0.f;
		return;
	}
	if (++n > SKIP)
		sum[step - 1u] += ms;
	if (n < SKIP + TIMED)
		return;
	n = 0;
	if (step == 1u && sum[0] < 14.f * TIMED)
		goto back; /* (light enough for 60 already: nothing to gain) */
	if (step < 3u) {
		unsigned p = places[step == 1u ? trying : at];
		++step;
		if (p)
			__atomic_store_n(&g_dq_hw, p, __ATOMIC_RELEASE);
		g_dq_on = p != 0;
		return;
	}
	{
		float a0 = sum[0] / TIMED, b = sum[1] / TIMED, a1 = sum[2] / TIMED;
		bool same = fabsf(a0 - a1) < 0.12f * a0, better = same && b < 0.96f * fminf(a0, a1);
		xsdk_log_write("vita: GXM: draws on %u: work %.1f and %.1f ms a frame, on %u: %.1f: %s (0 is Render, 1 and 3 the hardware threads)",
			places[at], a0, a1, places[trying], b, !same ? "the scene changed" : better ? "moved" : "stays");
		if (better)
			g_dq_at = trying;
		if (same)
			pause_s = better ? 10u : pause_s < 120u ? pause_s * 2u : 120u;
	}
back:
	step = 0;
	next = now + pause_s * 1000000ull;
	if (places[g_dq_at])
		__atomic_store_n(&g_dq_hw, places[g_dq_at], __ATOMIC_RELEASE);
	g_dq_on = places[g_dq_at] != 0;
}

/* the next command's place, its state filled in; waits while the queue is full */
static DrawCmd *dq_next(int kind)
{
	uint32_t head = g_dq_head;
	if (head - __atomic_load_n(&g_dq_tail, __ATOMIC_ACQUIRE) >= DQ_SIZE)
		dq_wait(head - DQ_SIZE / 2u);
	DrawCmd *q = &g_dq[head % DQ_SIZE];
	q->kind = kind;
	q->s = g_state;
	return q;
}

static void dq_put(DrawCmd *q)
{
	q->snap_end = g_snap_head;
	__atomic_store_n(&g_dq_head, g_dq_head + 1u, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&g_dq_sleeping, __ATOMIC_SEQ_CST)) {
		pthread_mutex_lock(&g_dq_lock);
		pthread_cond_signal(&g_dq_work);
		pthread_mutex_unlock(&g_dq_lock);
	}
}

/* the bytes of its uniform buffer a program's parameters reach (once a program: they don't change) */
static uint32_t uniform_bytes(uint32_t gxp)
{
	static struct {
		uint32_t gxp, bytes;
	} seen[512];
	uint32_t i = (gxp >> 4) & 511u;
	if (gxp && seen[i].gxp == gxp)
		return seen[i].bytes;
	uint32_t n = gxp_param_count(gxp), end = 0;
	for (uint32_t k = 0; k < n; ++k) {
		uint32_t p = gxp_param(gxp, k);
		if (gxp_param_category(p) != 1u) /* SCE_GXM_PARAMETER_CATEGORY_UNIFORM */
			continue;
		uint32_t arr = gxp_param_array(p), last = gxp_param_resource(p) + (arr ? arr : 1u) * 4u;
		end = last > end ? last : end;
	}
	uint32_t bytes = end > UNIFORM_SLICE / 4u ? UNIFORM_SLICE : (end * 4u + 15u) & ~15u;
	seen[i].gxp = gxp;
	seen[i].bytes = bytes;
	return bytes;
}

uint32_t gow_uniform_reach(uint32_t gxp) { return uniform_bytes(gxp); }

/* n bytes of the ring for a queued draw's uniforms: whole 128-byte lines, no two draws' share one */
static uint32_t dq_room(uint32_t n)
{
	uint32_t at = g_snap_head % DQ_SNAP_BYTES;
	uint32_t room = (n + 127u) & ~127u, skip = at + room > DQ_SNAP_BYTES ? DQ_SNAP_BYTES - at : 0;
	if (g_snap_head + skip + room - __atomic_load_n(&g_snap_tail, __ATOMIC_ACQUIRE) > DQ_SNAP_BYTES)
		dq_drain();
	g_snap_head += skip;
	uint32_t to = g_snap + g_snap_head % DQ_SNAP_BYTES;
	g_snap_head += room;
#if defined(__PPC__) || defined(__powerpc__)
	/* (the ring comes round after thousands of draws: its lines are made in the cache, not read from memory first) */
	unsigned char *p = gow_guest_host_ptr(to, room);
	for (uint32_t i = 0; p && i < room; i += 128u)
		__asm__ volatile("dcbzl 0,%0" : : "r"(p + i) : "memory");
#endif
	return to;
}

/* the default uniform buffers reserved from the ring (reserve_uniforms): how much of each. The game fills them once, for
 * the draws until its next reservation, so a queued draw reads them where they are */
static uint32_t g_reserved[2], g_reserved_bytes[2];

/* a copy of the uniform buffer at from for a queued draw; from itself when there's nothing to copy */
static uint32_t dq_uniforms(uint32_t from, uint32_t program, int kind)
{
	uint32_t n = from && program ? uniform_bytes(RD32(program)) : 0;
	if (!n || (from == g_reserved[kind] && n <= g_reserved_bytes[kind]))
		return from;
	const void *src = gow_guest_host_ptr(from, n);
	if (!src)
		return from;
	uint32_t to = dq_room(n);
	memcpy(gow_guest_host_ptr(to, n), src, n);
	return to;
}

/* a draw with the state as it is but for the vertex program and, from a precomputed one's, its streams (guest address of
 * four; 0: none of them) */
static void dq_draw(uint32_t primitive, uint32_t index_type, uint32_t indices, uint32_t count, uint32_t vertex_program,
	bool precomputed, uint32_t streams)
{
	DrawCmd *q = dq_next(DQ_DRAW);
	q->s.vertex_program = vertex_program;
	if (precomputed)
		for (uint32_t i = 0; i < 4u; ++i)
			q->s.streams[i] = streams ? RD32(streams + i * 4u) : 0;
	q->a[0] = primitive;
	q->a[1] = index_type;
	q->a[2] = indices;
	q->a[3] = count;
	q->s.vertex_uniforms = dq_uniforms(g_state.vertex_uniforms, vertex_program, 0);
	q->s.fragment_uniforms = dq_uniforms(g_state.fragment_uniforms, g_state.fragment_program, 1);
	dq_put(q);
}
#else
static void dq_drain(void) {}
#endif

static void h_finish(Cpu *c)
{
	dq_drain();
	RET(GXM_OK);
}

/* ---- scene and state ---- */
/* sceGxmBeginScene(ctx, flags, render target, valid region, vertex sync, fragment sync, colour surface, depth) */
static void h_begin_scene(Cpu *c)
{
	uint32_t surface = SARG(2);
	pthread_mutex_lock(&g_lock);
	if (surface) {
		g_state.target = RD32(surface);
		g_state.target_format = RD32(surface + 4);
		g_state.target_width = RD32(surface + 8) & 0xFFFFu;
		g_state.target_height = RD32(surface + 8) >> 16;
		g_state.target_stride = RD32(surface + 12);
	} else {
		g_state.target = 0;
	}
	g_state.clip_x0 = 0;
	g_state.clip_y0 = 0;
	g_state.clip_x1 = g_state.target_width;
	g_state.clip_y1 = g_state.target_height;
	g_scenes++;
	/* our SceGxmDepthStencilSurface: +0 depth data, +4 force load (bit 0), +8 background depth (f32 bits) */
	uint32_t ds = SARG(3);
	bool ds_load = ds && (RD32(ds + 4) & 1u);
	float bgf;
	{
		uint32_t bg = ds ? RD32(ds + 8) : 0;
		memcpy(&bgf, &bg, 4);
		if (!(bgf >= 0.f && bgf <= 1.f))
			bgf = 1.f;
		gxm_soft_begin_depth(&g_state, ds ? (RD32(ds) ? RD32(ds) : ds) : 0, ds_load, bgf);
	}
	g_skip_scene = false;
	if (g_state.target && gow_hle_display_is_framebuffer(g_state.target)) {
		/* drawing on the GPU costs a few ms: skipping would only hide frames the game has already paid for */
		bool gpu = false;
#ifdef GOW_GPU
		gpu = gxm_gpu_ready();
#endif
		g_skip_scene = !gpu && gow_hle_display_behind_us() > 16667u && g_skipped_in_row < GXM_MAX_SKIP;
		g_skipped_in_row = g_skip_scene ? g_skipped_in_row + 1u : 0u;
		g_skipped_total += g_skip_scene;
		mark_skipped(g_state.target, g_skip_scene);
	}
#ifdef GOW_GPU
	{
		extern unsigned gxm_gpu_debug;
		if ((gxm_gpu_debug & 0x1000u) && gxm_gpu_frame() % 150u < 24u)
			xsdk_log_write("vita: seq: f %u draws %u scene tgt %08X %ux%u depth %08X load %d", (unsigned)gxm_gpu_frame(), (unsigned)g_draws,
				(unsigned)g_state.target, (unsigned)g_state.target_width, (unsigned)g_state.target_height,
				ds ? (unsigned)(RD32(ds) ? RD32(ds) : ds) : 0u, (int)ds_load);
	}
	g_scene_queued = false;
	if (gxm_gpu_ready() && g_state.target && !g_skip_scene) {
		uint32_t depth = ds ? (RD32(ds) ? RD32(ds) : ds) : 0u;
		if (g_dq_on < 0)
			dq_start();
		extern int gow_movie_skip_decode(void);
		if (g_dq_on > 0 && gow_movie_skip_decode()) {
			/* a converted movie plays: its decoder has the draw thread's core, and its frames take a few draws */
			dq_drain();
			gxm_gpu_begin_scene(g_state.target, g_state.target_width, g_state.target_height, depth, ds_load, bgf);
		} else if (g_dq_on > 0) {
			DrawCmd *q = dq_next(DQ_BEGIN);
			q->a[0] = depth;
			q->a[1] = ds_load;
			q->background = bgf;
			dq_put(q);
			g_scene_queued = true;
		} else {
			gxm_gpu_begin_scene(g_state.target, g_state.target_width, g_state.target_height, depth, ds_load, bgf);
		}
	}
#endif
	pthread_mutex_unlock(&g_lock);
	RET(GXM_OK);
}

/* sceGxmSetViewport(ctx, x offset, x scale, y offset, y scale, z offset, z scale): floats in s0-s5 */
static void h_set_viewport(Cpu *c)
{
	g_state.vp_xo = c->vfp.f[VFP_SI(0)];
	g_state.vp_xs = c->vfp.f[VFP_SI(1)];
	g_state.vp_yo = c->vfp.f[VFP_SI(2)];
	g_state.vp_ys = c->vfp.f[VFP_SI(3)];
	g_state.vp_zo = c->vfp.f[VFP_SI(4)];
	g_state.vp_zs = c->vfp.f[VFP_SI(5)];
	g_state.viewport_set = true;
	{
		/* each depth mapping the game uses, once */
		static float seen[8][2];
		static int n;
		bool known = false;
		for (int i = 0; i < n; ++i)
			known |= seen[i][0] == g_state.vp_zs && seen[i][1] == g_state.vp_zo;
		if (!known && n < 8) {
			seen[n][0] = g_state.vp_zs;
			seen[n][1] = g_state.vp_zo;
			++n;
			xsdk_log_write("vita: GXM viewport: z scale %.4f offset %.4f (x %.1f %.1f, y %.1f %.1f)", g_state.vp_zs,
				g_state.vp_zo, g_state.vp_xs, g_state.vp_xo, g_state.vp_ys, g_state.vp_yo);
		}
	}
	RET(GXM_OK);
}

/* sceGxmSetRegionClip(ctx, mode, x min, y min, x max, y max) */
static void h_region_clip(Cpu *c)
{
	if (A1 == 0) { /* SCE_GXM_REGION_CLIP_NONE */
		g_state.clip_x0 = 0;
		g_state.clip_y0 = 0;
		g_state.clip_x1 = g_state.target_width;
		g_state.clip_y1 = g_state.target_height;
	} else {
		g_state.clip_x0 = A2;
		g_state.clip_y0 = A3;
		g_state.clip_x1 = SARG(0) + 1u;
		g_state.clip_y1 = SARG(1) + 1u;
	}
	RET(GXM_OK);
}

static void h_set_vertex_program(Cpu *c) { g_state.vertex_program = A1; RET(GXM_OK); }
static void h_set_fragment_program(Cpu *c) { g_state.fragment_program = A1; RET(GXM_OK); }
/* sceGxmDepthStencilSurfaceInit(surface, format, type, stride, depth data, stencil data) */
static void h_ds_init(Cpu *c)
{
	if (A0) {
		WR32(A0, SARG(0) ? SARG(0) : A0);
		WR32(A0 + 4, 0);
		WR32(A0 + 8, 0x3F800000u); /* 1.0 */
		WR32(A0 + 12, SARG(1));
	}
	RET(GXM_OK);
}

/* SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED is 2 */
static void h_ds_force_load(Cpu *c)
{
	if (A0)
		WR32(A0 + 4, (RD32(A0 + 4) & ~1u) | (A1 == 2u ? 1u : 0u));
	RET(GXM_OK);
}

/* sceGxmDepthStencilSurfaceSetBackgroundDepth(surface, float depth in s0) */
static void h_ds_background(Cpu *c)
{
	if (A0) {
		float f = c->vfp.f[VFP_SI(0)];
		uint32_t b;
		memcpy(&b, &f, 4);
		WR32(A0 + 8, b);
	}
	RET(GXM_OK);
}

static void h_set_cull(Cpu *c) { g_state.cull = A1; RET(GXM_OK); }
/* sceGxmSetFrontDepthBias(ctx, factor, units): GoW pulls its decals (Kratos's brows, scars) forward with it; without,
 * they fought the face under them for depth (patches of a brighter face, changing every frame) */
static void h_set_front_depth_bias(Cpu *c)
{
	g_state.bias_factor = (int32_t)A1;
	g_state.bias_units = (int32_t)A2;
	static int said;
	if ((A1 || A2) && said++ < 6)
		xsdk_log_write("vita: GXM: front depth bias factor %d units %d", (int)(int32_t)A1, (int)(int32_t)A2);
	RET(GXM_OK);
}
/* SceGxmDepthFunc: NEVER 0 .. ALWAYS 0x01C00000, in steps of 0x00400000; SceGxmDepthWriteMode: DISABLED 0x00100000 */
static void h_depth_func(Cpu *c) { g_state.depth_func = (A1 >> 22) & 7u; RET(GXM_OK); }
/* sceGxmSetFrontStencilFunc(ctx, func, stencil fail, depth fail, depth pass, compare mask, write mask), Back; SceGxmStencilFunc
 * steps by 0x02000000 (never .. always), SceGxmStencilOp by 1 (keep, zero, replace, ++, --, invert, ++ and -- wrapping). The
 * games' shadows are made with it (gxm_soft.c) */
static void stencil_func(Cpu *c, int back)
{
	const uint32_t v = (A1 >> 25 & 7u) | (A2 & 7u) << 4 | (A3 & 7u) << 8 | (SARG(0) & 7u) << 12 | (SARG(1) & 255u) << 16 |
		(SARG(2) & 255u) << 24;
	if (g_state.stencil[back] != v) {
		static uint32_t told[24]; /* each setting once */
		static unsigned n;
		unsigned k = 0;
		while (k < n && told[k] != v)
			++k;
		if (k == n && n < 24u && (told[n++] = v, true))
			xsdk_log_write("vita: GXM: %s stencil: func %08X, fail %X, depth fail %X, pass %X, masks %02X %02X (two sides %d, reference %u)",
				back ? "back" : "front", (unsigned)A1, (unsigned)A2, (unsigned)A3, (unsigned)SARG(0), (unsigned)SARG(1) & 255u,
				(unsigned)SARG(2) & 255u, g_state.two_sided, g_state.stencil_ref[back]);
	}
	g_state.stencil[back] = v;
	RET(GXM_OK);
}
static void h_front_stencil(Cpu *c) { stencil_func(c, 0); }
static void h_back_stencil(Cpu *c) { stencil_func(c, 1); }
static void h_front_stencil_ref(Cpu *c) { g_state.stencil_ref[0] = (uint8_t)A1; RET(GXM_OK); }
static void h_back_stencil_ref(Cpu *c) { g_state.stencil_ref[1] = (uint8_t)A1; RET(GXM_OK); }
static void h_two_sided(Cpu *c) { g_state.two_sided = A1 != 0; RET(GXM_OK); } /* (0x800 enabled) */
static void h_fp_enable(Cpu *c) { g_state.fp_disabled = A1 == 0x00200000u; RET(GXM_OK); }

static void h_depth_write(Cpu *c) { g_state.depth_write = A1 != 0x00100000u; RET(GXM_OK); }

static void h_set_vertex_stream(Cpu *c)
{
	if (A1 < 4u)
		g_state.streams[A1] = A2;
	RET(GXM_OK);
}

static void h_set_fragment_texture(Cpu *c)
{
	if (A1 < 4u && A2) {
		for (uint32_t i = 0; i < 4; ++i)
			g_state.textures[A1][i] = RD32(A2 + i * 4u);
		g_state.texture_palette[A1] = gxm_soft_palette_of(A2);
	}
	RET(GXM_OK);
}

/* the default uniform buffers: a fresh slice of a ring per reservation, kept until the next one */
static uint32_t reserve_slice(void)
{
	pthread_mutex_lock(&g_lock);
	if (g_uniform_next + UNIFORM_SLICE > g_uniform_ring_size)
		g_uniform_next = 0; /* (draws still queued have copies of theirs: dq_uniforms) */
	uint32_t a = g_uniform_ring + g_uniform_next;
	g_uniform_next += UNIFORM_SLICE;
	pthread_mutex_unlock(&g_lock);
	return a;
}

/* for a queued scene, straight from the draw queue's ring and only what the program set (kind 0 the vertex one, 1 the
 * fragment one) reaches: a slice of 2 KB each, copied there at the draw, was two sets of lines never in the cache */
static uint32_t reserve_uniforms(uint32_t program, int kind)
{
#ifdef GOW_GPU
	if (g_scene_queued) {
		uint32_t n = program ? uniform_bytes(RD32(program)) : 0;
		g_reserved_bytes[kind] = n ? n : UNIFORM_SLICE;
		return g_reserved[kind] = dq_room(g_reserved_bytes[kind]);
	}
	g_reserved[kind] = 0;
#else
	(void)program, (void)kind;
#endif
	return reserve_slice();
}

static void h_reserve_vertex_uniforms(Cpu *c)
{
	g_state.vertex_uniforms = reserve_uniforms(g_state.vertex_program, 0);
	if (A1)
		WR32(A1, g_state.vertex_uniforms);
	RET(GXM_OK);
}

static void h_reserve_fragment_uniforms(Cpu *c)
{
	g_state.fragment_uniforms = reserve_uniforms(g_state.fragment_program, 1);
	if (A1)
		WR32(A1, g_state.fragment_uniforms);
	RET(GXM_OK);
}

/* count components of data from the parameter's component offset on, in the uniform buffer buf */
static inline void put_uniform(uint32_t buf, uint32_t param, uint32_t offset, uint32_t count, uint32_t data)
{
	/* the offset and count are in components; an array of 2- or 3-component vectors keeps each element 4 words
	 * apart in the buffer (GoW's g_lightdir, vec3[2]: 24 and 28, g_lightcolor at 32). Written packed, the second
	 * light's direction landed a word early and its z was whatever the buffer held before: the light changed from
	 * one of a model's draws to the next (the patches over the menu Kratos's face) */
	uint32_t res = gxp_param_resource(param), comps = (RD16(param + 4) >> 8) & 15u, arr = gxp_param_array(param);
	if (arr > 1u && comps > 1u && comps < 4u) {
		for (uint32_t i = 0; i < count; ++i) {
			uint32_t k = offset + i;
			WR32(buf + (res + (k / comps) * 4u + k % comps) * 4u, RD32(data + i * 4u));
		}
		return;
	}
	uint32_t base = buf + (res + offset) * 4u;
	/* both in the game's byte order: copied as they are */
	uint32_t *to = count ? gow_guest_host_ptr(base, count * 4u) : 0;
	const uint32_t *from = to ? gow_guest_host_ptr(data, count * 4u) : 0;
	if (from && !((base | data) & 3u) && (base + count * 4u <= data || data + count * 4u <= base)) {
		uint32_t i = 0;
		for (; i + 4u <= count; i += 4u) { /* (four read, then four written: no store waits to be read) */
			uint32_t a = from[i], b = from[i + 1u], c = from[i + 2u], d = from[i + 3u];
			to[i] = a, to[i + 1u] = b, to[i + 2u] = c, to[i + 3u] = d;
		}
		for (; i < count; ++i)
			to[i] = from[i];
	} else if (from) {
		memmove(to, from, count * 4u);
	} else {
		for (uint32_t i = 0; i < count; ++i)
			WR32(base + i * 4u, RD32(data + i * 4u));
	}
}

/* sceGxmSetUniformDataF(buffer, parameter, component offset, count, float *data) */
static void h_set_uniform_f(Cpu *c)
{
	uint32_t data = SARG(0);
	if (!A0 || !A1 || !data) {
		RET(GXM_ERROR_INVALID_POINTER);
		return;
	}
	put_uniform(A0, A1, A2, A3, data);
	RET(GXM_OK);
}

/* A draw's uniforms, native: gow1_810a1760 / gow2_810d10c0 (the same instructions in both games), called twice a draw by
 * the Render thread. r0: the program's list, 16 bytes a parameter (its name's hash, the parameter, its size, its place;
 * +0x204 how many), r1: the buffer. Each is looked for by its hash in a table of 512 the caller just filled (the value's
 * address, the table's turn), and those found are set. The original also hashes the names found to know three usual
 * sets, which it copies without the system call: the same values in the same places. The first calls run both and
 * compare the buffer; a difference leaves it to the original. */
static void uniforms_of(uint32_t list, uint32_t buf, uint32_t table, uint32_t turn)
{
	for (uint32_t n = RD8(list + 0x204u), e = list; n; --n, e += 16u) {
		const uint32_t name = RD32(e);
		uint32_t i = (name >> 8) & 511u, value = 0;
		while (RD32(table + 8u * i + 4u) == turn) {
			const uint32_t v = RD32(table + 8u * i);
			if (RD32(v) == name) {
				value = v + 8u;
				break;
			}
			i = (i + 1u) & 511u;
		}
		if (!value)
			continue;
		const uint32_t param = RD32(e + 4u), size = RD32(e + 8u);
		uint32_t at = RD32(e + 12u);
		if (!buf || !param)
			continue;
		if ((size & 0xf0000u) == 0x40000u) {
			put_uniform(buf, param, at, size >> 20, value);
		} else {
			const uint32_t comps = (size >> 16) & 15u;
			for (uint32_t k = (size >> 8) & 255u; k; --k, at += comps, value += 16u)
				put_uniform(buf, param, at, comps, value);
		}
	}
}

/* the lines a mesh's uniforms are found in (gow1_810a28a0 / gow2_810d2200): three lists of values (+0x24, +0x2c and
 * +0x34, their sizes after each), and the program's list (+0x10) */
void gow_prefetch_material(uint32_t material)
{
	static const uint16_t program_lines[] = {0u, 0x80u, 0x200u, 0x280u, 0x400u, 0x480u};
	const uint32_t program = RD32(material + 0x10u);
	for (uint32_t k = 0; k < 3u; ++k) {
		const uint32_t from = RD32(material + 0x24u + 8u * k);
		uint32_t size = RD32(material + 0x28u + 8u * k);
		size = size > 0x200u ? 0x200u : size;
		for (uint32_t i = 0; from && i < size; i += 128u)
			__builtin_prefetch(G(from + i));
	}
	for (uint32_t i = 0; program && i < sizeof program_lines / sizeof program_lines[0]; ++i)
		__builtin_prefetch(G(program + program_lines[i]));
}

void gow_prefetch_mesh(uint32_t command)
{
	static const uint8_t parts[] = {0x0cu, 0x14u, 0x18u, 0x1cu};
	__builtin_prefetch(G(command + 0x100u));
	__builtin_prefetch(G(command + 0x180u));
	for (uint32_t i = 0; i < sizeof parts; ++i) {
		const uint32_t part = RD32(command + parts[i]);
		if (part)
			__builtin_prefetch(G(part));
	}
}

int gow_uniforms(Cpu *c, int game, void (*original)(Cpu *c))
{
#if !defined(UNIFORM_CHECKS)
#define UNIFORM_CHECKS 2000
#endif
	enum { CHECKS = UNIFORM_CHECKS, WORDS = UNIFORM_SLICE / 4u };
	static uint32_t checked, off, lock;
	static Cpu *running;
	const uint32_t list = A0, buf = A1, table = game == 1 ? 0x812eb548u : 0x81303cd0u;
	const uint32_t turn = RD32(game == 1 ? 0x812b6578u : 0x812dc6ccu);
	if (__builtin_expect(checked == 0u && !off, 0)) {
		/* (diagnostics: the game's own function for every draw) */
		static int asked;
		if (!asked) {
			asked = 1;
			FILE *f = fopen("uniforms_original.txt", "rb");
			if (f) {
				fclose(f);
				off = 1;
				xsdk_log_write("gow: uniforms: the original's for every draw (uniforms_original.txt)");
			}
		}
	}
	if (__builtin_expect(off | (checked < CHECKS), 0)) {
		if (off || running == c || !gow_guest_range_valid(buf, UNIFORM_SLICE) ||
			__atomic_exchange_n(&lock, 1u, __ATOMIC_ACQUIRE))
			return 0;
		static uint32_t before[WORDS], want[WORDS];
		uint32_t bad = 0;
		for (uint32_t i = 0; i < WORDS; ++i)
			before[i] = RD32(buf + 4u * i);
		running = c;
		original(c);
		running = 0;
		for (uint32_t i = 0; i < WORDS; ++i) {
			want[i] = RD32(buf + 4u * i);
			if (want[i] != before[i])
				WR32(buf + 4u * i, ~want[i]);
		}
		uniforms_of(list, buf, table, turn);
		for (uint32_t i = 0; i < WORDS; ++i)
			if (RD32(buf + 4u * i) != want[i]) {
				if (!bad++)
					xsdk_log_write("gow: uniforms: word %u: %08X for %08X (list %08X, %u)", (unsigned)i,
						(unsigned)RD32(buf + 4u * i), (unsigned)want[i], (unsigned)list, (unsigned)RD8(list + 0x204u));
				WR32(buf + 4u * i, want[i]);
			}
		if (bad) {
			off = 1;
			xsdk_log_write("gow: uniforms: not as the original's: the original from now on");
		} else if (++checked == CHECKS) {
			xsdk_log_write("gow: uniforms: %u draws' as the original's: native from now on", (unsigned)CHECKS);
		}
		__atomic_store_n(&lock, 0u, __ATOMIC_RELEASE);
		return 1;
	}
	uniforms_of(list, buf, table, turn);
	return 1;
}

/* sceGxmDraw(ctx, primitive, index type, indices, count) */
static void h_draw(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	g_draws++;
	if (g_skip_scene) {
		pthread_mutex_unlock(&g_lock);
		RET(GXM_OK);
		return;
	}
#ifdef GOW_GPU
	if (g_scene_queued) {
		dq_draw(A1, A2, A3, SARG(0), g_state.vertex_program, false, 0);
		pthread_mutex_unlock(&g_lock);
		RET(GXM_OK);
		return;
	}
#endif
	dq_drain();
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	gxm_soft_draw(&g_state, A1, A2, A3, SARG(0));
	clock_gettime(CLOCK_MONOTONIC, &t1);
	g_draw_ns += (uint64_t)(t1.tv_sec - t0.tv_sec) * 1000000000u + (uint64_t)t1.tv_nsec - (uint64_t)t0.tv_nsec;
	pthread_mutex_unlock(&g_lock);
	RET(GXM_OK);
}

/* notifications: {u32 *address, u32 value}; the GPU writes value to address when the scene is done. The rasterizer
 * is synchronous, so the scene is done when sceGxmEndScene returns. */
static void notify(uint32_t n)
{
	if (n && RD32(n))
		WR32(RD32(n), RD32(n + 4));
}

/* sceGxmEndScene(ctx, vertex notification, fragment notification) */
static void h_end_scene(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
#ifdef GOW_GPU
	if (g_scene_queued) {
		DrawCmd *q = dq_next(DQ_END);
		for (uint32_t k = 0; k < 2u; ++k) {
			uint32_t n = k ? A2 : A1;
			q->a[2u * k] = n ? RD32(n) : 0;
			q->a[2u * k + 1u] = n ? RD32(n + 4) : 0;
		}
		dq_put(q);
		g_scene_queued = false;
		pthread_mutex_unlock(&g_lock);
		RET(GXM_OK);
		return;
	}
#endif
	dq_drain();
	if (g_state.target && !g_skip_scene)
		gxm_soft_end_scene(&g_state);
	if (g_state.target && !g_skip_scene)
		gxm_soft_forget_range(g_state.target, g_state.target + g_state.target_stride * g_state.target_height * 4u);
#ifdef GOW_GPU
	if (gxm_gpu_ready() && g_state.target && !g_skip_scene)
		gxm_gpu_end_scene();
#endif
	pthread_mutex_unlock(&g_lock);
	notify(A1);
	notify(A2);
	RET(GXM_OK);
}

/* sceGxmGetNotificationRegion(): the words notifications may point at */
static void h_notification_region(Cpu *c)
{
	static uint32_t region;
	if (!region)
		region = zalloc(0x1000);
	RET(region);
}

/* sceGxmMidSceneFlush(ctx, flags, vertex sync, vertex notification) */
static void h_mid_scene_flush(Cpu *c)
{
	dq_drain();
	notify(A3);
	RET(GXM_OK);
}

/* sceGxmDisplayQueueAddEntry(old sync, new sync, callback data): the game's callback, with a copy of the data */
static void h_display_queue_add(Cpu *c)
{
	dq_drain(); /* (the callback shows the frame) */
#ifdef GOW_GPU
	dq_tune(gow_hle_now_us());
	gxm_gpu_frame_done();
#endif
	if (g_display_callback && A2) {
		uint32_t size = g_display_data_size ? g_display_data_size : 4u;
		uint32_t copy = reserve_slice();
		for (uint32_t i = 0; i < size && i < 0x400u; i += 4)
			WR32(copy + i, RD32(A2 + i));
		gow_vita_call(c, g_display_callback, copy, 0, 0, 0);
	}
	pthread_mutex_lock(&g_lock);
	gxm_soft_new_frame();
	pthread_mutex_unlock(&g_lock);
#if !defined(__PPC__) && !defined(__powerpc__)
	{
		static unsigned frames;
		++frames;
		if (getenv("GOW_SLOW_MS") && frames > (unsigned)atoi(getenv("GOW_SLOW_FROM") ? getenv("GOW_SLOW_FROM") : "0"))
			usleep((useconds_t)atoi(getenv("GOW_SLOW_MS")) * 1000u); /* host test: frames as slow as on the phone */
	}
#endif
	uint64_t shown = ++g_frames_shown;
	/* once: it reads through up to 300 MB of the games' memory, a stall of the Render thread each time it ran */
	if (shown == 450u) {
		extern void gow_hle_memblock_usage(void);
		gow_hle_memblock_usage();
	}
	static uint64_t last_us;
	uint64_t us = gow_hle_now_us();
	static uint64_t last_shown;
	{
		extern void gow_hle_log_main_waits(uint64_t now_us);
		gow_hle_log_main_waits(us);
	}
	if (shown == 1 || (shown % 60u) == 0 || us - last_us > 5000000u) {
		uint64_t frames = shown - last_shown ? shown - last_shown : 1u;
		xsdk_log_write("vita: GXM: frame %u (%u draws so far, %.1f fps, raster %.1f ms/frame, %u skipped, heap %u KiB)",
			(unsigned)shown, (unsigned)g_draws, last_us && shown > 1 ? frames * 1e6 / (double)(us - last_us) : 0.0,
			g_draw_ns / 1e6 / (double)frames, (unsigned)g_skipped_total, (unsigned)(gow_guest_heap_used() >> 10));
#ifdef GOW_GPU
		if (g_dq_on > 0)
			xsdk_log_write("vita: GXM: draw thread: Render waited %.1f ms a frame for it", g_dq_wait_ns / 1e6 / (double)frames);
		g_dq_wait_ns = 0;
#endif
		g_draw_ns = 0;
		last_us = us;
		last_shown = shown;
	}
	RET(GXM_OK);
}

/* parameter queries: +0 name (relative), +4 category:4 type:4 components:4 container:4, +6 semantic, +8 array,
 * +12 resource index */
static void h_param_name(Cpu *c) { RET(A0 ? A0 + RD32(A0) : 0); }
static void h_param_type(Cpu *c) { RET(A0 ? (RD16(A0 + 4) >> 4) & 15u : 0); }
static void h_param_container(Cpu *c) { RET(A0 ? (RD16(A0 + 4) >> 12) & 15u : 0); }
static void h_param_semantic(Cpu *c) { RET(A0 ? RD16(A0 + 6) & 0xFFu : 0); }
static void h_param_semantic_index(Cpu *c) { RET(A0 ? (RD16(A0 + 6) >> 8) & 0xFFu : 0); }
/* sceGxmProgramParameterGetIndex(program, parameter) */
static void h_param_index(Cpu *c)
{
	uint32_t count = gxp_param_count(A0);
	for (uint32_t i = 0; i < count; ++i)
		if (gxp_param(A0, i) == A1) {
			RET(i);
			return;
		}
	RET(0xFFFFFFFFu);
}

static void h_tex_stride(Cpu *c) { RET(A0 ? RD32(A0 + 12) & 0xFFFFu : 0); }
static void h_tex_type(Cpu *c) { RET(A0 && ((RD32(A0 + 12) >> 16) & 1u) ? 0x80000000u : 0x60000000u); }

/* sceGxmTransferCopy(width, height, key value, key mask, key mode, src format, src type, src, src x, src y,
 * src stride, dst format, dst type, dst, dst x, dst y, dst stride, sync, flags, notification): 32-bit pixels */
static void h_transfer_copy(Cpu *c)
{
	uint32_t w = A0, h = A1;
	uint32_t src = SARG(3), sx = SARG(4), sy = SARG(5), sstride = SARG(6);
	uint32_t dst = SARG(9), dx = SARG(10), dy = SARG(11), dstride = SARG(12);
	dq_drain(); /* (in the GPU's order: after the draws before it) */
	if (src && dst)
		for (uint32_t y = 0; y < h; ++y)
			for (uint32_t x = 0; x < w; ++x)
				WR32(dst + (dy + y) * dstride + (dx + x) * 4u, RD32(src + (sy + y) * sstride + (sx + x) * 4u));
	RET(GXM_OK);
}

/* sceGxmTransferDownscale(src format, src, src x, src y, src w, src h, src stride, dst format, dst, dst x, dst y,
 * dst stride, sync, flags, notification): a 2x2 box filter on 32-bit pixels */
static void h_transfer_downscale(Cpu *c)
{
	uint32_t src = A1, sx = A2, sy = A3, sw = SARG(0), sh = SARG(1), sstride = SARG(2);
	uint32_t dst = SARG(4), dx = SARG(5), dy = SARG(6), dstride = SARG(7);
	dq_drain();
	if (src && dst)
		for (uint32_t y = 0; y + 1 < sh; y += 2)
			for (uint32_t x = 0; x + 1 < sw; x += 2) {
				uint32_t sum[4] = {0, 0, 0, 0};
				for (uint32_t k = 0; k < 4; ++k) {
					uint32_t p = RD32(src + (sy + y + k / 2u) * sstride + (sx + x + k % 2u) * 4u);
					for (int ch = 0; ch < 4; ++ch)
						sum[ch] += (p >> (8 * ch)) & 255u;
				}
				WR32(dst + (dy + y / 2u) * dstride + (dx + x / 2u) * 4u,
					(sum[0] / 4) | (sum[1] / 4) << 8 | (sum[2] / 4) << 16 | (sum[3] / 4) << 24);
			}
	RET(GXM_OK);
}

/* sceGxmTransferCopy / fill / downscale: not used by the menu so far */

/* ---- precomputed draws: SceGxmPrecomputedDraw (44 bytes, the game's) holds here +0 vertex program, +4 primitive,
 * +8 index format, +12 indices, +16 index count, +20 extra data (GetPrecomputedDrawSize bytes: the vertex streams) */
enum { PRECOMP_STREAMS = 16 };
static void h_precomputed_draw_size(Cpu *c) { RET(PRECOMP_STREAMS * 4u); }

static void h_precomputed_draw_init(Cpu *c)
{
	uint32_t pd = A0, extra = A2;
	if (!pd) {
		RET(GXM_ERROR_INVALID_POINTER);
		return;
	}
	for (uint32_t i = 0; i < 44u; i += 4)
		WR32(pd + i, 0);
	WR32(pd, A1);
	WR32(pd + 20, extra);
	if (extra)
		for (uint32_t i = 0; i < PRECOMP_STREAMS; ++i)
			WR32(extra + i * 4u, 0);
	RET(GXM_OK);
}

static void h_precomputed_draw_stream(Cpu *c)
{
	uint32_t extra = A0 ? RD32(A0 + 20) : 0;
	if (extra && A1 < PRECOMP_STREAMS)
		WR32(extra + A1 * 4u, A2);
	RET(GXM_OK);
}

static void h_precomputed_draw_all_streams(Cpu *c)
{
	uint32_t extra = A0 ? RD32(A0 + 20) : 0;
	uint32_t n = A0 && RD32(A0) ? RD32(RD32(A0) + 8) : 0; /* the vertex program's stream count */
	for (uint32_t i = 0; extra && A1 && i < n && i < PRECOMP_STREAMS; ++i)
		WR32(extra + i * 4u, RD32(A1 + i * 4u));
	RET(GXM_OK);
}

/* sceGxmPrecomputedDrawSetParams(draw, primitive, index format, indices, count) (and the instanced form) */
static void h_precomputed_draw_params(Cpu *c)
{
	if (A0) {
		WR32(A0 + 4, A1);
		WR32(A0 + 8, A2);
		WR32(A0 + 12, A3);
		WR32(A0 + 16, SARG(0));
	}
	RET(GXM_OK);
}

/* sceGxmDrawPrecomputed(ctx, draw): its program and streams for this draw, then the context's again */
static void h_draw_precomputed(Cpu *c)
{
	uint32_t pd = A1;
	if (!pd || !RD32(pd)) {
		RET(GXM_OK);
		return;
	}
	pthread_mutex_lock(&g_lock);
	g_draws++;
#ifdef GOW_GPU
	if (!g_skip_scene && g_scene_queued) {
		dq_draw(RD32(pd + 4), RD32(pd + 8), RD32(pd + 12), RD32(pd + 16), RD32(pd), true, RD32(pd + 20));
	} else
#endif
	if (!g_skip_scene) {
		uint32_t vp = g_state.vertex_program, streams[4];
		memcpy(streams, g_state.streams, sizeof streams);
		g_state.vertex_program = RD32(pd);
		uint32_t extra = RD32(pd + 20);
		for (uint32_t i = 0; i < 4u; ++i)
			g_state.streams[i] = extra ? RD32(extra + i * 4u) : 0;
		dq_drain();
		struct timespec t0, t1;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		gxm_soft_draw(&g_state, RD32(pd + 4), RD32(pd + 8), RD32(pd + 12), RD32(pd + 16));
		clock_gettime(CLOCK_MONOTONIC, &t1);
		g_draw_ns += (uint64_t)(t1.tv_sec - t0.tv_sec) * 1000000000u + (uint64_t)t1.tv_nsec - (uint64_t)t0.tv_nsec;
		g_state.vertex_program = vp;
		memcpy(g_state.streams, streams, sizeof streams);
	}
	pthread_mutex_unlock(&g_lock);
	RET(GXM_OK);
}

const GowHleEntry gow_hle_gxm[] = {
	{"sceGxmGetPrecomputedDrawSize", h_precomputed_draw_size},
	{"sceGxmPrecomputedDrawInit", h_precomputed_draw_init},
	{"sceGxmPrecomputedDrawSetVertexStream", h_precomputed_draw_stream},
	{"sceGxmPrecomputedDrawSetAllVertexStreams", h_precomputed_draw_all_streams},
	{"sceGxmPrecomputedDrawSetParams", h_precomputed_draw_params},
	{"sceGxmPrecomputedDrawSetParamsInstanced", h_precomputed_draw_params},
	{"sceGxmDrawPrecomputed", h_draw_precomputed},
	{"sceGxmInitialize", h_initialize},
	{"sceGxmTerminate", h_ok},
	{"sceGxmMapMemory", h_ok},
	{"sceGxmUnmapMemory", h_ok},
	{"sceGxmMapVertexUsseMemory", h_ok},
	{"sceGxmUnmapVertexUsseMemory", h_ok},
	{"sceGxmMapFragmentUsseMemory", h_ok},
	{"sceGxmUnmapFragmentUsseMemory", h_ok},
	{"sceGxmCreateContext", h_create_context},
	{"sceGxmDestroyContext", h_ok},
	{"sceGxmGetRenderTargetMemSize", h_rt_mem_size},
	{"sceGxmCreateRenderTarget", h_create_render_target},
	{"sceGxmDestroyRenderTarget", h_ok},
	{"sceGxmSyncObjectCreate", h_sync_create},
	{"sceGxmSyncObjectDestroy", h_ok},
	{"sceGxmColorSurfaceInit", h_color_surface_init},
	{"sceGxmColorSurfaceGetData", h_color_surface_data},
	{"sceGxmColorSurfaceSetData", h_color_surface_set_data},
	{"sceGxmDepthStencilSurfaceInit", h_ds_init},
	{"sceGxmDepthStencilSurfaceSetForceLoadMode", h_ds_force_load},
	{"sceGxmDepthStencilSurfaceSetBackgroundDepth", h_ds_background},
	{"sceGxmDepthStencilSurfaceSetForceStoreMode", h_ok},
	{"sceGxmShaderPatcherCreate", h_patcher_create},
	{"sceGxmShaderPatcherDestroy", h_ok},
	{"sceGxmShaderPatcherRegisterProgram", h_register_program},
	{"sceGxmShaderPatcherUnregisterProgram", h_ok},
	{"sceGxmShaderPatcherGetProgramFromId", h_program_from_id},
	{"sceGxmShaderPatcherCreateVertexProgram", h_create_vertex_program},
	{"sceGxmShaderPatcherCreateFragmentProgram", h_create_fragment_program},
	{"sceGxmShaderPatcherReleaseVertexProgram", h_ok},
	{"sceGxmShaderPatcherReleaseFragmentProgram", h_ok},
	{"sceGxmVertexProgramGetProgram", h_vertex_program_gxp},
	{"sceGxmFragmentProgramGetProgram", h_vertex_program_gxp},
	{"sceGxmProgramFindParameterByName", h_find_param},
	{"sceGxmProgramParameterGetResourceIndex", h_param_resource},
	{"sceGxmProgramParameterGetCategory", h_param_category},
	{"sceGxmProgramParameterGetArraySize", h_param_array},
	{"sceGxmProgramParameterGetComponentCount", h_param_components},
	{"sceGxmProgramGetParameterCount", h_param_count},
	{"sceGxmProgramParameterGetName", h_param_name},
	{"sceGxmProgramParameterGetType", h_param_type},
	{"sceGxmProgramParameterGetContainerIndex", h_param_container},
	{"sceGxmProgramParameterGetSemantic", h_param_semantic},
	{"sceGxmProgramParameterGetSemanticIndex", h_param_semantic_index},
	{"sceGxmProgramParameterGetIndex", h_param_index},
	{"sceGxmTextureGetStride", h_tex_stride},
	{"sceGxmTextureGetType", h_tex_type},
	{"sceGxmTextureInitCube", h_tex_init_linear},
	{"sceGxmTextureInitCubeArbitrary", h_tex_init_linear},
	{"sceGxmTextureInitSwizzledArbitrary", h_tex_init_swizzled},
	{"sceGxmTransferCopy", h_transfer_copy},
	{"sceGxmTransferDownscale", h_transfer_downscale},
	{"sceGxmPushUserMarker", h_ok},
	{"sceGxmPopUserMarker", h_ok},
	{"sceGxmProgramGetParameter", h_get_param},
	{"sceGxmProgramGetSize", h_program_size},
	{"sceGxmProgramGetType", h_program_is_fragment},
	{"sceGxmTextureInitLinear", h_tex_init_linear},
	{"sceGxmTextureInitTiled", h_tex_init_tiled},
	{"sceGxmTextureInitSwizzled", h_tex_init_swizzled},
	{"sceGxmTextureInitLinearStrided", h_tex_init_strided},
	{"sceGxmTextureSetMinFilter", h_ok},
	{"sceGxmTextureSetMagFilter", h_tex_mag},
	{"sceGxmTextureSetMipFilter", h_ok},
	{"sceGxmTextureSetUAddrMode", h_tex_u},
	{"sceGxmTextureSetVAddrMode", h_ok},
	{"sceGxmTextureSetData", h_tex_data},
	{"sceGxmTextureGetData", h_tex_get_data},
	{"sceGxmTextureGetWidth", h_tex_width},
	{"sceGxmTextureGetHeight", h_tex_height},
	{"sceGxmTextureGetFormat", h_tex_format},
	{"sceGxmTextureSetPalette", h_tex_palette},
	{"sceGxmBeginScene", h_begin_scene},
	{"sceGxmEndScene", h_end_scene},
	{"sceGxmFinish", h_finish},
	{"sceGxmPadHeartbeat", h_ok},
	{"sceGxmDisplayQueueAddEntry", h_display_queue_add},
	{"sceGxmDisplayQueueFinish", h_finish},
	{"sceGxmSetViewport", h_set_viewport},
	{"sceGxmSetRegionClip", h_region_clip},
	{"sceGxmSetCullMode", h_set_cull},
	{"sceGxmSetVertexProgram", h_set_vertex_program},
	{"sceGxmSetFragmentProgram", h_set_fragment_program},
	{"sceGxmSetVertexStream", h_set_vertex_stream},
	{"sceGxmSetFragmentTexture", h_set_fragment_texture},
	{"sceGxmReserveVertexDefaultUniformBuffer", h_reserve_vertex_uniforms},
	{"sceGxmReserveFragmentDefaultUniformBuffer", h_reserve_fragment_uniforms},
	{"sceGxmSetUniformDataF", h_set_uniform_f},
	{"sceGxmDraw", h_draw},
	{"sceGxmSetFrontDepthFunc", h_depth_func},
	{"sceGxmSetBackDepthFunc", h_ok},
	{"sceGxmSetFrontDepthWriteEnable", h_depth_write},
	{"sceGxmSetBackDepthWriteEnable", h_ok},
	{"sceGxmSetFrontStencilRef", h_front_stencil_ref},
	{"sceGxmSetBackStencilRef", h_back_stencil_ref},
	{"sceGxmSetFrontStencilFunc", h_front_stencil},
	{"sceGxmSetBackStencilFunc", h_back_stencil},
	{"sceGxmSetFrontPolygonMode", h_ok},
	{"sceGxmSetBackPolygonMode", h_ok},
	{"sceGxmSetFrontPointLineWidth", h_ok},
	{"sceGxmSetBackPointLineWidth", h_ok},
	{"sceGxmSetTwoSidedEnable", h_two_sided},
	{"sceGxmSetFrontDepthBias", h_set_front_depth_bias},
	{"sceGxmSetBackDepthBias", h_ok},
	{"sceGxmSetFrontVisibilityTestEnable", h_ok},
	{"sceGxmSetBackVisibilityTestEnable", h_ok},
	{"sceGxmSetFrontFragmentProgramEnable", h_fp_enable},
	{"sceGxmSetBackFragmentProgramEnable", h_ok},
	{"sceGxmSetWClampEnable", h_ok},
	{"sceGxmSetWBufferEnable", h_ok},
	{"sceGxmSetDefaultRegionClipAndViewport", h_ok},
	{"sceGxmSetValidationEnable", h_ok},
	{"sceGxmMidSceneFlush", h_mid_scene_flush},
	{"sceGxmNotificationWait", h_finish},
	{"sceGxmGetNotificationRegion", h_notification_region},
	{0, 0},
};
