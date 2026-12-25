/* The games' Bink 2 movies, played from MPEG-1 conversions of them.
 *
 * Bink's video decoding, recompiled, decoded about 3 frames a second on the console's emulator: the movies played as
 * stills. Each movie is converted once (tools/convert_movies.sh, from your own copy of the game: the conversions are
 * game data and go beside the XEX, never into the repository) to movies_x360/<game>/.../<name>.mpg, and decoded here
 * natively with pl_mpeg. Bink still opens the .bk2, keeps the movie's time and plays its sound; tools/recomp_hooks.py
 * makes it skip its video decoding while a conversion plays (gow_movie_skip_decode) and reports each frame about to be
 * decoded (gow_movie_do_frame). The frame goes into Bink's three planes just before the game draws them
 * (gow_movie_fill, from gxm_soft.c), so the rest is the game's own drawing.
 *
 * A movie without a conversion plays through Bink as before.
 *
 * A thread of its own decodes a few frames ahead of the game (the render thread decoded them as it drew: the movies
 * ran at 18 fps on the console) and packs each for the GPU as well (gow_movie_packed: luma, Cr and Cb in one texel,
 * the chroma interpolated between its samples rather than repeated in 2x2 blocks).
 *
 * Beside the 720x480 conversions there may be 1280x720 ones (movies_x360_720p, tools/movies_720p.sh): played instead,
 * just what the screen shows, decoded by mpeg_fast.h on three hardware threads straight into GPU textures (luma above,
 * the two chroma planes below), and drawn over the whole of a target made the display's size while they play
 * (gxm_gpu.c). One the console can't keep up with goes back to the 720x480 conversion, and so do those after it.
 *
 * The x86 test build makes the conversions: with GOW_MOVIE_DUMP set, each frame Bink decoded is written there as raw
 * YUV 4:2:0 (ffmpeg's yuv420p) and the program ends with the movie. */
#include "vita_runtime.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../memory/guest_memory.h"
#include "xsdk/log.h"
#include "xsdk/thread.h"
#include <time.h>
#ifdef GOW_GPU
#include "../../graphics/xenos/gxm_gpu.h" /* gow_clock_ns */
#endif

#include <malloc.h>
/* (whole vectors: the frames 128-byte aligned; some bytes to spare past the ends, for reads of whole words) */
#define PLM_MALLOC(sz) memalign(128, (sz) + 32u)
/* (22 December, the user: "the cutscenes freeze with a fatal error", God of War II's from the PS2's own: pictures up
 * to 189 KB, where the Vita's conversions stayed under 128 KB) a picture larger than its buffer made pl_mpeg grow it
 * with realloc, which keeps no 128-byte alignment, and the VMX decoding reads whole aligned vectors. Its one realloc
 * (plm_buffer_write) has the old size at hand: a new aligned block and a copy */
static void *plm_realloc_aligned(void *p, size_t size, size_t old)
{
	void *n = memalign(128, size + 32u);
	if (n && p) {
		memcpy(n, p, old < size ? old : size);
		free(p);
	}
	return n;
}
#define PLM_REALLOC(p, sz) plm_realloc_aligned(p, sz, self->capacity)
#define PLM_FREE(p) free(p)
/* (and large enough for any picture of the movies, so it seldom grows at all) */
#define PLM_BUFFER_DEFAULT_SIZE (512 * 1024)
#ifdef GOW_GPU
struct plm_video_t;
static void decode_slices(struct plm_video_t *v);
#define PLM_DECODE_SLICES(v) decode_slices(v)
#endif
#define PL_MPEG_IMPLEMENTATION
#include "../../third_party/pl_mpeg/pl_mpeg.h"
#ifdef GOW_GPU
#include "mpeg_fast.h"
#endif

static pthread_mutex_t g_mv = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER; /* the decoder: work to do, or done with the decoder */
static plm_t *g_plm;
static int g_index = -1;      /* the number (from 0) of the last frame the decoder gave */
static double g_fps;
static volatile int g_active; /* a conversion is playing: Bink decodes no video */
static volatile uint32_t g_hbink, g_want; /* the movie's HBINK, the frame Bink is at (its FrameNum, from 1) */
static bool g_busy;           /* the decoding thread has the decoder (outside the lock) */
static bool g_eof;            /* the decoder is past the movie's last frame: nothing more to decode */
static bool g_closing;        /* the movie is being stopped: the decoding thread takes no new work */
static uint32_t g_serial;     /* movies opened: with a frame's number, its identity for the GPU's texture */

/* decoded frames, a few ahead of the game's */
enum { SLOTS = 5 };
typedef struct {
	int index; /* -1 empty, -2 being written by the decoding thread */
	uint32_t w, h, serial;
	uint8_t *y, *cr, *cb; /* the planes (chroma w/2 x h/2) */
	uint32_t *argb;       /* packed: 0xFF, luma, Cr, Cb */
} Slot;
static Slot g_slot[SLOTS];
static int g_shown = -1; /* the slot last given to the game: never rewritten while shown */

