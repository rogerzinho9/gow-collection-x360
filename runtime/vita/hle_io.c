/* Vita HLE: the I/O file manager (SceIofilemgr). app0: is the game's folder, savedata0: a writable one. */
#include "vita_runtime.h"
#include <time.h>

#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "../../memory/guest_memory.h"
#include "../../memory/host_pages.h"
#include "xsdk/log.h"

#define SCE_ERROR_ERRNO_ENOENT 0x80010002u
#define SCE_ERROR_ERRNO_EBADF 0x80010009u
#define SCE_ERROR_ERRNO_EMFILE 0x80010018u
#define SCE_ERROR_ERRNO_EINVAL 0x80010016u

#define SCE_O_WRONLY 0x0002u
#define SCE_O_RDWR 0x0003u
#define SCE_O_APPEND 0x0100u
#define SCE_O_CREAT 0x0200u
#define SCE_O_TRUNC 0x0400u

#define SCE_S_IFDIR 0x1000u
#define SCE_S_IFREG 0x2000u

#if defined(__PPC__) || defined(__powerpc__)
#define SEP '\\'
static char g_app0[256] = "game:";
static char g_save[256] = "game:\\saves"; /* beside the XEX (cache: is the console's scratch partition: emptied at will, and its GOW1 folder never made) */
#else
#define SEP '/'
static char g_app0[256] = ".";
static char g_save[256] = "/tmp";
#endif

void gow_hle_io_set_roots(const char *app0, const char *savedata)
{
	if (app0)
		snprintf(g_app0, sizeof g_app0, "%s", app0);
	if (savedata)
		snprintf(g_save, sizeof g_save, "%s", savedata);
}

typedef struct {
	bool used, dir;
	FILE *file;
	DIR *d;
	char path[300];
	bool video; /* a Bink movie (.bk2) */
	bool ro; /* opened read-only: sceIoPread goes through the read cache below */
	uint8_t *cache; /* sceIoPread's last block read (PREAD_BLOCK bytes from cpos, clen of them there) */
	uint64_t cpos;
	uint32_t clen;
} Fd;
/* the games load their archives with sceIoPread, ~1000 reads of ~26 KB for a God of War II save, each at its own
 * offset: the seek there and back emptied stdio's 64 KiB buffer every time, so each read took 64 KiB from the drive
 * for 26 (twice the data and a trip each from the USB drive). Now a 256 KiB block a file, read once, the reads after
 * it copied from memory */
/* (23 December, the console's log: 1000 reads in 3.1 s even so, ~140 blocks of 256 KiB at ~22 ms each from the USB
 * drive; with 1 MiB blocks 3.7 s, and 11.8 s for 2000 reads where they jumped about: a whole MiB for each. The drive
 * gives ~13 MB/s whatever the size: a block is 1 MiB only where the reads go on from the last one, 128 KiB elsewhere) */
#define PREAD_BLOCK (1024u << 10)
#define PREAD_SMALL (128u << 10)

#define MAX_FDS 64
#define FD_BASE 0x100u
static Fd g_fds[MAX_FDS];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static void guest_string(uint32_t address, char *out, size_t size)
{
	size_t n = 0;
	for (; address && n + 1 < size; ++n) {
		uint8_t ch = RD8(address + (uint32_t)n);
		if (!ch)
			break;
		out[n] = (char)ch;
	}
	out[n] = 0;
}

