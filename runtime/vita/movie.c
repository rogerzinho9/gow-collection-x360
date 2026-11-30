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
 * The x86 test build makes the conversions: with GOW_MOVIE_DUMP set, each frame Bink decoded is written there as raw
 * YUV 4:2:0 (ffmpeg's yuv420p) and the program ends with the movie. */
#include "vita_runtime.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../memory/guest_memory.h"
#include "xsdk/log.h"

#define PL_MPEG_IMPLEMENTATION
#include "../../third_party/pl_mpeg/pl_mpeg.h"

static pthread_mutex_t g_mv = PTHREAD_MUTEX_INITIALIZER;
static plm_t *g_plm;
static plm_frame_t *g_frame;  /* the last frame decoded */
static int g_index = -1;      /* its number, from 0 */
static double g_fps;
static volatile int g_active; /* a conversion is playing: Bink decodes no video */
static volatile uint32_t g_hbink, g_want; /* the movie's HBINK, the frame Bink is at (its FrameNum, from 1) */

/* HBINK (the Bink SDK's structure): Width, Height, Frames, FrameNum, ... */
#define HBINK_FRAMES 8u
#define HBINK_FRAMENUM 12u

/* ".../exec/_movies/PSP2/gow1/SCEA/Semo01.bk2" -> ".../movies_x360/gow1/SCEA/Semo01.mpg" */
static bool conversion_path(const char *bk2, char *out, size_t size)
{
	const char *m = strstr(bk2, "_movies");
	const char *e = m ? strstr(bk2, "exec") : 0;
	const char *rest = m ? strstr(m, "PSP2") : 0;
	if (!m || !e || e > m || !rest)
		return false;
	rest += 5; /* "PSP2" and its separator */
	size_t root = (size_t)(e - bk2);
	size_t n = (size_t)snprintf(out, size, "%.*smovies_x360%c%s", (int)root, bk2, bk2[root + 4], rest);
	if (n >= size || n < 4)
		return false;
	char *dot = strrchr(out, '.');
	if (!dot)
		return false;
	strcpy(dot, ".mpg");
	return true;
}

static void stop_locked(void)
{
	if (g_plm)
		plm_destroy(g_plm);
	g_plm = 0;
	g_frame = 0;
	g_index = -1;
	g_active = 0;
	g_hbink = 0;
	g_want = 0;
}

#ifndef __PPC__
/* the x86 build's conversion: every frame Bink decoded, once, raw */
static FILE *g_dump;
static uint32_t g_dumped, g_gaps, g_dump_w, g_dump_h;
static uint8_t *g_dump_last;
#endif

void gow_movie_open(const char *host_path)
{
	pthread_mutex_lock(&g_mv);
	stop_locked();
#ifndef __PPC__
	if (getenv("GOW_MOVIE_DUMP")) {
		pthread_mutex_unlock(&g_mv);
		return; /* converting: Bink decodes */
	}
#endif
	char path[300];
	if (conversion_path(host_path, path, sizeof path)) {
		g_plm = plm_create_with_filename(path);
		if (g_plm) {
			plm_set_audio_enabled(g_plm, 0);
			plm_set_loop(g_plm, 0);
			g_fps = plm_get_framerate(g_plm);
			g_active = 1;
			xsdk_log_write("vita: movie %s from its conversion (%ux%u, %.2f fps)", path, (unsigned)plm_get_width(g_plm),
				(unsigned)plm_get_height(g_plm), g_fps);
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

/* frame n (from 0) of the conversion: decoded on from the last one, or sought to when far from it */
static plm_frame_t *frame_locked(int n)
{
	if (n < 0)
		n = 0;
	if (g_frame && n == g_index)
		return g_frame;
	if (!g_frame || n < g_index || n > g_index + 15) {
		double t = g_fps > 0 ? n / g_fps : 0;
		g_frame = plm_seek_frame(g_plm, t, 1);
		g_index = g_frame ? (int)(g_frame->time * g_fps + 0.5) : -1;
	}
	while (g_frame ? g_index < n : g_index < 0) {
		plm_frame_t *f = plm_decode_video(g_plm);
		if (!f)
			break; /* past its end: the last frame stays */
		g_frame = f;
		g_index++;
	}
	return g_frame;
}

static void put_plane(const uint32_t t[4], const plm_plane_t *p)
{
	uint32_t w = t[2] & 0xFFFFu, h = t[2] >> 16, st = (t[3] & 0xFFFFu) ? (t[3] & 0xFFFFu) : (w + 7u) & ~7u;
	if (!w || !h || !gow_guest_range_valid(t[0], st * h))
		return;
	uint32_t cw = w < p->width ? w : p->width, ch = h < p->height ? h : p->height;
	for (uint32_t y = 0; y < ch; ++y)
		memcpy(G(t[0] + y * st), p->data + (size_t)y * p->width, cw);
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
		plm_frame_t *f = frame_locked((int)g_want - 1);
		if (f) {
			put_plane(y, &f->y);
			put_plane(cr, &f->cr);
			put_plane(cb, &f->cb);
		}
	}
	pthread_mutex_unlock(&g_mv);
}