/* ---- the 1280x720 conversions ---- */
static volatile int g_hd;     /* the movie playing is one */
#ifdef GOW_GPU
enum { HD_W = 1280, HD_H = 720, HD_LATE_MAX = 45 };
extern volatile uint8_t *gxm_gpu_movie_plane(int slot, uint32_t *pitch); /* gxm_gpu.c: the slot's texture, or 0 */
static bool g_hd_off;         /* the console fell behind one: the 720x480 ones from then on */
static char g_sd_path[300];   /* the same movie's 720x480 conversion */
static volatile uint8_t *g_hd_at[SLOTS];
static uint32_t g_hd_pitch;
static struct { uint32_t frames, late; uint64_t ns, max_ns; } g_hd_stat;
static uint32_t g_black[6];

/* work shared by the thread that has it and two helpers: fn(0) to fn(n - 1), in any order */
static struct {
	pthread_mutex_t m;
	pthread_cond_t go, done;
	void (*fn)(int);
	int n, next, inside;
	bool open, started;
	uint32_t turn;
} g_par = {.m = PTHREAD_MUTEX_INITIALIZER, .go = PTHREAD_COND_INITIALIZER, .done = PTHREAD_COND_INITIALIZER};

static void *helper_main(void *arg)
{
	/* 1: the main thread's core, which waits while a movie plays; 3: the files', under them */
	xsdk_thread_move(arg ? 3u : 1u);
	xsdk_thread_set_priority(XSDK_CURRENT_THREAD, -2, 0);
	uint32_t turn = 0;
	pthread_mutex_lock(&g_par.m);
	for (;;) {
		while (!g_par.open || g_par.turn == turn)
			pthread_cond_wait(&g_par.go, &g_par.m);
		turn = g_par.turn;
		g_par.inside++;
		pthread_mutex_unlock(&g_par.m);
		for (int k; (k = __atomic_fetch_add(&g_par.next, 1, __ATOMIC_ACQ_REL)) < g_par.n;)
			g_par.fn(k);
		__sync_synchronize(); /* (what it wrote to the GPU's memory too) */
		pthread_mutex_lock(&g_par.m);
		if (!--g_par.inside)
			pthread_cond_signal(&g_par.done);
	}
	return 0;
}

static void share(void (*fn)(int), int n)
{
	pthread_mutex_lock(&g_par.m);
	if (!g_par.started) {
		g_par.started = true;
		for (uintptr_t k = 0; k < 2u; ++k) {
			pthread_t t;
			pthread_attr_t attr;
			pthread_attr_init(&attr);
			pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
			pthread_create(&t, &attr, helper_main, (void *)k); /* (without them the caller does it all) */
			pthread_attr_destroy(&attr);
		}
	}
	g_par.fn = fn;
	g_par.n = n;
	__atomic_store_n(&g_par.next, 0, __ATOMIC_RELEASE);
	g_par.turn++;
	g_par.open = true;
	pthread_cond_broadcast(&g_par.go);
	pthread_mutex_unlock(&g_par.m);
	for (int k; (k = __atomic_fetch_add(&g_par.next, 1, __ATOMIC_ACQ_REL)) < n;)
		fn(k);
	__sync_synchronize();
	pthread_mutex_lock(&g_par.m);
	g_par.open = false;
	while (g_par.inside)
		pthread_cond_wait(&g_par.done, &g_par.m);
	pthread_mutex_unlock(&g_par.m);
}

static MfPiece g_piece[256];
static const plm_video_t *g_piece_of;
static void slice_work(int k) { mf_slice(g_piece_of, g_piece[k].number, g_piece[k].p, g_piece[k].end); }
static void decode_slices(plm_video_t *v)
{
	if (!g_hd)
		return; /* a 720x480 one: pl_mpeg's own way, as ever */
	int n = mf_pieces(v, g_piece, 256);
	g_piece_of = v;
	share(slice_work, n);
}

/* a decoded frame into its slot's texture: 16 rows of luma and 8 of each chroma a piece */
static const plm_frame_t *g_put_frame;
static volatile uint8_t *g_put_to;
static void put_rows(volatile uint8_t *to, const uint8_t *from, uint32_t step, uint32_t bytes, uint32_t rows)
{
	for (; rows; --rows, to += g_hd_pitch, from += step) {
		volatile uint64_t *o = (volatile uint64_t *)(uintptr_t)to;
		const uint64_t *q = (const uint64_t *)(const void *)from;
		for (uint32_t i = 0; i < bytes / 8u; i += 4u) {
			__builtin_prefetch(q + i + 64);
			uint64_t a = q[i], b = q[i + 1u], c = q[i + 2u], e = q[i + 3u];
			o[i] = a, o[i + 1u] = b, o[i + 2u] = c, o[i + 3u] = e;
		}
	}
}
static void put_work(int k)
{
	const plm_frame_t *f = g_put_frame;
	uint32_t r = (uint32_t)k * 16u, c = r / 2u, below = (HD_H + c) * g_hd_pitch;
	put_rows(g_put_to + r * g_hd_pitch, f->y.data + r * f->y.width, f->y.width, HD_W, 16u);
	put_rows(g_put_to + below, f->cr.data + c * f->cr.width, f->cr.width, HD_W / 2u, 8u);
	put_rows(g_put_to + below + HD_W / 2u, f->cb.data + c * f->cb.width, f->cb.width, HD_W / 2u, 8u);
}
#endif

/* HBINK (the Bink SDK's structure): Width, Height, Frames, FrameNum, ... */
#define HBINK_FRAMES 8u
#define HBINK_FRAMENUM 12u