/* "app0:/System.psarc" -> "<app0 root>/System.psarc" */
static bool host_path_of(const char *p, char *out, size_t size)
{
	const char *rest = 0, *root = 0;
	if (!strncmp(p, "app0:", 5)) {
		root = g_app0;
		rest = p + 5;
	} else if (!strncmp(p, "savedata0:", 10)) {
		root = g_save;
		rest = p + 10;
	} else {
		return false;
	}
	while (*rest == '/' || *rest == '\\')
		rest++;
	size_t n = (size_t)snprintf(out, size, "%s%c%s", root, SEP, rest);
	for (size_t i = strlen(root); i < n && i < size; ++i)
		if (out[i] == '/' || out[i] == '\\')
			out[i] = SEP;
	if (!*rest && n && n < size)
		out[n - 1] = 0; /* the root itself */
	/* another language (gow_lang): the game's archives in it, in pt-BR/ or es/ beside the others when there */
	size_t rl = strlen(rest);
	if (root == g_app0 && gow_lang() && rl > 6 && !strcmp(rest + rl - 6, ".psarc")) {
		char alt[320];
		size_t m = (size_t)snprintf(alt, sizeof alt, "%s%c%s%c%s", root, SEP, gow_lang_code(), SEP, rest);
		for (size_t i = strlen(root); i < m && i < sizeof alt; ++i)
			if (alt[i] == '/' || alt[i] == '\\')
				alt[i] = SEP;
		FILE *f = m < sizeof alt && m < size ? fopen(alt, "rb") : 0;
		if (f) {
			fclose(f);
			memcpy(out, alt, m + 1u);
		}
		static unsigned said;
		if (said++ < 8u)
			xsdk_log_write("vita: language %s: %s %s", gow_lang_code(), rest, f ? "from its folder" : "(none in its folder: the original)");
	}
	return true;
}

static bool host_path(uint32_t guest, char *out, size_t size, char *shown, size_t shown_size)
{
	char p[300];
	guest_string(guest, p, sizeof p);
	snprintf(shown, shown_size, "%s", p);
	return host_path_of(p, out, size);
}

static Fd *fd_get(uint32_t fd)
{
	uint32_t i = fd - FD_BASE;
	return i < MAX_FDS && g_fds[i].used ? &g_fds[i] : 0;
}

/* ---- Bink movies (as the Android port does them) ----
 * Skipping one: the movie's HBINK (the Bink SDK's structure: Width, Height, Frames, FrameNum, LastFrameNum, ...) is
 * found in guest memory by the sizes and frame count its file's header gives, and Frames set to FrameNum + 1: the
 * game sees the last frame and closes the movie as it does at its end. (Failing the file's reads froze Bink.) The
 * search runs on a thread of its own (it reads the whole heap) and keeps where it found the structure.
 * skip_videos.txt beside the game's files: every movie reads as missing, and the game goes on without them. */
static volatile uint32_t g_video_open, g_video_w, g_video_h, g_video_frames, g_video_gen;
static uint32_t g_hbink, g_hbink_gen;
static volatile bool g_skip_busy;

static bool is_video_path(const char *p)
{
	size_t n = strlen(p);
	return n > 4 && (p[n - 4] == '.') && (p[n - 3] | 32) == 'b' && (p[n - 2] | 32) == 'k' && p[n - 1] == '2';
}

static bool skip_all_videos(void)
{
	static int known = -1;
	if (known < 0) {
		char p[300];
		struct stat st;
		snprintf(p, sizeof p, "%s%cskip_videos.txt", g_app0, SEP);
		known = stat(p, &st) == 0;
		if (known)
			xsdk_log_write("vita: skip_videos.txt: the movies are left out");
	}
	return known == 1;
}

/* a file beside the game's files: its host path in out (false: too long) */
bool gow_hle_app0_path(const char *name, char *out, unsigned n)
{
	return (unsigned)snprintf(out, n, "%s%c%s", g_app0, SEP, name) < n;
}

/* a small text file beside the game's files (diagnostics): its first n - 1 bytes in out, false when it is not there */
bool gow_hle_app0_text(const char *name, char *out, unsigned n)
{
	char p[300];
	snprintf(p, sizeof p, "%s%c%s", g_app0, SEP, name);
	FILE *f = fopen(p, "rb");
	if (!f)
		return false;
	size_t k = fread(out, 1, n - 1u, f);
	fclose(f);
	out[k] = 0;
	return true;
}

static bool hbink_at(uint32_t a)
{
	if (!gow_guest_range_valid(a, 20))
		return false;
	return RD32(a) == g_video_w && RD32(a + 4) == g_video_h && RD32(a + 8) == g_video_frames &&
		RD32(a + 12) <= g_video_frames && RD32(a + 16) <= g_video_frames;
}

static uint32_t hbink_find(void)
{
	uint32_t top = GOW_GUEST_HEAP_BASE + gow_guest_heap_used();
	uint32_t w = g_video_w;
	/* (17 December, the console: Back on IsleKickDoor read every page of the reserved heap, each first touch was given
	 * RAM, the title's memory ran out and the read of 1FFD0000 crashed the game) only the 64 KiB pieces the game
	 * has touched: an untouched one holds no movie and isn't given RAM by this */
	for (uint32_t slice = GOW_GUEST_HEAP_BASE; slice < top; slice += GOW_HOST_COMMIT_GRANULE) {
		uint32_t end = slice + GOW_HOST_COMMIT_GRANULE < top ? slice + GOW_HOST_COMMIT_GRANULE : top;
		if (!gow_guest_range_valid(slice, end - slice) || !gow_host_resident(G(slice)))
			continue;
		const uint8_t *p = G(slice);
		for (uint32_t o = 0; o + 20u <= end - slice; o += 4) {
			uint32_t v;
			memcpy(&v, p + o, 4);
			if (GOW_LE32(v) == w && hbink_at(slice + o))
				return slice + o;
		}
	}
	return 0;
}

static void *skip_main(void *arg)
{
	(void)arg;
	uint32_t gen = g_video_gen;
	for (int tries = 0; tries < 30 && g_video_open && gen == g_video_gen; ++tries) {
		uint32_t at = g_hbink_gen == gen && hbink_at(g_hbink) ? g_hbink : hbink_find();
		if (at) {
			g_hbink = at;
			g_hbink_gen = gen;
			uint32_t now = RD32(at + 12), cut = now + 1u < g_video_frames ? now + 1u : g_video_frames;
			WR32(at + 8, cut);
			xsdk_log_write("vita: movie skipped (HBINK at 0x%08X: frame %u of %u)", (unsigned)at, (unsigned)now,
				(unsigned)g_video_frames);
			break;
		}
		struct timespec ts = {0, 150000000L};
		nanosleep(&ts, 0); /* not made yet (pressed as it opened): again a little later */
	}
	g_skip_busy = false;
	return 0;
}

/* the player skips the movie playing (Back on the pad); nothing without one */
void gow_hle_video_skip(void)
{
	if (!g_video_open || g_skip_busy)
		return;
	g_skip_busy = true;
	pthread_t t;
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&t, &attr, skip_main, 0))
		g_skip_busy = false;
	pthread_attr_destroy(&attr);
}