/* ".../exec/_movies/PSP2/gow1/SCEA/Semo01.bk2" -> ".../movies_x360/gow1/SCEA/Semo01.mpg" */
static bool conversion_path(const char *bk2, const char *folder, char *out, size_t size)
{
	const char *m = strstr(bk2, "_movies");
	const char *e = m ? strstr(bk2, "exec") : 0;
	const char *rest = m ? strstr(m, "PSP2") : 0;
	if (!m || !e || e > m || !rest)
		return false;
	rest += 5; /* "PSP2" and its separator */
	size_t root = (size_t)(e - bk2);
	size_t n = (size_t)snprintf(out, size, "%.*s%s%c%s", (int)root, bk2, folder, bk2[root + 4], rest);
	if (n >= size || n < 4)
		return false;
	char *dot = strrchr(out, '.');
	if (!dot)
		return false;
	strcpy(dot, ".mpg");
	return true;
}

#ifdef GOW_GPU
/* ---- the 1280x720 movies read ahead ----
 * (22 December, the console's log: a movie of God of War with 45 of its 501 frames late, at 17 ms a frame on average
 * but up to 200; God of War II's movies now come from the PS2's own, half again as large) pl_mpeg read its file in
 * 128 KB pieces on the decoding thread itself, from the USB stick the game's sound streams from too: a slow read was
 * a late frame. A thread of its own now keeps up to 4 MB of the file read ahead, and pl_mpeg takes its pieces from
 * memory. */
/* (the console's logs, every movie: pl_mpeg's first bytes waited 85-108 ms, the game's thread with them, for a first
 * piece of 256 KB from the stick the game reads the movie's .bk2 from at the same time) the first piece after an open
 * or a seek is small: the headers and the first picture come in it or right after */
enum { AHEAD_BYTES = 4u << 20, AHEAD_CHUNK = 256u << 10, AHEAD_FIRST = 32u << 10, AHEAD_ROOM_MIN = 64u << 10 };
static struct {
	pthread_mutex_t m;
	pthread_cond_t cv;
	pthread_t thread;
	FILE *f;
	uint8_t *ring;
	uint64_t head, tail, seek_to; /* file offsets: read up to head, given to pl_mpeg up to tail */
	bool eof, seek, stop, running, fresh;
	uint32_t waits;
	uint64_t wait_ns;
} g_ahead = {.m = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};

static void *ahead_main(void *arg)
{
	(void)arg;
	xsdk_thread_move(3u); /* (the files' hardware thread) */
	pthread_mutex_lock(&g_ahead.m);
	while (!g_ahead.stop) {
		if (g_ahead.seek) {
			fseek(g_ahead.f, (long)g_ahead.seek_to, SEEK_SET);
			g_ahead.head = g_ahead.tail = g_ahead.seek_to;
			g_ahead.eof = false;
			g_ahead.seek = false;
			g_ahead.fresh = true;
			pthread_cond_broadcast(&g_ahead.cv);
			continue;
		}
		uint64_t room = AHEAD_BYTES - (g_ahead.head - g_ahead.tail);
		if (g_ahead.eof || room < AHEAD_ROOM_MIN) {
			pthread_cond_wait(&g_ahead.cv, &g_ahead.m);
			continue;
		}
		size_t at = (size_t)(g_ahead.head % AHEAD_BYTES), n = AHEAD_BYTES - at;
		n = n < room ? n : (size_t)room;
		size_t most = g_ahead.fresh ? AHEAD_FIRST : AHEAD_CHUNK;
		n = n < most ? n : most;
		g_ahead.fresh = false;
		pthread_mutex_unlock(&g_ahead.m);
		size_t got = fread(g_ahead.ring + at, 1, n, g_ahead.f); /* (past head: pl_mpeg's side doesn't read there) */
		pthread_mutex_lock(&g_ahead.m);
		if (g_ahead.seek || g_ahead.stop)
			continue; /* read for a place no longer wanted */
		g_ahead.head += got;
		g_ahead.eof = got == 0;
		pthread_cond_broadcast(&g_ahead.cv);
	}
	pthread_mutex_unlock(&g_ahead.m);
	return 0;
}

static void ahead_load(plm_buffer_t *b, void *user)
{
	(void)user;
	if (b->discard_read_bytes)
		plm_buffer_discard_read_bytes(b);
	size_t want = b->capacity - b->length;
	pthread_mutex_lock(&g_ahead.m);
	if (g_ahead.head == g_ahead.tail && !g_ahead.eof && !g_ahead.stop) {
		uint64_t t0 = gow_clock_ns();
		while (g_ahead.head == g_ahead.tail && !g_ahead.eof && !g_ahead.stop)
			pthread_cond_wait(&g_ahead.cv, &g_ahead.m);
		g_ahead.waits++;
		g_ahead.wait_ns += gow_clock_ns() - t0;
	}
	uint64_t have = g_ahead.head - g_ahead.tail;
	size_t n = want < have ? want : (size_t)have;
	size_t at = (size_t)(g_ahead.tail % AHEAD_BYTES), first = AHEAD_BYTES - at < n ? AHEAD_BYTES - at : n;
	memcpy(b->bytes + b->length, g_ahead.ring + at, first);
	memcpy(b->bytes + b->length + first, g_ahead.ring, n - first);
	g_ahead.tail += n;
	b->length += n;
	if (!n)
		b->has_ended = TRUE;
	pthread_cond_broadcast(&g_ahead.cv);
	pthread_mutex_unlock(&g_ahead.m);
}