/* sceIoOpen(path, flags, mode) */
static void h_open(Cpu *c)
{
	char path[300], shown[300];
	if (!host_path(A0, path, sizeof path, shown, sizeof shown)) {
		xsdk_log_write("vita: sceIoOpen(%s): unknown device", shown);
		RET(SCE_ERROR_ERRNO_ENOENT);
		return;
	}
	if (is_video_path(shown) && skip_all_videos()) {
		xsdk_log_write("vita: movie left out: %s", shown);
		RET(SCE_ERROR_ERRNO_ENOENT);
		return;
	}
#ifndef __PPC__
	/* the x86 build converting a movie (runtime/vita/movie.c): the game's first movie is the one asked for */
	static bool redirected;
	if (is_video_path(shown) && getenv("GOW_MOVIE_REDIRECT") && !redirected) {
		redirected = true;
		snprintf(path, sizeof path, "%s%cexec%c_movies%cPSP2%c%s", g_app0, SEP, SEP, SEP, SEP, getenv("GOW_MOVIE_REDIRECT"));
		for (char *q = path + strlen(g_app0); *q; ++q)
			if (*q == '/' || *q == '\\')
				*q = SEP;
	}
#endif
	uint32_t flags = A1;
	const char *mode = "rb";
	if ((flags & SCE_O_RDWR) == SCE_O_RDWR)
		mode = (flags & SCE_O_TRUNC) || (flags & SCE_O_CREAT) ? "w+b" : "r+b";
	else if (flags & SCE_O_WRONLY)
		mode = (flags & SCE_O_APPEND) ? "ab" : "wb";
	FILE *f = fopen(path, mode);
	if (!f && (flags & SCE_O_CREAT) && !strcmp(mode, "r+b"))
		f = fopen(path, "w+b");
	if (f && !strcmp(mode, "rb"))
		/* 64 KiB a read (newlib's default is a page or less): the games read their archives in small pieces, each one
		 * a trip to the USB drive or the hard disk */
		setvbuf(f, 0, _IOFBF, 64u << 10);
	if (!f) {
		xsdk_log_write("vita: sceIoOpen(%s, 0x%X) -> not found (%s)", shown, (unsigned)flags, path);
		RET(SCE_ERROR_ERRNO_ENOENT);
		return;
	}
	pthread_mutex_lock(&g_lock);
	int i = 0;
	while (i < MAX_FDS && g_fds[i].used)
		i++;
	if (i == MAX_FDS) {
		pthread_mutex_unlock(&g_lock);
		fclose(f);
		RET(SCE_ERROR_ERRNO_EMFILE);
		return;
	}
	g_fds[i] = (Fd){.used = true, .file = f, .ro = !strcmp(mode, "rb")};
	snprintf(g_fds[i].path, sizeof g_fds[i].path, "%s", shown);
	if (is_video_path(shown)) {
		/* the Bink 2 header: frames at +8, width at +20, height at +24 (little-endian) */
		uint8_t hd[28];
		if (fread(hd, 1, sizeof hd, f) == sizeof hd) {
			g_video_frames = (uint32_t)hd[8] | hd[9] << 8 | hd[10] << 16 | (uint32_t)hd[11] << 24;
			g_video_w = (uint32_t)hd[20] | hd[21] << 8 | hd[22] << 16 | (uint32_t)hd[23] << 24;
			g_video_h = (uint32_t)hd[24] | hd[25] << 8 | hd[26] << 16 | (uint32_t)hd[27] << 24;
		}
		fseek(f, 0, SEEK_SET);
		g_fds[i].video = true;
		gow_movie_open(path);
		g_video_open++;
		g_video_gen++;
	}
	pthread_mutex_unlock(&g_lock);
	xsdk_log_write("vita: sceIoOpen(%s, 0x%X) -> fd 0x%X", shown, (unsigned)flags, (unsigned)(FD_BASE + (uint32_t)i));
	RET(FD_BASE + (uint32_t)i);
}

static void h_close(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	Fd *f = fd_get(A0);
	if (f) {
		if (f->video && g_video_open)
			g_video_open--;
		if (f->video)
			gow_movie_close();
		if (f->file)
			fclose(f->file);
		free(f->cache);
		f->cache = 0;
		if (f->d)
			closedir(f->d);
		f->used = false;
	}
	pthread_mutex_unlock(&g_lock);
	RET(f ? 0 : SCE_ERROR_ERRNO_EBADF);
}

/* the reads' cost, said every 1000 reads (the user: "make the game load faster") */
static struct { uint64_t n, bytes, ns, hits; uint64_t sized[4]; } g_rd;
static void read_count(uint32_t size, uint64_t t0, bool hit)
{
	uint64_t n = __atomic_add_fetch(&g_rd.n, 1, __ATOMIC_RELAXED);
	__atomic_add_fetch(&g_rd.bytes, size, __ATOMIC_RELAXED);
	__atomic_add_fetch(&g_rd.ns, gow_hle_now_us() * 1000u - t0, __ATOMIC_RELAXED);
	if (hit)
		__atomic_add_fetch(&g_rd.hits, 1, __ATOMIC_RELAXED);
	__atomic_add_fetch(&g_rd.sized[size <= 4096u ? 0 : size <= 65536u ? 1 : size <= 1048576u ? 2 : 3], 1, __ATOMIC_RELAXED);
	if (n % 1000u == 0u)
		xsdk_log_write("vita: io: %llu reads, %.1f MB, %.0f ms reading in all (%llu from the read cache; up to 4 KB %llu, "
			"64 KB %llu, 1 MB %llu, more %llu)", (unsigned long long)n, (double)g_rd.bytes / 1048576., (double)g_rd.ns * 1e-6,
			(unsigned long long)g_rd.hits, (unsigned long long)g_rd.sized[0], (unsigned long long)g_rd.sized[1],
			(unsigned long long)g_rd.sized[2], (unsigned long long)g_rd.sized[3]);
}