static void ahead_seek(plm_buffer_t *b, size_t offset, void *user)
{
	(void)b;
	(void)user;
	pthread_mutex_lock(&g_ahead.m);
	g_ahead.seek_to = offset;
	g_ahead.seek = true;
	pthread_cond_broadcast(&g_ahead.cv);
	while (g_ahead.seek && !g_ahead.stop)
		pthread_cond_wait(&g_ahead.cv, &g_ahead.m);
	pthread_mutex_unlock(&g_ahead.m);
}

static size_t ahead_tell(plm_buffer_t *b, void *user)
{
	(void)b;
	(void)user;
	pthread_mutex_lock(&g_ahead.m);
	size_t at = (size_t)g_ahead.tail;
	pthread_mutex_unlock(&g_ahead.m);
	return at;
}

static void ahead_close(void)
{
	if (!g_ahead.running)
		return;
	pthread_mutex_lock(&g_ahead.m);
	g_ahead.stop = true;
	pthread_cond_broadcast(&g_ahead.cv);
	pthread_mutex_unlock(&g_ahead.m);
	pthread_join(g_ahead.thread, 0);
	fclose(g_ahead.f);
	g_ahead.f = 0;
	g_ahead.running = false;
	xsdk_log_write("vita: movie: read ahead; the decoder waited for the file %u times, %.1f ms in all", (unsigned)g_ahead.waits,
		(double)g_ahead.wait_ns / 1e6);
}

/* pl_mpeg on the file through the read-ahead; 0: none (no memory, no file: the caller opens it as before) */
static plm_t *ahead_open(const char *path)
{
	if (g_ahead.running)
		return 0;
	if (!g_ahead.ring && !(g_ahead.ring = malloc(AHEAD_BYTES)))
		return 0;
	FILE *f = fopen(path, "rb");
	if (!f)
		return 0;
	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (size <= 0) {
		fclose(f);
		return 0;
	}
	g_ahead.f = f;
	g_ahead.head = g_ahead.tail = 0;
	g_ahead.eof = g_ahead.seek = g_ahead.stop = false;
	g_ahead.fresh = true;
	g_ahead.waits = 0;
	g_ahead.wait_ns = 0;
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	int bad = pthread_create(&g_ahead.thread, &attr, ahead_main, 0);
	pthread_attr_destroy(&attr);
	if (bad) {
		fclose(f);
		g_ahead.f = 0;
		return 0;
	}
	g_ahead.running = true;
	plm_buffer_t *b = plm_buffer_create_with_callbacks(ahead_load, ahead_seek, ahead_tell, (size_t)size, 0);
	plm_t *p = b ? plm_create_with_buffer(b, TRUE) : 0;
	if (!p)
		ahead_close();
	return p;
}
#endif

static void stop_locked(void)
{
	/* without g_closing the decoding thread, at the movie's end, retook the decoder before this thread got the lock,
	 * every time: the game's sceIoClose of the movie never returned (the console froze at the end of the intro) */
	g_closing = true;
	while (g_busy)
		pthread_cond_wait(&g_cv, &g_mv);
	g_closing = false;
	g_eof = false;
#ifdef GOW_GPU
	if (g_hd && g_hd_stat.frames)
		xsdk_log_write("vita: movie: 1280x720: %u frames decoded, %.1f ms each (the longest %.1f), %u shown late",
			(unsigned)g_hd_stat.frames, (double)g_hd_stat.ns / 1e6 / g_hd_stat.frames, (double)g_hd_stat.max_ns / 1e6,
			(unsigned)g_hd_stat.late);
#endif
	g_hd = 0;
	if (g_plm)
		plm_destroy(g_plm);
	g_plm = 0;
#ifdef GOW_GPU
	ahead_close(); /* (after pl_mpeg, which may still read) */
#endif
	g_index = -1;
	g_active = 0;
	g_hbink = 0;
	g_want = 0;
	for (int k = 0; k < SLOTS; ++k)
		g_slot[k].index = -1;
	g_shown = -1;
}