static void h_read(Cpu *c)
{
	Fd *f = fd_get(A0);
	if (!f || !f->file) {
		if (A0 < FD_BASE) { /* stdin and friends: nothing to read */
			RET(0);
			return;
		}
		RET(SCE_ERROR_ERRNO_EBADF);
		return;
	}
	void *dst = gow_guest_host_ptr(A1, A2);
	if (A2 && !dst)
		gow_vita_stop("sceIoRead into 0x%08X +%u outside guest memory", (unsigned)A1, (unsigned)A2);
	/* a FIOS thread keeps its turn (hle_thread.c) through a read: one that gave it back here while holding SceFiosChunk
	 * let another take a SceFiosScheduler and wait for the chunk, and the first then waited for that scheduler (the
	 * collection menu stopped before its first frame). A read ends by itself; no other thread has to run for it. */
	uint64_t t0 = gow_hle_now_us() * 1000u;
	size_t got = A2 ? fread(dst, 1, A2, f->file) : 0;
	read_count(A2, t0, false);
	RET(got);
}

static void h_write_file(Cpu *c)
{
	Fd *f = fd_get(A0);
	if (!f || !f->file) {
		RET(SCE_ERROR_ERRNO_EBADF);
		return;
	}
	const void *src = gow_guest_host_ptr(A1, A2);
	RET(A2 && src ? fwrite(src, 1, A2, f->file) : 0);
}

/* sceIoLseek(fd, int64 offset (r2:r3), whence on the stack) -> int64 */
static void h_lseek(Cpu *c)
{
	Fd *f = fd_get(A0);
	int64_t offset = (int64_t)((uint64_t)A2 | (uint64_t)A3 << 32);
	uint32_t whence = SARG(0);
	if (!f || !f->file) {
		c->r[0] = SCE_ERROR_ERRNO_EBADF;
		c->r[1] = 0xFFFFFFFFu;
		return;
	}
	if (fseeko(f->file, (off_t)offset, whence == 1 ? SEEK_CUR : whence == 2 ? SEEK_END : SEEK_SET)) {
		c->r[0] = SCE_ERROR_ERRNO_EINVAL;
		c->r[1] = 0xFFFFFFFFu;
		return;
	}
	uint64_t pos = (uint64_t)ftello(f->file);
	c->r[0] = (uint32_t)pos;
	c->r[1] = (uint32_t)(pos >> 32);
}

/* sceIoPread(fd, buf, size, int64 offset on the stack, 8-aligned) */
static void h_pread(Cpu *c)
{
	Fd *f = fd_get(A0);
	if (!f || !f->file) {
		RET(SCE_ERROR_ERRNO_EBADF);
		return;
	}
	uint64_t offset = RD64(c->r[13]);
	void *dst = gow_guest_host_ptr(A1, A2);
	if (A2 && !dst)
		gow_vita_stop("sceIoPread into 0x%08X +%u outside guest memory", (unsigned)A1, (unsigned)A2);
	uint64_t t0 = gow_hle_now_us() * 1000u;
#ifdef IO_TRACE
	fprintf(stderr, "IOT %d %llu %u\n", (int)(f - g_fds), (unsigned long long)offset, (unsigned)A2);
#endif
	pthread_mutex_lock(&g_lock);
	if (f->ro && A2 && A2 <= PREAD_SMALL / 2u) {
		if (!f->cache)
			f->cache = (uint8_t *)malloc(PREAD_BLOCK);
		bool hit = f->cache && offset >= f->cpos && offset + A2 <= f->cpos + f->clen;
		if (f->cache && !hit) {
			uint64_t start;
			/* (the games' reads go on a little before the last one's end, at 512-byte steps) */
			bool goes_on = f->clen && offset >= f->cpos && offset <= f->cpos + f->clen + PREAD_SMALL;
			uint32_t want = goes_on ? PREAD_BLOCK : PREAD_SMALL;
			start = offset & ~(uint64_t)511;
			if (offset + A2 > start + want)
				start = offset;
			off_t saved = ftello(f->file);
			f->clen = 0;
			if (!fseeko(f->file, (off_t)start, SEEK_SET))
				f->clen = (uint32_t)fread(f->cache, 1, want, f->file);
			f->cpos = start;
			fseeko(f->file, saved, SEEK_SET);
		}
		if (f->cache) {
			size_t n = 0;
			if (offset >= f->cpos && offset < f->cpos + f->clen) {
				uint64_t left = f->cpos + f->clen - offset;
				n = A2 < left ? A2 : (size_t)left;
				memcpy(dst, f->cache + (offset - f->cpos), n);
			}
			pthread_mutex_unlock(&g_lock);
			read_count(A2, t0, hit);
			RET(n);
			return;
		}
	}
	off_t saved = ftello(f->file);
	fseeko(f->file, (off_t)offset, SEEK_SET);
	size_t n = A2 ? fread(dst, 1, A2, f->file) : 0; /* (the turn kept: see sceIoRead) */
	fseeko(f->file, saved, SEEK_SET);
	pthread_mutex_unlock(&g_lock);
	read_count(A2, t0, false);
	RET(n);
}