/* the frame's planes into a slot, and packed for the GPU */
static bool slot_fill(Slot *s, const plm_frame_t *f, int index, uint32_t serial)
{
#ifdef GOW_GPU
	if (g_hd) {
		g_put_frame = f;
		g_put_to = g_hd_at[s - g_slot];
		share(put_work, HD_H / 16);
		s->serial = serial;
		s->index = index;
		return true;
	}
#endif
	uint32_t w = f->y.width, h = f->y.height, cw = f->cr.width, ch = f->cr.height;
	if (!w || !h || cw * 2u < w || ch * 2u < h || w > 2048u)
		return false;
	if (s->w != w || s->h != h || !s->argb) {
		free(s->y);
		free(s->argb);
		s->y = malloc((size_t)w * h * 3u / 2u + 64u);
		s->argb = malloc((size_t)w * h * 4u);
		if (!s->y || !s->argb) {
			free(s->y);
			free(s->argb);
			s->y = 0;
			s->argb = 0;
			s->w = s->h = 0;
			return false;
		}
		s->w = w;
		s->h = h;
		s->cr = s->y + (size_t)w * h;
		s->cb = s->cr + (size_t)(w / 2u) * (h / 2u);
	}
	uint32_t hw = w / 2u, hh = h / 2u;
	for (uint32_t r = 0; r < h; ++r)
		memcpy(s->y + (size_t)r * w, f->y.data + (size_t)r * f->y.width, w);
	for (uint32_t r = 0; r < hh; ++r) {
		memcpy(s->cr + (size_t)r * hw, f->cr.data + (size_t)r * cw, hw);
		memcpy(s->cb + (size_t)r * hw, f->cb.data + (size_t)r * cw, hw);
	}
	/* chroma between its samples (MPEG-1 puts them in the middle of each 2x2): 3/4 the nearest, 1/4 the next, both
	 * ways */
	uint16_t vr[1024], vb[1024];
	for (uint32_t r = 0; r < h; ++r) {
		uint32_t j = r / 2u, j2 = (r & 1u) ? (j + 1u < hh ? j + 1u : j) : (j ? j - 1u : 0u);
		const uint8_t *r0 = s->cr + (size_t)j * hw, *r1 = s->cr + (size_t)j2 * hw;
		const uint8_t *b0 = s->cb + (size_t)j * hw, *b1 = s->cb + (size_t)j2 * hw;
		for (uint32_t i = 0; i < hw; ++i) {
			vr[i] = (uint16_t)(3u * r0[i] + r1[i]);
			vb[i] = (uint16_t)(3u * b0[i] + b1[i]);
		}
		const uint8_t *ly = s->y + (size_t)r * w;
		uint32_t *o = s->argb + (size_t)r * w;
		for (uint32_t i = 0; i < hw; ++i) {
			uint32_t il = i ? i - 1u : 0u, ir = i + 1u < hw ? i + 1u : i;
			uint32_t cr0 = (3u * vr[i] + vr[il] + 8u) >> 4, cb0 = (3u * vb[i] + vb[il] + 8u) >> 4;
			uint32_t cr1 = (3u * vr[i] + vr[ir] + 8u) >> 4, cb1 = (3u * vb[i] + vb[ir] + 8u) >> 4;
			o[2u * i] = 0xFF000000u | (uint32_t)ly[2u * i] << 16 | cr0 << 8 | cb0;
			o[2u * i + 1u] = 0xFF000000u | (uint32_t)ly[2u * i + 1u] << 16 | cr1 << 8 | cb1;
		}
	}
	s->serial = serial;
	s->index = index;
	return true;
}

/* a slot the decoder may write: empty, or a frame already behind the game's (never the one shown) */
static Slot *free_slot_locked(int behind)
{
	Slot *best = 0;
	for (int k = 0; k < SLOTS; ++k) {
		Slot *s = &g_slot[k];
		if (k == g_shown || s->index == -2)
			continue;
		if (s->index == -1)
			return s;
		if (s->index < behind && (!best || s->index < best->index))
			best = s;
	}
	return best;
}

static Slot *slot_of_locked(int n)
{
	for (int k = 0; k < SLOTS; ++k)
		if (g_slot[k].index == n)
			return &g_slot[k];
	return 0;
}

/* the decoding thread: keeps two frames ready past the one the game is at */
static void *decoder_main(void *arg)
{
	(void)arg;
	xsdk_thread_move(4); /* the particles' hardware thread: idle while a movie plays */
	pthread_mutex_lock(&g_mv);
	for (;;) {
		int cur = (int)g_want - 1;
		Slot *s = 0;
		if (g_plm && g_active && !g_eof && !g_closing && g_index >= 0 && g_index < cur + 2 &&
			(g_index + 1 >= cur || (g_hd && g_index + 15 >= cur)))
			s = free_slot_locked(cur);
		if (!s) {
			struct timespec ts;
			clock_gettime(CLOCK_REALTIME, &ts);
			ts.tv_nsec += 4000000L;
			if (ts.tv_nsec >= 1000000000L) {
				ts.tv_sec++;
				ts.tv_nsec -= 1000000000L;
			}
			pthread_cond_timedwait(&g_cv, &g_mv, &ts);
			continue;
		}
		s->index = -2;
		g_busy = true;
		int index = g_index + 1;
		uint32_t serial = g_serial;
		pthread_mutex_unlock(&g_mv);
#ifdef GOW_GPU
		uint64_t t0 = gow_clock_ns();
#endif
		plm_frame_t *f = plm_decode_video(g_plm);
		/* (behind the game, a 1280x720 one's frames are decoded and not shown until it's there again) */
		bool ok = f && (!g_hd || index + 1 >= (int)g_want - 1) && slot_fill(s, f, index, serial);
#ifdef GOW_GPU
		uint64_t dt = gow_clock_ns() - t0;
#endif
		pthread_mutex_lock(&g_mv);
#ifdef GOW_GPU
		if (g_hd && f) {
			g_hd_stat.frames++;
			g_hd_stat.ns += dt;
			g_hd_stat.max_ns = dt > g_hd_stat.max_ns ? dt : g_hd_stat.max_ns;
		}
#endif
		g_busy = false;
		if (f)
			g_index = index;
		else
			g_eof = true; /* the movie's end: wait for a seek or the next movie */
		if (!ok)
			s->index = -1;
		pthread_cond_broadcast(&g_cv);
	}
	return 0;
}

static void decoder_start(void)
{
	static bool started;
	if (started)
		return;
	started = true;
	pthread_t t;
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&t, &attr, decoder_main, 0))
		started = false;
	pthread_attr_destroy(&attr);
}

#ifndef __PPC__
/* the x86 build's conversion: every frame Bink decoded, once, raw */
static FILE *g_dump;
static uint32_t g_dumped, g_gaps, g_dump_w, g_dump_h;
static uint8_t *g_dump_last;
#endif

/* in pt-BR, the movie's dubbed sound if there is one (hle_ngs.c gow_movie_dub_open):
 * ".../exec/_movies/PSP2/gow1/SCEA/A06MP02.bk2" -> ".../pt-BR/movies_dub/gow1/SCEA/A06MP02.gdb" */
static void dub_open(const char *host_path)
{
	extern void gow_movie_dub_open(const char *path);
	extern void gow_movie_dub_close(void);
	char path[300];
	const char *e = strstr(host_path, "exec");
	char sep = e ? e[4] : '/';
	gow_movie_dub_close();
	if (gow_lang() != 1 || !e || !conversion_path(host_path, "pt-BR", path, sizeof path))
		return;
	/* "<root>pt-BR<sep><rest>.mpg" -> "<root>pt-BR<sep>movies_dub<sep><rest>.gdb" */
	size_t root = (size_t)(e - host_path) + 6u;
	char full[320];
	snprintf(full, sizeof full, "%.*smovies_dub%c%s", (int)root, path, sep, path + root);
	char *dot = strrchr(full, '.');
	if (dot)
		strcpy(dot, ".gdb");
	gow_movie_dub_open(full);
}

void gow_movie_open(const char *host_path)
{
#ifdef GOW_GPU
	/* how long the game's thread is held here, by step (the console froze the picture for 250-330 ms at each movie) */
	uint64_t t_start = gow_clock_ns(), t_file = 0, t_planes = 0;
#endif
	dub_open(host_path);
	pthread_mutex_lock(&g_mv);
	stop_locked();
#ifndef __PPC__
	if (getenv("GOW_MOVIE_DUMP")) {
		pthread_mutex_unlock(&g_mv);
		return; /* converting: Bink decodes */
	}
#endif
	char path[300];
	if (conversion_path(host_path, "movies_x360", path, sizeof path)) {
#ifdef GOW_GPU
		char hd[300];
		if (!g_hd_off && conversion_path(host_path, "movies_x360_720p", hd, sizeof hd)) {
			int differ = mf_init();
			static bool said;
			if (!said)
				xsdk_log_write("vita: movie: 1280x720 decoder: %s", mf_vmx ? "VMX" : differ ? "scalar (the VMX kernels "
					"differ here)" : "scalar");
			said = true;
			uint64_t t0 = gow_clock_ns();
			g_plm = ahead_open(hd);
			if (!g_plm)
				g_plm = plm_create_with_filename(hd);
			if (g_plm && (plm_get_width(g_plm) != HD_W || plm_get_height(g_plm) != HD_H)) {
				plm_destroy(g_plm);
				g_plm = 0;
				ahead_close();
			}
			t_file = gow_clock_ns() - t0;
			t0 = gow_clock_ns();
			g_hd = g_plm != 0; /* (before its textures: gxm_gpu.c lets go of those of no movie) */
			for (int k = 0; k < SLOTS && g_plm; ++k)
				if (!(g_hd_at[k] = gxm_gpu_movie_plane(k, &g_hd_pitch))) {
					plm_destroy(g_plm); /* no memory for its frames */
					g_plm = 0;
					ahead_close();
				}
			g_hd = g_plm != 0;
			t_planes = gow_clock_ns() - t0;
			if (g_plm) {
				memset(&g_hd_stat, 0, sizeof g_hd_stat);
				memset(g_black, 0, sizeof g_black);
				strcpy(g_sd_path, path);
				strcpy(path, hd);
			}
		}
#endif
		if (!g_plm)
			g_plm = plm_create_with_filename(path);
		if (g_plm) {
			plm_set_audio_enabled(g_plm, 0);
			plm_set_loop(g_plm, 0);
			g_fps = plm_get_framerate(g_plm);
			g_active = 1;
			++g_serial;
			decoder_start();
			xsdk_log_write("vita: movie %s from its conversion (%ux%u, %.2f fps)", path, (unsigned)plm_get_width(g_plm),
				(unsigned)plm_get_height(g_plm), g_fps);
#ifdef GOW_GPU
			xsdk_log_write("vita: movie: opened in %.1f ms (the file's headers %.1f, the textures %.1f)",
				(double)(gow_clock_ns() - t_start) / 1e6, (double)t_file / 1e6, (double)t_planes / 1e6);
#endif
		}
	}
	pthread_mutex_unlock(&g_mv);
}

#ifndef __PPC__
static void dump_finish_locked(void);
#endif

void gow_movie_close(void)
{
	pthread_mutex_lock(&g_mv);
#ifndef __PPC__
	if (getenv("GOW_MOVIE_DUMP"))
		dump_finish_locked(); /* the game ended the movie before its last frame */
#endif
	stop_locked();
	pthread_mutex_unlock(&g_mv);
}

void gow_movie_do_frame(Cpu *c)
{
	uint32_t hb = c->r[0];
	if (!gow_guest_range_valid(hb, 16u))
		return;
	g_hbink = hb;
	g_want = RD32(hb + HBINK_FRAMENUM);
}