static void h_pwrite(Cpu *c)
{
	Fd *f = fd_get(A0);
	if (!f || !f->file) {
		RET(SCE_ERROR_ERRNO_EBADF);
		return;
	}
	uint64_t offset = RD64(c->r[13]);
	const void *src = gow_guest_host_ptr(A1, A2);
	pthread_mutex_lock(&g_lock);
	off_t saved = ftello(f->file);
	fseeko(f->file, (off_t)offset, SEEK_SET);
	size_t n = A2 && src ? fwrite(src, 1, A2, f->file) : 0;
	fseeko(f->file, saved, SEEK_SET);
	pthread_mutex_unlock(&g_lock);
	RET(n);
}

/* SceIoStat: mode, attr, int64 size (+8), three SceDateTime (+16, +32, +48), private[6] (+64): 88 bytes */
static void put_date(uint32_t a, time_t t)
{
	struct tm tm;
	if (!gmtime_r(&t, &tm))
		return;
	const int f[6] = {tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec};
	for (uint32_t i = 0; i < 6u; ++i)
		WR16(a + 2u * i, (uint16_t)f[i]);
	WR32(a + 12, 0);
}

static void fill_stat(uint32_t st, bool dir, uint64_t size)
{
	for (uint32_t i = 0; i < 88; i += 4)
		WR32(st + i, 0);
	WR32(st, (dir ? SCE_S_IFDIR : SCE_S_IFREG) | 0x01FFu);
	WR32(st + 4, dir ? 0x10u : 0x20u);
	WR64(st + 8, size);
	for (uint32_t t = 16; t < 64; t += 16) {
		WR16(st + t, 2014); /* year */
		WR16(st + t + 2, 2);
		WR16(st + t + 4, 19);
	}
}

static void h_getstat(Cpu *c)
{
	char path[300], shown[300];
	struct stat s;
	if (!host_path(A0, path, sizeof path, shown, sizeof shown) || stat(path, &s) ||
		(is_video_path(shown) && skip_all_videos())) {
		RET(SCE_ERROR_ERRNO_ENOENT);
		return;
	}
	fill_stat(A1, S_ISDIR(s.st_mode), (uint64_t)s.st_size);
	if (!strncmp(shown, "savedata0:", 10)) /* the load menu shows this date (UTC; the game makes it local) */
		for (uint32_t t = 16; t < 64; t += 16)
			put_date(A1 + t, s.st_mtime);
	RET(0);
}

static void h_getstat_by_fd(Cpu *c)
{
	Fd *f = fd_get(A0);
	if (!f || !f->file) {
		RET(SCE_ERROR_ERRNO_EBADF);
		return;
	}
	off_t saved = ftello(f->file);
	fseeko(f->file, 0, SEEK_END);
	uint64_t size = (uint64_t)ftello(f->file);
	fseeko(f->file, saved, SEEK_SET);
	fill_stat(A1, false, size);
	RET(0);
}