int gow_movie_skip_decode(void) { return g_active; }

/* frame n (from 0) of the conversion: ready from the decoding thread, or decoded on from the last one, or sought to
 * when far from it */
static Slot *frame_locked(int n)
{
	if (n < 0)
		n = 0;
	Slot *s = slot_of_locked(n);
	if (s)
		return s;
#ifdef GOW_GPU
	if (g_hd && g_index >= 0 && n >= g_index && n <= g_index + 15) {
		/* the decoding thread is at it, or about to be: a few ms for it, then the frame before stays */
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_nsec += 12000000L;
		if (ts.tv_nsec >= 1000000000L) {
			ts.tv_sec++;
			ts.tv_nsec -= 1000000000L;
		}
		pthread_cond_broadcast(&g_cv);
		while (!(s = slot_of_locked(n)) && !g_eof && !pthread_cond_timedwait(&g_cv, &g_mv, &ts))
			;
		if (s)
			return s;
		if (!g_eof && ++g_hd_stat.late > HD_LATE_MAX) {
			/* the console can't: this movie's 720x480 conversion from here on, and the next movies' */
			while (g_busy)
				pthread_cond_wait(&g_cv, &g_mv);
			plm_t *sd = plm_create_with_filename(g_sd_path);
			if (sd) {
				uint32_t hbink = g_hbink, want = g_want;
				stop_locked();
				g_hd_off = true;
				plm_set_audio_enabled(sd, 0);
				plm_set_loop(sd, 0);
				g_plm = sd;
				g_fps = plm_get_framerate(sd);
				g_hbink = hbink;
				g_want = want;
				++g_serial;
				g_active = 1;
				xsdk_log_write("vita: movie: 1280x720 is too much here: %s from frame %d on", g_sd_path, n);
			}
		}
		if (g_hd) {
			Slot *best = g_shown >= 0 ? &g_slot[g_shown] : 0;
			for (int k = 0; k < SLOTS; ++k)
				if (g_slot[k].index >= 0 && g_slot[k].index <= n && (!best || g_slot[k].index > best->index))
					best = &g_slot[k];
			return best;
		}
	}
#endif
	while (g_busy)
		pthread_cond_wait(&g_cv, &g_mv);
	if ((s = slot_of_locked(n)))
		return s;
	if (!g_plm)
		return 0;
	/* a movie's first frames: decoded from the start, no seek (pl_mpeg's seek reads the file's end for its duration,
	 * and back: the read ahead emptied twice; the console's log had the first frame of each movie at 500 ms, the
	 * game's slowest moments in God of War "heavy scenes" that were movies starting) */
	if (g_index < 0 ? n > 15 : n < g_index || n > g_index + 15) {
		plm_frame_t *f = plm_seek_frame(g_plm, g_fps > 0 ? n / g_fps : 0, 1);
		if (!f)
			return g_shown >= 0 ? &g_slot[g_shown] : 0;
		g_index = (int)(f->time * g_fps + 0.5);
		g_eof = false;
		for (int k = 0; k < SLOTS; ++k)
			if (k != g_shown)
				g_slot[k].index = -1; /* frames of before the seek */
		if (g_index >= n)
			return (s = free_slot_locked(n)) && slot_fill(s, f, g_index, g_serial) ? s : 0;
	}
	while (g_index < n) {
		plm_frame_t *f = plm_decode_video(g_plm);
		if (!f) {
			g_eof = true;
			break; /* past its end: the last frame stays */
		}
		g_index++;
		if (g_index >= n - 1 && (s = free_slot_locked(n)))
			slot_fill(s, f, g_index, g_serial);
	}
	if ((s = slot_of_locked(n)))
		return s;
	/* the movie's end: its last frame */
	Slot *last = 0;
	for (int k = 0; k < SLOTS; ++k)
		if (g_slot[k].index >= 0 && (!last || g_slot[k].index > last->index))
			last = &g_slot[k];
	return last;
}

#ifdef GOW_GPU
/* a 1280x720 movie leaves the game's own planes alone: black, once, for a draw of them after its end */
static void plane_black(const uint32_t t[4], int value)
{
	uint32_t h = t[2] >> 16, st = (t[3] & 0xFFFFu) ? (t[3] & 0xFFFFu) : ((t[2] & 0xFFFFu) + 7u) & ~7u;
	for (int k = 0; k < 6; ++k) {
		if (g_black[k] == t[0])
			return;
		if (!g_black[k]) {
			g_black[k] = t[0];
			if (st && h && gow_guest_range_valid(t[0], st * h))
				memset(G(t[0]), value, st * h);
			return;
		}
	}
}
#endif

static void put_plane(const uint32_t t[4], const uint8_t *data, uint32_t pw, uint32_t ph)
{
	uint32_t w = t[2] & 0xFFFFu, h = t[2] >> 16, st = (t[3] & 0xFFFFu) ? (t[3] & 0xFFFFu) : (w + 7u) & ~7u;
	if (!w || !h || !gow_guest_range_valid(t[0], st * h))
		return;
	uint32_t cw = w < pw ? w : pw, ch = h < ph ? h : ph;
	for (uint32_t y = 0; y < ch; ++y)
		memcpy(G(t[0] + y * st), data + (size_t)y * pw, cw);
}

#ifndef __PPC__
static void dump_locked(const uint32_t *planes[3])
{
	if (!g_dump) {
		g_dump = fopen(getenv("GOW_MOVIE_DUMP"), "wb");
		if (!g_dump)
			return;
		g_dump_w = planes[0][2] & 0xFFFFu;
		g_dump_h = planes[0][2] >> 16;
		xsdk_log_write("vita: movie dump: %ux%u", (unsigned)g_dump_w, (unsigned)g_dump_h);
	}
	uint32_t want = g_want;
	if (!want || want <= g_dumped)
		return;
	size_t ysz = (size_t)g_dump_w * g_dump_h, csz = ysz / 4u, total = ysz + 2u * csz;
	uint8_t *img = malloc(total);
	/* yuv420p: Y, then Cb (U), then Cr (V); the game's planes are Y, Cr, Cb */
	const uint32_t *order[3] = {planes[0], planes[2], planes[1]};
	size_t off = 0;
	for (int k = 0; k < 3; ++k) {
		const uint32_t *t = order[k];
		uint32_t w = k ? g_dump_w / 2u : g_dump_w, h = k ? g_dump_h / 2u : g_dump_h;
		uint32_t st = (t[3] & 0xFFFFu) ? (t[3] & 0xFFFFu) : ((t[2] & 0xFFFFu) + 7u) & ~7u;
		for (uint32_t y = 0; y < h; ++y, off += w)
			memcpy(img + off, G(t[0] + y * st), w);
	}
	/* frames Bink skipped (it ran late): the one before stands in, so the conversion keeps the movie's time */
	while (g_dump_last && g_dumped + 1u < want) {
		fwrite(g_dump_last, 1, total, g_dump);
		g_dumped++;
		g_gaps++;
	}
	fwrite(img, 1, total, g_dump);
	g_dumped = want;
	if (g_dumped % 100u == 0)
		xsdk_log_write("vita: movie dump: frame %u (%u repeated)", (unsigned)g_dumped, (unsigned)g_gaps);
	free(g_dump_last);
	g_dump_last = img;
	uint32_t frames = g_hbink ? RD32(g_hbink + HBINK_FRAMES) : 0;
	if (frames && g_dumped >= frames)
		dump_finish_locked();
}

/* the conversion ends: up to the movie's last frame (the last one dumped stands in for any the game didn't play) */
static void dump_finish_locked(void)
{
	if (!g_dump || !g_dump_last)
		return;
	uint32_t frames = g_hbink ? RD32(g_hbink + HBINK_FRAMES) : 0;
	size_t total = (size_t)g_dump_w * g_dump_h * 3u / 2u;
	while (g_dumped < frames) {
		fwrite(g_dump_last, 1, total, g_dump);
		g_dumped++;
		g_gaps++;
	}
	fclose(g_dump);
	xsdk_log_write("vita: movie dump done: %u frames, %u repeated", (unsigned)g_dumped, (unsigned)g_gaps);
	exit(0);
}
#endif

void gow_movie_fill(const uint32_t *y, const uint32_t *cr, const uint32_t *cb)
{
#ifndef __PPC__
	if (getenv("GOW_MOVIE_DUMP")) {
		const uint32_t *planes[3] = {y, cr, cb};
		pthread_mutex_lock(&g_mv);
		dump_locked(planes);
		pthread_mutex_unlock(&g_mv);
		return;
	}
#endif
	if (!g_active)
		return;
	pthread_mutex_lock(&g_mv);
	if (g_plm) {
		Slot *f = frame_locked((int)g_want - 1);
		if (f) {
			g_shown = (int)(f - g_slot);
			if (!g_hd) {
				put_plane(y, f->y, f->w, f->h);
				put_plane(cr, f->cr, f->w / 2u, f->h / 2u);
				put_plane(cb, f->cb, f->w / 2u, f->h / 2u);
			}
#ifdef GOW_GPU
			else {
				plane_black(y, 0);
				plane_black(cr, 128);
				plane_black(cb, 128);
			}
#endif
		}
		pthread_cond_broadcast(&g_cv); /* the decoder: the game moved on */
	}
	pthread_mutex_unlock(&g_mv);
}

/* the slot of the 1280x720 frame shown (gxm_gpu_movie_plane's), and the frame's identity; -1 without one */
int gow_movie_hd_slot(uint32_t *id)
{
	if (!g_hd)
		return -1;
	pthread_mutex_lock(&g_mv);
	int k = g_hd && g_shown >= 0 && g_slot[g_shown].index >= 0 ? g_shown : -1;
	if (k >= 0)
		*id = g_slot[k].serial * 0x9E3779B1u ^ (uint32_t)g_slot[k].index;
	pthread_mutex_unlock(&g_mv);
	return k;
}
int gow_movie_hd(void) { return g_hd; }

const uint32_t *gow_movie_packed(uint32_t *id, uint32_t *w, uint32_t *h)
{
	if (!g_active || g_hd)
		return 0;
	pthread_mutex_lock(&g_mv);
	const uint32_t *p = 0;
	if (g_shown >= 0 && g_slot[g_shown].index >= 0) {
		Slot *s = &g_slot[g_shown];
		p = s->argb;
		*id = s->serial * 0x9E3779B1u ^ (uint32_t)s->index;
		*w = s->w;
		*h = s->h;
	}
	pthread_mutex_unlock(&g_mv);
	return p;
}