static void h_dopen(Cpu *c)
{
	char path[300], shown[300];
	if (!host_path(A0, path, sizeof path, shown, sizeof shown)) {
		RET(SCE_ERROR_ERRNO_ENOENT);
		return;
	}
	DIR *d = opendir(path);
	if (!d) {
		xsdk_log_write("vita: sceIoDopen(%s) -> not found", shown);
		RET(SCE_ERROR_ERRNO_ENOENT);
		return;
	}
	pthread_mutex_lock(&g_lock);
	int i = 0;
	while (i < MAX_FDS && g_fds[i].used)
		i++;
	if (i == MAX_FDS) {
		pthread_mutex_unlock(&g_lock);
		closedir(d);
		RET(SCE_ERROR_ERRNO_EMFILE);
		return;
	}
	g_fds[i] = (Fd){.used = true, .dir = true, .d = d};
	snprintf(g_fds[i].path, sizeof g_fds[i].path, "%s", path);
	pthread_mutex_unlock(&g_lock);
	RET(FD_BASE + (uint32_t)i);
}

/* sceIoDread(fd, SceIoDirent *): stat (88 bytes), name[256] at +88; returns 1 per entry, 0 at the end */
static void h_dread(Cpu *c)
{
	Fd *f = fd_get(A0);
	if (!f || !f->d) {
		RET(SCE_ERROR_ERRNO_EBADF);
		return;
	}
	struct dirent *e;
	do
		e = readdir(f->d);
	while (e && (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")));
	if (!e) {
		RET(0);
		return;
	}
	char full[600];
	snprintf(full, sizeof full, "%s%c%s", f->path, SEP, e->d_name);
	struct stat s;
	bool dir = !stat(full, &s) && S_ISDIR(s.st_mode);
	fill_stat(A1, dir, dir ? 0 : (uint64_t)s.st_size);
	size_t n = strlen(e->d_name);
	for (size_t i = 0; i < 255 && i <= n; ++i)
		WR8(A1 + 88u + (uint32_t)i, i < n ? (uint8_t)e->d_name[i] : 0);
	RET(1);
}

static void h_ok(Cpu *c)
{
	RET(0);
}

static void h_mkdir(Cpu *c)
{
	char path[300], shown[300];
	if (host_path(A0, path, sizeof path, shown, sizeof shown))
		mkdir(path, 0777);
	RET(0);
}

/* ---- AppUtil save data: the game's saves through sceAppUtilSaveDataDataSave, read back with sceIoOpen ----
 * Answered 0 and written nowhere before: nothing the game saved was there at the next start */
static void make_parents(const char *path)
{
	char d[300];
	snprintf(d, sizeof d, "%s", path);
	size_t root = strlen(g_save);
	for (size_t i = root + 1; d[i]; ++i)
		if (d[i] == SEP) {
			d[i] = 0;
			mkdir(d, 0777);
			d[i] = SEP;
		}
}

static bool save_path(uint32_t guest, char *out, size_t size, char *shown, size_t shown_size)
{
	char p[300], q[320];
	guest_string(guest, p, sizeof p);
	if (strncmp(p, "savedata0:", 10))
		snprintf(q, sizeof q, "savedata0:/%s", p);
	else
		snprintf(q, sizeof q, "%s", p);
	snprintf(shown, shown_size, "%.290s", q);
	return host_path_of(q, out, size);
}

static bool g_saving;
bool gow_hle_saving(void) { return __atomic_load_n(&g_saving, __ATOMIC_SEQ_CST); }

/* sceAppUtilSaveDataDataSave(SceAppUtilSaveDataFileSlot *, SceAppUtilSaveDataFile *, count, mount point *, required
 * KB *): each file {path, buffer, size, (pad), s64 offset, mode, progress delta, reserved[32]} (64 bytes); mode 2 a
 * folder, else the bytes written at the offset (bit 0: the file cut to them first) */
static void h_savedata_save(Cpu *c)
{
	uint32_t files = A1, n = A2, need = SARG(0);
	mkdir(g_save, 0777);
	int err = 0;
	__atomic_store_n(&g_saving, true, __ATOMIC_SEQ_CST);
	for (uint32_t i = 0; files && i < n && i < 64u; ++i) {
		uint32_t f = files + 64u * i, buf = RD32(f + 4), size = RD32(f + 8), mode = RD32(f + 24);
		uint64_t off = RD64(f + 16);
		char path[300], shown[300];
		if (!save_path(RD32(f), path, sizeof path, shown, sizeof shown)) {
			err++;
			continue;
		}
		make_parents(path);
		if (mode == 2u) {
			mkdir(path, 0777);
			continue;
		}
		FILE *fp = (mode & 1u) ? 0 : fopen(path, "r+b");
		if (!fp)
			fp = fopen(path, "wb");
		bool ok = fp != 0;
		if (ok && off)
			ok = fseek(fp, (long)off, SEEK_SET) == 0;
		if (ok && size && buf) {
			const void *h = gow_guest_host_ptr(buf, size);
			if (h)
				ok = fwrite(h, 1, size, fp) == size;
			else
				for (uint32_t k = 0; k < size && ok; ++k)
					ok = fputc(RD8(buf + k), fp) != EOF;
		}
		if (fp)
			ok = fclose(fp) == 0 && ok;
		static unsigned said;
		if (said++ < 40u || !ok)
			xsdk_log_write("vita: save: %s, %u bytes at %u -> %s (%s)", shown, (unsigned)size, (unsigned)off, path,
				ok ? "written" : "FAILED");
		err += !ok;
	}
	__atomic_store_n(&g_saving, false, __ATOMIC_SEQ_CST);
	if (need)
		WR32(need, 0);
	RET(err ? 0x80100800u /* SCE_APPUTIL_ERROR_PARAMETER: a general failure */ : 0u);
}

/* sceAppUtilSaveDataDataRemove(slot *, SceAppUtilSaveDataRemoveItem {path, mode, reserved[36]} *, count, mount *) */
static void h_savedata_remove(Cpu *c)
{
	for (uint32_t i = 0; A1 && i < A2 && i < 64u; ++i) {
		char path[300], shown[300];
		if (save_path(RD32(A1 + 44u * i), path, sizeof path, shown, sizeof shown)) {
			remove(path);
			xsdk_log_write("vita: save removed: %s", shown);
		}
	}
	RET(0);
}

/* sceAppUtilSaveDataSlotGetParam(slot, SceAppUtilSaveDataSlotParam *, mount *): after a save or a load, the game takes
 * the save's date from it (modifiedTime, +0x30C): the newest file's of this game's saves. Nothing was filled before */
static void h_savedata_slot_param(Cpu *c)
{
	char dir[300];
	snprintf(dir, sizeof dir, "%.250s%c%s", g_save, SEP, !strcmp(gow_vita_program(), "gow2") ? "GOW2" : "GOW1");
	time_t newest = 0;
	for (int i = 0; i < 10; ++i) {
		char path[340];
		struct stat s;
		snprintf(path, sizeof path, "%s%cDATA%02d.BIN", dir, SEP, i);
		if (!stat(path, &s) && s.st_mtime > newest)
			newest = s.st_mtime;
	}
	if (A1) {
		WR32(A1, 0); /* (status: whole) */
		put_date(A1 + 0x30Cu, newest ? newest : time(0));
	}
	RET(0);
}

static void h_remove(Cpu *c)
{
	char path[300], shown[300];
	RET(host_path(A0, path, sizeof path, shown, sizeof shown) && !remove(path) ? 0 : SCE_ERROR_ERRNO_ENOENT);
}

const GowHleEntry gow_hle_io[] = {
	{"sceIoOpen", h_open},
	{"sceIoClose", h_close},
	{"sceIoRead", h_read},
	{"sceIoLseek", h_lseek},
	{"sceIoPread", h_pread},
	{"sceIoPwrite", h_pwrite},
	{"sceIoGetstat", h_getstat},
	{"sceIoGetstatByFd", h_getstat_by_fd},
	{"sceIoDopen", h_dopen},
	{"sceIoDread", h_dread},
	{"sceIoDclose", h_close},
	{"sceIoMkdir", h_mkdir},
	{"sceAppUtilSaveDataDataSave", h_savedata_save},
	{"sceAppUtilSaveDataDataRemove", h_savedata_remove},
	{"sceAppUtilSaveDataSlotGetParam", h_savedata_slot_param},
	{"sceIoRemove", h_remove},
	{"sceIoSync", h_ok},
	{"sceIoSyncByFd", h_ok},
	{"sceIoChstat", h_ok},
	{0, 0},
};

/* sceIoWrite is shared with standard output (hle_thread.c): files go here */
bool gow_hle_io_write_file(Cpu *c)
{
	if (!fd_get(A0))
		return false;
	h_write_file(c);
	return true;
}
