/* Vita HLE: semaphores, event flags, controller, touch, motion, display, AppUtil, Sysmodule, RTC, thread queries. */
#ifdef GOW_GPU
#include "../../graphics/xenos/gxm_gpu.h"
#endif
#include "vita_runtime.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../../memory/guest_memory.h"
#include "xsdk/log.h"

#if defined(__PPC__) || defined(__powerpc__)
#include "xsdk/thread.h"
#if __has_include("xsdk/system.h")
#include "xsdk/system.h"
#define GOW_HAVE_SYSTEM_LANGUAGE 1
#endif
#endif

#define SCE_KERNEL_ERROR_UNKNOWN_UID 0x80020001u
#define SCE_KERNEL_ERROR_WAIT_TIMEOUT 0x80028005u
#define SCE_KERNEL_ERROR_EVF_COND 0x8002802Eu

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
/* ---- semaphores and event flags: one table, one lock, a condition for each ----
 * (20 December) One condition for all of them woke every thread waiting for any semaphore or flag at each signal (the
 * sound's, the files', the particles' ...): each woke, found nothing for it and slept again, a system call and a
 * thread switch on the game's cores each time, several times a frame (the main thread's "Render Done" alone, twice).
 * Now a signal wakes only the threads waiting for that one. */
typedef struct {
	bool used, is_flag;
	uint32_t uid;
	char name[32];
	int32_t count, max;   /* semaphore */
	uint32_t bits;        /* event flag */
	char by[16];          /* the thread that last set or signalled it */
} Sync;

#define MAX_SYNCS 256
static Sync g_syncs[MAX_SYNCS];
static pthread_cond_t g_sync_cond[MAX_SYNCS] = {[0 ... MAX_SYNCS - 1] = PTHREAD_COND_INITIALIZER}; /* (not in Sync:
	sync_new clears that) */
static void sync_changed(const Sync *s) { pthread_cond_broadcast(&g_sync_cond[s - g_syncs]); }
static uint32_t g_next_uid = 0x40020001u;

static void guest_name(uint32_t address, char *out, size_t size)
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

static Sync *sync_new(bool is_flag, uint32_t name)
{
	for (int i = 0; i < MAX_SYNCS; ++i)
		if (!g_syncs[i].used) {
			Sync *s = &g_syncs[i];
			memset(s, 0, sizeof *s);
			s->used = true;
			s->is_flag = is_flag;
			s->uid = g_next_uid;
			g_next_uid += 2;
			guest_name(name, s->name, sizeof s->name);
			return s;
		}
	gow_vita_stop("out of semaphores/event flags");
}

/* whom the main thread waits for: its time blocked on each semaphore or event flag, by the thread that let it go on
 * (under g_lock). Logged every ~5 s, to know what holds the frames back besides its own work */
const char *gow_hle_thread_name(void);
uint64_t gow_hle_now_us(void);
static struct {
	char name[32], by[16];
	uint64_t us;
	uint32_t n;
} g_main_waits[12];

static bool on_main(void)
{
	static __thread int t_main = -1;
	if (t_main < 0)
		t_main = !strcmp(gow_hle_thread_name(), "main");
	return t_main > 0;
}

static void main_waited(const Sync *s, uint64_t since_us)
{
	uint64_t us = gow_hle_now_us() - since_us;
	for (size_t i = 0; i < sizeof g_main_waits / sizeof g_main_waits[0]; ++i) {
		if (g_main_waits[i].n && (strcmp(g_main_waits[i].name, s->name) || strcmp(g_main_waits[i].by, s->by)))
			continue;
		if (!g_main_waits[i].n) {
			memcpy(g_main_waits[i].name, s->name, sizeof s->name);
			memcpy(g_main_waits[i].by, s->by, sizeof s->by);
		}
		g_main_waits[i].us += us;
		g_main_waits[i].n++;
		return;
	}
}

static void set_by(Sync *s)
{
	snprintf(s->by, sizeof s->by, "%s", gow_hle_thread_name());
}

/* once a frame, from Render */
void gow_hle_log_main_waits(uint64_t now)
{
	static uint64_t said;
	static uint32_t frames;
	++frames;
	if (now - said < 5000000u)
		return;
	char line[512];
	int at = 0;
	pthread_mutex_lock(&g_lock);
	for (size_t i = 0; i < sizeof g_main_waits / sizeof g_main_waits[0] && g_main_waits[i].n; ++i)
		if (g_main_waits[i].us / frames >= 100u && at < (int)sizeof line - 90)
			at += snprintf(line + at, sizeof line - (size_t)at, " %s by %s %.1f ms (%.1f times)", g_main_waits[i].name,
				g_main_waits[i].by[0] ? g_main_waits[i].by : "nobody", (double)g_main_waits[i].us / 1e3 / frames,
				(double)g_main_waits[i].n / frames);
	memset(g_main_waits, 0, sizeof g_main_waits);
	pthread_mutex_unlock(&g_lock);
	if (at && said)
		xsdk_log_write("gow: main thread waits per frame:%s", line);
	said = now;
	frames = 0;
}

static Sync *sync_get(uint32_t uid, bool is_flag)
{
	for (int i = 0; i < MAX_SYNCS; ++i)
		if (g_syncs[i].used && g_syncs[i].uid == uid && g_syncs[i].is_flag == is_flag)
			return &g_syncs[i];
	return 0;
}

static bool wait_until(const Sync *s, struct timespec *deadline)
{
	pthread_cond_t *changed = &g_sync_cond[s - g_syncs];
	/* the FIOS turn given back while g_lock is still held (letting g_lock go first lost the signals that came in between:
	 * on the console, the game stopped waiting for a semaphore already posted); taken again only once g_lock is let
	 * go, never while holding it. The caller checks its condition again after. */
	gow_hle_block_begin();
	bool ok = true;
	if (!deadline)
		pthread_cond_wait(changed, &g_lock);
	else
		ok = pthread_cond_timedwait(changed, &g_lock, deadline) == 0;
	pthread_mutex_unlock(&g_lock);
	gow_hle_block_end();
	pthread_mutex_lock(&g_lock);
	return ok;
}

static struct timespec *deadline_from(uint32_t timeout_ptr, struct timespec *ts)
{
	if (!timeout_ptr)
		return 0;
	uint32_t us = RD32(timeout_ptr);
	clock_gettime(CLOCK_REALTIME, ts);
	ts->tv_sec += us / 1000000u;
	ts->tv_nsec += (long)(us % 1000000u) * 1000;
	if (ts->tv_nsec >= 1000000000L) {
		ts->tv_sec++;
		ts->tv_nsec -= 1000000000L;
	}
	return ts;
}

/* sceKernelCreateSema(name, attr, init, max, opt) */
static void h_create_sema(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	Sync *s = sync_new(false, A0);
	s->count = (int32_t)A2;
	s->max = (int32_t)A3;
	uint32_t uid = s->uid;
	pthread_mutex_unlock(&g_lock);
	RET(uid);
}

/* sceKernelWaitSema(uid, need, timeout*) */
static void h_wait_sema(Cpu *c)
{
	struct timespec ts, *dl = deadline_from(A2, &ts);
	int32_t need = (int32_t)(A1 ? A1 : 1u);
	pthread_mutex_lock(&g_lock);
	Sync *s = sync_get(A0, false);
	uint32_t r = 0;
	uint64_t since = s && s->count < need && on_main() ? gow_hle_now_us() : 0;
	while (s && s->count < need) {
		if (!wait_until(s, dl)) {
			r = SCE_KERNEL_ERROR_WAIT_TIMEOUT;
			break;
		}
		s = sync_get(A0, false);
	}
	if (!s)
		r = SCE_KERNEL_ERROR_UNKNOWN_UID;
	else if (!r)
		s->count -= need;
	if (s && since)
		main_waited(s, since);
	pthread_mutex_unlock(&g_lock);
	RET(r);
}

static void h_signal_sema(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	Sync *s = sync_get(A0, false);
	if (s) {
		set_by(s);
		s->count += (int32_t)A1;
		if (s->max > 0 && s->count > s->max)
			s->count = s->max;
		sync_changed(s);
	}
	pthread_mutex_unlock(&g_lock);
	RET(s ? 0 : SCE_KERNEL_ERROR_UNKNOWN_UID);
}

static void h_delete_sync(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	for (int i = 0; i < MAX_SYNCS; ++i)
		if (g_syncs[i].used && g_syncs[i].uid == A0) {
			g_syncs[i].used = false;
			sync_changed(&g_syncs[i]); /* (its waiters find it gone) */
		}
	pthread_mutex_unlock(&g_lock);
	RET(0);
}

/* sceKernelCreateEventFlag(name, attr, init bits, opt) */
static void h_create_evf(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	Sync *s = sync_new(true, A0);
	s->bits = A2;
	uint32_t uid = s->uid;
	pthread_mutex_unlock(&g_lock);
	RET(uid);
}

static void h_set_evf(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	Sync *s = sync_get(A0, true);
	if (s) {
		set_by(s);
		s->bits |= A1;
		sync_changed(s);
	}
	pthread_mutex_unlock(&g_lock);
	RET(s ? 0 : SCE_KERNEL_ERROR_UNKNOWN_UID);
}

static void h_clear_evf(Cpu *c)
{
	pthread_mutex_lock(&g_lock);
	Sync *s = sync_get(A0, true);
	if (s)
		s->bits &= A1; /* the Vita's clear takes the bits to keep */
	pthread_mutex_unlock(&g_lock);
	RET(s ? 0 : SCE_KERNEL_ERROR_UNKNOWN_UID);
}

/* sceKernelWaitEventFlag(uid, pattern, mode, result*, timeout*): mode bit 0 OR (else AND), 2 clear all, 4 clear the
 * pattern */
static void h_wait_evf(Cpu *c)
{
	uint32_t uid = A0, pattern = A1, mode = A2, result = A3, timeout = SARG(0);
	struct timespec ts, *dl = deadline_from(timeout, &ts);
	pthread_mutex_lock(&g_lock);
	Sync *s = sync_get(uid, true);
	uint32_t r = 0;
	uint64_t since = 0;
	for (;;) {
		if (!s) {
			r = SCE_KERNEL_ERROR_UNKNOWN_UID;
			break;
		}
		bool hit = (mode & 1u) ? (s->bits & pattern) != 0 : (s->bits & pattern) == pattern;
		if (hit)
			break;
		if (!since && on_main())
			since = gow_hle_now_us();
		if (!wait_until(s, dl)) {
			r = SCE_KERNEL_ERROR_WAIT_TIMEOUT;
			break;
		}
		s = sync_get(uid, true);
	}
	if (s && since)
		main_waited(s, since);
	if (s && result)
		WR32(result, s->bits);
	if (s && !r) {
		if (mode & 2u)
			s->bits = 0;
		else if (mode & 4u)
			s->bits &= ~pattern;
	}
	pthread_mutex_unlock(&g_lock);
	RET(r);
}

/* ---- controller, touch, motion ---- */
/* sceCtrlPeekBufferPositive(port, SceCtrlData *, count): timestamp u64, buttons u32, lx ly rx ry u8, 12 pressure
 * bytes, 4 reserved: 32 bytes */
static uint32_t g_buttons; /* set by the platform layer (Xbox pad) */

static uint32_t g_buttons_latched; /* pressed since the game last read the pad */

uint64_t gow_hle_now_us(void);

/* ---- back to the collection's menu ----
 * The user: "make an option in the menu to go back to the collection's game selection". Both games' title screens
 * (where the pause menu's "Quit" leads) say "A = Select" bottom left; gxm_soft.c adds "X = Collection Menu" beside it
 * while only that stands there, and X, which does nothing on that screen, then starts the collection as the Vita's
 * menu started the game (sceAppMgrLoadExec's hook, with no game named). Nothing unsaved is lost there. */
static uint64_t g_return_offered_us;
void gow_hle_return_offered(void) { __atomic_store_n(&g_return_offered_us, gow_hle_now_us(), __ATOMIC_RELAXED); }

/* the front end's state: 4 the title (and its options) in GoW II, 3 in GoW I (11 in play, 12 paused) */
bool gow_hle_title_screen(void)
{
	/* kept once known: before the program is chosen (the pad is read from the start) it isn't yet */
	static int game;
	if (!game)
		game = !strcmp(gow_vita_program(), "gow1") ? 1 : !strcmp(gow_vita_program(), "gow2") ? 2 : 0;
	/* the pad is read every frame from the start, before the program's image is mapped: nothing is read there until
	 * it is */
	uint32_t at = game == 1 ? 0x812C2E04u : 0x812EC498u;
	if (!game || !gow_guest_range_valid(at, 4u))
		return false;
	return RD32(at) == (game == 1 ? 3u : 4u);
}

static bool return_pressed(uint32_t pressed)
{
	uint64_t at = __atomic_load_n(&g_return_offered_us, __ATOMIC_RELAXED);
	if (!(pressed & 0x8000u) || !at || gow_hle_now_us() - at > 500000u || !gow_hle_title_screen() || gow_hle_saving())
		return false;
	xsdk_log_write("vita: back to the collection's menu (X on the title screen)");
	if (gow_vita_load_exec_hook)
		gow_vita_load_exec_hook(""); /* doesn't return when it can */
	return true;
}

void gow_hle_ctrl_set_buttons(uint32_t buttons)
{
	if (return_pressed(buttons & ~__atomic_load_n(&g_buttons, __ATOMIC_RELAXED)))
		buttons &= ~0x8000u;
	uint32_t old = __atomic_exchange_n(&g_buttons, buttons, __ATOMIC_RELAXED);
	__atomic_or_fetch(&g_buttons_latched, buttons & ~old, __ATOMIC_RELAXED);
}

static uint64_t now_us(void) { return gow_hle_now_us(); }

static uint32_t g_sticks = 0x80808080u; /* lx | ly << 8 | rx << 16 | ry << 24 */

/* ---- vibration ----
 * The Vita has no motors, but God of War still works out the DualShock's: its force feedback effects (hits, the
 * Rage, levers, ...) run their envelopes and write the pad's output block (gow1_81109230: channel 0x1d the small
 * motor, on or off, 0x1e the large, 0 to 255), which nothing sends. A hook there (tools/recomp_hooks.py) keeps the
 * last values; the platform layer gives them to the Xbox pad's motors (the large one the left, low motor; the small
 * one the right). Values not written again for 250 ms are taken as off (an effect cut short). no_vibration.txt
 * beside the XEX turns it off. */
static uint32_t g_motor_small, g_motor_large;
static uint64_t g_motor_at_us;
static uint32_t g_motor_calls;
void gow_pad_out(uint32_t channel, uint32_t value)
{
	value &= 0xFFu;
	if (channel == 0x1du)
		__atomic_store_n(&g_motor_small, value ? 1u : 0u, __ATOMIC_RELAXED);
	else if (channel == 0x1eu)
		__atomic_store_n(&g_motor_large, value, __ATOMIC_RELAXED);
	else
		return;
	__atomic_store_n(&g_motor_at_us, gow_hle_now_us(), __ATOMIC_RELAXED);
	uint32_t n = __atomic_add_fetch(&g_motor_calls, 1u, __ATOMIC_RELAXED);
	if (n <= 12u || (n & 0x3FFu) == 0u)
		xsdk_log_write("vita: vibration: motor %s %u (%u writes so far)", channel == 0x1du ? "small" : "large",
			(unsigned)value, (unsigned)n);
}

/* the motors now, 0 to 65535 each (false: vibration off) */
bool gow_hle_motors(uint16_t *left, uint16_t *right)
{
	static int off = -1;
	if (off < 0) {
		FILE *f = fopen("no_vibration.txt", "rb");
		off = f != 0;
		if (f)
			fclose(f);
		xsdk_log_write("vita: vibration %s", off ? "off (no_vibration.txt)" : "on (the game's DualShock motors)");
	}
	*left = *right = 0;
	if (off)
		return false;
	if (gow_hle_now_us() - __atomic_load_n(&g_motor_at_us, __ATOMIC_RELAXED) > 250000u)
		return true;
	*left = (uint16_t)(__atomic_load_n(&g_motor_large, __ATOMIC_RELAXED) * 257u);
	*right = __atomic_load_n(&g_motor_small, __ATOMIC_RELAXED) ? 40000u : 0u;
	return true;
}

void gow_hle_ctrl_set_sticks(uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry)
{
	__atomic_store_n(&g_sticks, (uint32_t)lx | (uint32_t)ly << 8 | (uint32_t)rx << 16 | (uint32_t)ry << 24,
		__ATOMIC_RELAXED);
}

/* The PS TV's mode (the default since 2026-12-07; handheld.txt beside the XEX for the Vita's): the game asks
 * sceKernelIsPSVitaTV and, on a PS TV, takes a DualShock's four shoulder buttons and L3 / R3 for what the Vita does by
 * touch (L2 magic, R2 chests / doors / levers, L3 + R3 Rage), prompts them as buttons, and shows the PS TV's texts
 * (the ones the Android port's translations replace). The pad's bits then: L1 0x400, R1 0x800, L2 0x100, R2 0x200,
 * L3 0x2, R3 0x4 (the Android port's runtime/vitart/hle_sys.cpp). */
/* ---- the games' language: English, Brazilian Portuguese (the translated copies of the games' files in pt-BR/ beside
 * the XEX, tools/make_translation.py) or Spanish (the games' own: told the system speaks Spanish, they load their
 * r_perms / r_plocs / r_shells WADs and the Spanish voices; es/ beside the XEX has copies whose texts name the Xbox
 * pad's buttons, and is optional). The console's language (its settings: Portuguese, Spanish, anything else English),
 * kept in language.txt, and handed to the other XEX in its launch data. (Until 2026-12-17 chosen on a screen before
 * the collection started, gow_lang_screen, graphics/xenos/gxm_gpu.c; the user: "remove the language screen, let the
 * game start in the console's language". The screen's code stays, not shown.) ---- */
enum { LANG_EN, LANG_PT_BR, LANG_ES, LANG_COUNT }; /* the order of the flags on the screen (tools/make_xbox_ui.py) */
static const char *const g_lang_codes[LANG_COUNT] = {"en", "pt-BR", "es"};
static volatile int g_lang = -1;               /* -1 not chosen yet */
static volatile int g_lang_sel = LANG_PT_BR;   /* the screen's choice */
static volatile bool g_lang_screen;

int gow_lang(void) { return g_lang < 0 ? LANG_EN : g_lang; }
const char *gow_lang_code(void) { return g_lang_codes[gow_lang()]; }

static int lang_of(const char *s)
{
	if (strstr(s, "pt-BR") || strstr(s, "pt-br") || strstr(s, "ptbr"))
		return LANG_PT_BR;
	if (strstr(s, "es"))
		return LANG_ES;
	if (strstr(s, "en"))
		return LANG_EN;
	return -1;
}

void gow_lang_set(int lang)
{
	g_lang = lang >= 0 && lang < LANG_COUNT ? lang : LANG_EN;
	FILE *f = fopen("language.txt", "wb");
	if (f) {
		fputs(gow_lang_code(), f);
		fclose(f);
	}
	xsdk_log_write("vita: language: %s", gow_lang_code());
}

/* the launch data's choice (the other XEX's), else the screen: blocks until the player picks */
void gow_lang_choose(const char *launch_data)
{
	int from_launch = launch_data && strstr(launch_data, "lang=") ? lang_of(strstr(launch_data, "lang=")) : -1;
	if (from_launch >= 0) {
		g_lang = from_launch;
		xsdk_log_write("vita: language: %s (from the launch data)", gow_lang_code());
		return;
	}
	uint32_t console = 0;
#ifdef GOW_HAVE_SYSTEM_LANGUAGE
	console = xsdk_system_language();
	gow_lang_set(console == XSDK_LANGUAGE_PORTUGUESE ? LANG_PT_BR : console == XSDK_LANGUAGE_SPANISH ? LANG_ES : LANG_EN);
#else
	gow_lang_set(LANG_EN);
#endif
	xsdk_log_write("vita: language %s from the console's settings (its language %u: 9 Portuguese, 5 Spanish, 1 English)",
		gow_lang_code(), (unsigned)console);
}

bool gow_lang_screen(int *sel)
{
	if (sel)
		*sel = g_lang_sel;
	return g_lang_screen;
}

/* the pad on the language screen: left / right choose, A (or Start) confirms */
void gow_lang_input(bool left, bool right, bool confirm)
{
	static bool was_l, was_r, was_c = true; /* a press held from before the screen doesn't confirm */
	if (left && !was_l && g_lang_sel > 0)
		g_lang_sel = g_lang_sel - 1;
	if (right && !was_r && g_lang_sel < LANG_COUNT - 1)
		g_lang_sel = g_lang_sel + 1;
	if (confirm && !was_c && g_lang_screen) {
		gow_lang_set(g_lang_sel);
		g_lang_screen = false;
	}
	was_l = left;
	was_r = right;
	was_c = confirm;
}

bool gow_hle_pstv(void)
{
	static int on = -1;
	if (on < 0) {
		FILE *f = fopen("handheld.txt", "rb");
		on = f == 0;
		if (f)
			fclose(f);
		xsdk_log_write("vita: %s", on ? "PS TV mode: L1 L2 R1 R2 L3 R3 as a DualShock's, no touch (handheld.txt: the Vita's)"
			: "handheld mode (handheld.txt): L / R and the touch panels");
	}
	return on != 0;
}

static void h_is_pstv(Cpu *c) { RET(gow_hle_pstv() ? 1u : 0u); }

static void h_ctrl_peek(Cpu *c)
{
	uint32_t data = A1, n = A2 ? A2 : 1u;
	/* a press shorter than one of the game's frames (it reads the pad once a frame, and frames are slow here) is
	 * still seen once */
	uint32_t buttons = __atomic_load_n(&g_buttons, __ATOMIC_RELAXED) |
		__atomic_exchange_n(&g_buttons_latched, 0u, __ATOMIC_RELAXED);
	uint32_t sticks = __atomic_load_n(&g_sticks, __ATOMIC_RELAXED);
	/* GoW II's chests, doors, levers and save altars answer to R1 (RB), where GoW I's answer to R2 (RT): in GoW II the
	 * right trigger is R1 as well, so that RT opens chests in both games */
	if (gow_hle_pstv() && (buttons & 0x200u) && !strcmp(gow_vita_program(), "gow2"))
		buttons |= 0x800u;
	for (uint32_t k = 0; k < n; ++k) {
		uint32_t d = data + k * 32u;
		for (uint32_t i = 0; i < 32; i += 4)
			WR32(d + i, 0);
		WR64(d, now_us());
		/* L and R also as the extended modes' L1 / R1 bits and the pressure bytes (lt, rt, l1, r1 at +20): the
		 * pause screen's tabs did not move with L / R alone */
		bool tv = gow_hle_pstv();
		uint32_t bx = tv ? buttons : buttons | (buttons & 0x100u ? 0x400u : 0u) | (buttons & 0x200u ? 0x800u : 0u);
		WR32(d + 8, bx);
		WR8(d + 20, bx & 0x100u ? 255u : 0u);
		WR8(d + 21, bx & 0x200u ? 255u : 0u);
		WR8(d + 22, bx & 0x400u ? 255u : 0u);
		WR8(d + 23, bx & 0x800u ? 255u : 0u);
		WR8(d + 12, (uint8_t)sticks);
		WR8(d + 13, (uint8_t)(sticks >> 8));
		WR8(d + 14, (uint8_t)(sticks >> 16));
		WR8(d + 15, (uint8_t)(sticks >> 24));
	}
	RET(n);
}

/* sceTouchGetPanelInfo(port, info*): zeroed panel */
static void h_touch_panel_info(Cpu *c)
{
	for (uint32_t i = 0; i < 0x20; i += 4)
		WR32(A1 + i, 0);
	WR16(A1 + 4, 1919);
	WR16(A1 + 6, 1087);
	RET(0);
}

/* touches the Xbox 360 pad stands in for (platform/xbox360/adaptation.c): bit 0 the front screen, bit 1 the rear
 * panel; each a touch in the panel's middle */
static uint32_t g_touch;

void gow_hle_touch_set(bool front, bool rear)
{
	__atomic_store_n(&g_touch, (front ? 1u : 0u) | (rear ? 2u : 0u), __ATOMIC_RELAXED);
}

/* sceTouchPeek / sceTouchRead(port 0 front, 1 rear, SceTouchData *, count): timestamp, status, report count, then
 * 8 reports of 16 bytes {id, force, x, y (16 bits each), reserved, info} (144 in all); the front is 1920x1088, the rear 1920 x 108..889 */
static void h_touch_peek(Cpu *c)
{
	uint32_t n = A2 ? A2 : 1u;
	bool on = (__atomic_load_n(&g_touch, __ATOMIC_RELAXED) >> (A0 ? 1 : 0)) & 1u;
	for (uint32_t k = 0; k < n; ++k) {
		uint32_t d = A1 + k * 144u;
		for (uint32_t i = 0; i < 144; i += 4)
			WR32(d + i, 0);
		WR64(d, now_us());
		if (on) {
			WR32(d + 12, 1);       /* one report */
			WR8(d + 16, 1);        /* id */
			WR8(d + 17, 128);      /* force */
			WR16(d + 18, 960);     /* x */
			WR16(d + 20, A0 ? 500 : 544); /* y */
		}
	}
	RET(n);
}

static void h_motion_state(Cpu *c)
{
	for (uint32_t i = 0; i < 0x80; i += 4)
		WR32(A0 + i, 0);
	RET(0);
}

/* ---- display ---- */
/* sceDisplaySetFrameBuf(SceDisplayFrameBuf *, sync): size, base, pitch, pixelformat, width, height */
static uint32_t g_fb_base, g_fb_pitch, g_fb_width, g_fb_height, g_fb_format;
static uint64_t g_vblank_count;
static uint32_t g_fb_id;
static uint32_t g_fb_seen[8];

/* the game's clock: never earlier than a reading already handed out. The console's monotonic clock read on another
 * hardware thread (the game's threads are spread over five) can come out a little behind; GoW's timers then ran
 * backwards for a frame (its menu replayed the text's fade-in again and again: the letters flickered) */
static uint64_t g_clock_last;
static uint32_t g_clock_back;
uint64_t gow_hle_now_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	uint64_t t = (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
#ifndef __PPC__
	/* the x86 build converting a movie (movie.c): the game's time at a fraction of the real one, so Bink is never late
	 * and decodes every frame (on time it skipped one in eight, which the conversion would show as stutter) */
	static double scale = -1;
	if (scale < 0)
		scale = getenv("GOW_TIME_SCALE") ? atof(getenv("GOW_TIME_SCALE")) : 1.0;
	if (scale != 1.0)
		t = (uint64_t)(t * scale);
#endif
	/* from the game's start, as the Vita's process time is: counted from the console's, the 32-bit readings the games'
	 * sound uses (sceKernelGetProcessTimeLow) came round to 0 anywhere in a session rather than 71 minutes into it */
	static uint64_t g_clock_base;
	uint64_t base = __atomic_load_n(&g_clock_base, __ATOMIC_ACQUIRE);
	if (!base) {
		uint64_t none = 0, first = t - 1000000u;
#ifndef __PPC__
		if (getenv("GOW_CLOCK_AT")) /* (a test: the clock started here, in seconds) */
			first -= (uint64_t)(atof(getenv("GOW_CLOCK_AT")) * 1e6);
#endif
		__atomic_compare_exchange_n(&g_clock_base, &none, first, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
		base = none ? none : first;
	}
	t -= base;
	uint64_t last = __atomic_load_n(&g_clock_last, __ATOMIC_RELAXED);
	for (;;) {
		if (t <= last) {
			if (t + 1000u < last && __atomic_fetch_add(&g_clock_back, 1u, __ATOMIC_RELAXED) < 10u)
				xsdk_log_write("vita: clock read %llu us behind an earlier reading", (unsigned long long)(last - t));
			return last;
		}
		if (__atomic_compare_exchange_n(&g_clock_last, &last, t, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
			return t;
	}
}

uint32_t gow_hle_display_frame_id(void) { return __atomic_load_n(&g_fb_id, __ATOMIC_ACQUIRE); }

bool gow_hle_display_is_framebuffer(uint32_t base)
{
	for (int i = 0; i < 8; ++i)
		if (g_fb_seen[i] == base)
			return base != 0;
	return false;
}

bool gow_hle_display_frame(uint32_t *base, uint32_t *pitch, uint32_t *width, uint32_t *height)
{
	*base = __atomic_load_n(&g_fb_base, __ATOMIC_ACQUIRE);
	*pitch = g_fb_pitch;
	*width = g_fb_width;
	*height = g_fb_height;
	return *base != 0;
}

static void h_display_set_framebuf(Cpu *c)
{
	if (A0) {
		g_fb_pitch = RD32(A0 + 8);
		g_fb_format = RD32(A0 + 12);
		g_fb_width = RD32(A0 + 16);
		g_fb_height = RD32(A0 + 20);
		uint32_t base = RD32(A0 + 4);
		if (!gow_hle_display_is_framebuffer(base))
			for (int i = 0; i < 8; ++i)
				if (!g_fb_seen[i]) {
					g_fb_seen[i] = base;
					break;
				}
		/* a frame whose drawing was skipped (behind time) holds an older picture: keep showing the last one */
		if (gow_hle_gxm_surface_skipped(base)) {
			RET(0);
			return;
		}
		static bool said;
		if (!said) {
			said = true;
			xsdk_log_write("vita: sceDisplaySetFrameBuf: first frame at 0x%08X, %ux%u pitch %u format 0x%X",
				(unsigned)base, (unsigned)g_fb_width, (unsigned)g_fb_height, (unsigned)g_fb_pitch,
				(unsigned)g_fb_format);
		}
#ifdef GOW_GPU
		/* drawn by Xenos: shown from its render target's texture (graphics/xenos/gxm_gpu.c) */
		if (gxm_gpu_active()) {
			extern unsigned gxm_gpu_debug;
			if ((gxm_gpu_debug & 0x1000u) && gxm_gpu_frame() % 150u < 24u)
				xsdk_log_write("vita: seq: f %u present %08X", (unsigned)gxm_gpu_frame(), (unsigned)base);
			gxm_gpu_present(base, g_fb_width, g_fb_height);
			__atomic_store_n(&g_fb_base, base, __ATOMIC_RELEASE);
			__atomic_add_fetch(&g_fb_id, 1, __ATOMIC_RELEASE);
			RET(0);
			return;
		}
#endif
		/* the frame is copied out: with frames skipped, the game draws into buffers it believes are no longer on
		 * screen, so the screen shows a copy of its own (three in turn, so the slow scaling copy to the 360's screen
		 * is not reading one while it is rewritten) */
		static uint32_t snap[3], snap_size, snap_next;
		uint32_t size = g_fb_pitch * g_fb_height * 4u;
		/* a region of their own: the games take the whole heap */
		static bool snap_region_tried;
		if (!snap_region_tried) {
			snap_region_tried = true;
			if (gow_guest_region_create("display", GOW_GUEST_DISPLAY_BASE, 9u << 20, 9u << 20)) {
				snap[0] = GOW_GUEST_DISPLAY_BASE;
				snap[1] = GOW_GUEST_DISPLAY_BASE + 0x300000u;
				snap[2] = GOW_GUEST_DISPLAY_BASE + 0x600000u;
				snap_size = 3u << 20;
			}
		}
		if (size > snap_size)
			size = 0;
		if (size && gow_guest_range_valid(base, size)) {
			uint32_t dst = snap[snap_next];
			snap_next = (snap_next + 1u) % 3u;
			uint32_t row = g_fb_pitch * 4u, bytes = g_fb_width * 4u;
			for (uint32_t y = 0; y < g_fb_height; ++y)
				memcpy(G(dst + y * row), G(base + y * row), bytes); /* rows of 4 KiB-aligned buffers: one slice */
			base = dst;
		}
		__atomic_store_n(&g_fb_base, base, __ATOMIC_RELEASE);
		__atomic_add_fetch(&g_fb_id, 1, __ATOMIC_RELEASE);
	}
	RET(0);
}

static void sleep_ms(uint32_t ms)
{
#if defined(__PPC__) || defined(__powerpc__)
	xsdk_thread_sleep(ms);
#else
	struct timespec ts = {ms / 1000u, (long)(ms % 1000u) * 1000000L};
	nanosleep(&ts, 0);
#endif
}

/* vblanks on the game's clock: each wait moves it on by the vblanks asked for (60 Hz), and sleeps until real time
 * catches up with it. A frame that ran late doesn't sleep (a fixed sleep added 16 ms to every slow frame); the game
 * is then behind, and hle_gxm.c skips drawing frames until it catches up. Never more than a quarter second of
 * debt, so a long stall (loading) isn't paid back afterwards. */
static pthread_mutex_t g_clock_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_game_clock_us;

uint64_t gow_hle_display_behind_us(void)
{
	pthread_mutex_lock(&g_clock_lock);
	uint64_t now = gow_hle_now_us(), clock = g_game_clock_us;
	pthread_mutex_unlock(&g_clock_lock);
	return clock && now > clock ? now - clock : 0;
}

/* The games' simulation step. Their frame function measures the last frame and moves the world on by that time, from
 * 1/60 to 4/60 s: on a frame the console draws in 110 ms everything jumps 4/60 s at once. The engine has a fixed step
 * too (a flag off, then 60 / rate vblanks a frame). Three ways, chosen once by a file beside the XEX:
 *  - balanced (the default since 2026-12-07): the fixed step, 1/30 or 1/20 s a frame, mixed so that the game keeps
 *    to the real time, smoothed (step_vblanks). One slow frame doesn't make the next jump; under 20 fps the game
 *    slows a little instead of racing. The user, playing the game's own step (real time): "the game is very fast at moments; limit
 *    the combat's speed, balanced, light and fluid like the PS2 version": frames of 33 then 110 ms made the world
 *    lurch by up to 4/60 s.
 *    Since 2026-12-07 (evening) the world moves at 90% of the real time (the user: "slow the combat down a little");
 *    speed.txt beside the XEX, a percentage from 50 to 100, sets it (100: the real time).
 *  - fixed_step.txt: 1/30 s a frame always (slow motion below 30 fps: the default until 2026-12-06).
 *  - real_step.txt: the game's own step (real time; the default of 2026-12-06).
 * The addresses are the two programs' data (only their frame function reads them); nothing is written unless they
 * hold what the games ship with. */
enum { STEP_BALANCED, STEP_FIXED, STEP_REAL };

static bool file_here(const char *name)
{
	FILE *f = fopen(name, "rb");
	if (f)
		fclose(f);
	return f != 0;
}

static int step_mode(void)
{
	static int mode = -1;
	if (mode < 0) {
		mode = file_here("fixed_step.txt") ? STEP_FIXED : file_here("real_step.txt") ? STEP_REAL : STEP_BALANCED;
		xsdk_log_write("vita: simulation step: %s", mode == STEP_FIXED ? "fixed, 1/30 s a frame shown (fixed_step.txt)"
			: mode == STEP_REAL ? "the game's own (real time, real_step.txt)"
			: "balanced: real time, smoothed, in steps of 1/30 and 1/20 s");
	}
	return mode;
}

/* the share of the real time the world moves by in the balanced step: speed.txt (50 to 100, a percentage), else 80%
 * (the user: enemies too fast at 90%, then the gameplay slow at 70%: "balance it") */
static float step_speed(void)
{
	static float speed = -1.f;
	if (speed < 0.f) {
		/* (23 December) 100%: God of War now keeps to 30 fps, where its menus and the steps counted a frame at a time
		 * go at their own pace; at 80% on top of it the user found the game slow ("the games are slow") */
		speed = 1.f;
		FILE *f = fopen("speed.txt", "rb");
		if (f) {
			int pct = 0;
			if (fscanf(f, "%d", &pct) == 1 && pct >= 50 && pct <= 100)
				speed = (float)pct * 0.01f;
			fclose(f);
		}
		xsdk_log_write("vita: simulation step: the world moves at %.0f%% of the real time%s", speed * 100.f,
			f ? " (speed.txt)" : "");
	}
	return speed;
}

/* vblanks of game time for this frame: n (the vblanks the game waits for) or, balanced, 2 or 3 (1/30 or 1/20 s), mixed
 * so that the game's time follows the real time, smoothed: frames of 40 ms on average make 2, 3, 2, 3, 2, ... (the world
 * moves at its own speed, as on the PS2), and one slow frame moves the average a little, not the world by 66 ms. Under
 * 20 fps every step is 1/20 s: the game slows gently instead of racing. A single choice between 1/30 and 1/20 (the
 * build of 2026-12-06 evening) changed the speed by half at once whenever it flipped: the user still saw the game "very
 * fast at moments". */
static pthread_t g_step_who;
static bool g_sixty; /* the 60 fps step: a frame waits one vblank, whatever the game asks */
static uint32_t g_pace; /* 30 to 60 fps: the vblanks this frame is shown for, the same as its game time */
static bool g_step_have_who;

/* 60 fps where the console has the time (the user: "optimise both games for 60 fps"): the engine's step is a whole
 * number of vblanks (60 / its rate), so a frame of one vblank is 1/60 s of game time. When the game's own work in a
 * frame (the busier of its main and Render threads, their waits left out) stays under 13.5 ms on average, the rate goes
 * to 60 and the game waits one vblank a frame; over 16 ms on average, or one frame over 30 ms, it goes back to the
 * balanced 30 / 20 fps steps. The world then moves at the real time (a step can't be under one vblank: speed.txt
 * applies at 30 fps). 30fps.txt beside the XEX keeps 30 fps at most, as on the Vita. */
static bool sixty_allowed(void)
{
	static int allowed = -1;
	if (allowed < 0) {
		/* God of War: 30 fps at most unless 60fps.txt is beside the XEX (the user, 23 December: "the menus' animations
		 * are too fast, the enemies too", at 60 fps 70% of the time in the console's last log: its menus move a step a
		 * frame, and at 60 the world kept to 100% of the real time where 30 fps had the 80% the user chose) */
		/* (25 December, the user: "remove the 60 fps option, leave it as it was, take the option out of the menu"):
		 * both games at 30 fps at most, God of War II too; 60fps.txt beside the XEX still allows 60 */
		allowed = !file_here("30fps.txt") && file_here("60fps.txt");
		xsdk_log_write("vita: frame rate: %s", allowed ? "60 fps where the frame takes under 16 ms, else 30 / 20 fps (60fps.txt)"
			: "30 fps at most, the world at the balanced speed");
	}
	return allowed;
}

static bool file_here_once_switch(void)
{
	static int on = -1;
	if (on < 0) {
		on = file_here("switch_60.txt");
		xsdk_log_write("vita: frame rate: %s", on ? "60 or 30 fps, switched by the game's work (switch_60.txt)"
			: "30 to 60 fps: each frame shown when it's ready, the game's step following the real time");
	}
	return on;
}

/* the last frame's work (the busier of the main and Render threads, their waits left out), for the draw thread's
 * placement trials (hle_gxm.c dq_tune): a frame's length says nothing at a fixed cadence */
static volatile float g_last_work_ms = 33.3f;
float gow_hle_last_work_ms(void) { return g_last_work_ms; }

static uint32_t step_vblanks(uint32_t n)
{
	static uint64_t last;
	static float avg_ms = 33.3f, owed_ms, work_ms = 33.3f, last_ms = 33.3f;
	static uint32_t steps = 2u, since_switch;
	static bool was_sixty_frame;
	bool sixty = g_sixty;
	static unsigned frames, said;
	if (step_mode() != STEP_BALANCED || n < 1u || n > 3u || (n == 1u && steps != 1u)) /* (a wait of one vblank of the game's own, not of the 60 fps step) */
		return n;
	pthread_t self = pthread_self();
	if (!g_step_have_who) {
		g_step_who = self;
		g_step_have_who = true;
	}
	if (!pthread_equal(g_step_who, self))
		return steps;
	uint64_t now = gow_hle_now_us();
	if (last && now > last) {
		float ms = (float)(now - last) * 0.001f;
		if (ms > 150.f)
			ms = 150.f; /* a load or a hitch counts as one slow frame, not ten */
		avg_ms += (ms - avg_ms) * 0.08f;
		last_ms = ms;
	}
	last = now;
	/* the frame's work: the busier of the main thread and the Render thread, each the frame's time less its waits (a
	 * main thread asleep until the vblank while Render still draws hid the drawing: the phone flipped between 60 and 30) */
	extern uint64_t gow_hle_main_wait_ns(void), gow_hle_render_wait_ns(void);
	static uint64_t was_main, was_render, was_now;
	uint64_t mw = gow_hle_main_wait_ns(), rw = gow_hle_render_wait_ns();
	float work = 33.3f;
	if (was_now && now > was_now && mw >= was_main && rw >= was_render) {
		float frame = (float)(now - was_now) * 0.001f, main_w = (float)(mw - was_main) * 1e-6f, render_w = (float)(rw - was_render) * 1e-6f;
		float main_busy = frame - main_w, render_busy = frame - render_w;
		work = main_busy > render_busy ? main_busy : render_busy;
		work = work < 0.f ? 0.f : work > 150.f ? 150.f : work;
	}
	was_main = mw;
	was_render = rw;
	was_now = now;
	g_last_work_ms = work;
	work_ms += (work - work_ms) * 0.1f;
	++since_switch;
	/* 30 to 60 fps (the user: "the whole game at 60 without stalls"; the console's logic thread takes 18 ms a frame
	 * at the median, so a steady 60 isn't there yet): every frame waits one vblank at least and is shown as soon as it's
	 * ready, and its game time is the real time the frame before took, in whole vblanks (1, 2 or 3), the remainder
	 * carried on: frames of 16.7 and 33.3 ms in turn make steps of 1 and 2, and the world keeps to the real time
	 * (speed.txt only applies at 30 fps). Before, the rate went to 60 only under 13.5 ms of work a frame and fell back
	 * to 30 at once over 16: 20% of a long session at 60, the rest at 30 even where 45 was there. switch_60.txt brings
	 * that back. */
	/* (16 December, evening) the step was the real time of the frame before, the frame itself shown when ready: where
	 * the speed changed (a light room into a fight, a hitch) the two came apart for a few frames and the world ran
	 * ahead of what was shown (the user: "the game is too fast at times; smooth the change between high and low fps").
	 * Now a cadence: 60, 40, 30, 24 or 20 fps (1, 1.5, 2, 2.5 or 3 vblanks a frame, the halves as 1, 2, 1, 2...),
	 * chosen from the game's smoothed work; each frame is shown for as many vblanks as its game time (g_pace,
	 * wait_vblanks), so what moves and what is shown keep together. A slower cadence is taken after 6 frames over (at
	 * once for a jump of more than a step), a faster one half a step at a time after 20 frames with the time for it.
	 * (The first try, an 8% margin, any frame over at once and 45 frames to go up, ran the console's light scenes at
	 * 37 fps where the frame-by-frame way gave 59: 16.2 ms of work with the margin made 17.5, past 60's 16.7.) */
	if (sixty_allowed() && !file_here_once_switch()) {
		static float cadence = 2.f, owed = 0.f, wema = 20.f;
		static uint32_t calm, over, hold;
		/* (17 December, again) the halves (40 fps: 1, 2, 1, 2 vblanks; 24: 2, 3) are uneven frames on a 60 Hz TV:
		 * whole vblanks only, 60, 30 or 20 fps, every frame the same length. (Later that day) the user: "leave the
		 * games at the PS2 version's frame rate": the PS2 games aim at 60 with vsync and fall to 30 where a scene is
		 * heavy, back to 60 as soon as it's light again. So down after 4 frames over the cadence by 5% (at once for
		 * more than a whole step over), up after a second with the work within the faster one (5% under), and a
		 * second held after going down (it was 3 s, up to 20) */
		/* (17 December, the console's next log) the user: "the frame rate changes quickly; enemies and the gameplay
		 * sped up at moments in combat": GoW II's fights take 30 to 37 ms a frame, around 30's edge, and the cadence
		 * went 30, 20, 30, 60, 30 every few seconds; at each change the world's speed changed too (frames late at a
		 * cadence run the world slower, the next cadence puts it back to the real time: a lurch). Now 30 is the
		 * resting place: 20 only after a second of work over 37.5 ms a frame (a frame of 34 ms at 30 slows the world
		 * by a few percent, smoothly), back to 30 after a second under 31.7 ms; 60 after two seconds under 15 ms,
		 * down from it after 4 frames over (as before), and each time 60 lasts under 10 s the next try waits twice
		 * as long (2 s up to 32 s; 30 s at 60 resets it) */
		/* (19 December) GoW II's fights stayed at 20 with 30 to 35 ms of work a frame (half of the slow windows of the
		 * console's log): back to 30 asked for 60 frames in a row under 31.7 ms, and one over, every few frames in a
		 * fight, started the count again. Now 20 only over 40 ms, back under 35, and a frame over takes back four of
		 * the count instead of all; a return to 30 that lasts under 10 s doubles the next wait (1 up to 8 s), so the
		 * cadence doesn't go back and forth around an edge */
		static uint32_t up_wait = 120u, at_sixty, at_thirty = 600u, back_wait = 60u, flips;
		wema += (work - wema) * 0.2f;
		float need = wema / 16.667f; /* vblanks of work a frame */
		if (hold)
			--hold;
		if (cadence == 1.f && ++at_sixty == 1800u)
			up_wait = 120u;
		if (cadence == 2.f)
			++at_thirty;
		float was_cadence = cadence;
		if (cadence < 3.f && need > (cadence == 1.f ? 1.05f : 2.4f)) {
			calm = 0;
			if (++over >= (cadence == 1.f ? 4u : 60u)) {
				if (cadence == 1.f && at_sixty < 600u)
					up_wait = up_wait * 2u > 1920u ? 1920u : up_wait * 2u;
				if (cadence == 2.f) {
					back_wait = at_thirty < 300u ? (back_wait * 2u > 160u ? 160u : back_wait * 2u) : 60u;
					at_thirty = 0;
				}
				cadence += 1.f;
				over = 0;
				hold = cadence == 2.f ? up_wait : 20u;
			}
		} else if (cadence > 1.f && !hold && need <= (cadence == 3.f ? 2.1f : 0.9f)) {
			over = 0;
			if (++calm >= (cadence == 3.f ? back_wait : 120u)) {
				cadence -= 1.f;
				calm = 0;
			}
		} else {
			over = 0;
			calm = cadence == 3.f && calm > 4u ? calm - 4u : 0u;
		}
		if (cadence != was_cadence) {
			at_sixty = 0;
			if (flips++ < 200u)
				xsdk_log_write("vita: frame rate: cadence %.0f fps (the game's work %.1f ms a frame)", 60. / cadence,
					wema);
		}
		owed += cadence;
		steps = (uint32_t)owed;
		steps = steps < 1u ? 1u : steps > 3u ? 3u : steps;
		owed -= (float)steps;
		if (owed > 1.f || owed < -1.f)
			owed = 0.f;
		g_pace = steps;
		sixty = true;
		g_sixty = true;
		(void)owed_ms;
		(void)last_ms;
		static uint64_t share_at;
		static uint32_t n1, nall;
		n1 += steps == 1u;
		++nall;
		if (!share_at)
			share_at = now;
		if (now - share_at >= 60000000u && nall) {
			xsdk_log_write("vita: frame rate: last minute %.1f fps on average, %.0f%% of the frames at 60 fps (the game's "
				"work %.1f ms a frame now, cadence %.0f fps)", (double)nall * 1e6 / (double)(now - share_at), 100. * n1 / nall,
				work_ms, 60. / cadence);
			share_at = now;
			n1 = nall = 0;
		}
		return steps;
	}
	if (sixty_allowed()) {
		bool was = sixty;
		/* a try at 60 that fails soon waits twice as long before the next (up to a minute): the speed flipping every
		 * few seconds on the phone, where the frames at 60 took more than at 30 */
		static uint32_t wait_frames = 90u;
		if (!sixty && work_ms < 13.5f && since_switch > wait_frames)
			sixty = true;
		else if (sixty && (work_ms > 16.f || work > 30.f)) {
			sixty = false;
			wait_frames = since_switch < 600u ? (wait_frames * 2u > 1800u ? 1800u : wait_frames * 2u) : 90u;
		}
		if (sixty != was) {
			since_switch = 0;
			owed_ms = 0.f;
			if (sixty)
				avg_ms = 33.3f;
			if (said++ < 40u)
				xsdk_log_write("vita: frame rate: %s (the game's work %.1f ms a frame on average)", sixty ? "60 fps" : "back to 30 fps",
					work_ms);
		}
	}
	g_sixty = sixty;
	{
		/* every minute or so: the share of the time at 60 fps (the switches are said only 40 times) */
		static uint64_t share_at, share_last;
		static double t60, tall;
		if (share_last && now > share_last && now - share_last < 500000u) {
			double dt = (double)(now - share_last);
			tall += dt;
			if (was_sixty_frame)
				t60 += dt;
		}
		share_last = now;
		was_sixty_frame = sixty;
		if (!share_at)
			share_at = now;
		if (now - share_at >= 60000000u && tall > 0.) {
			xsdk_log_write("vita: frame rate: %.0f%% of the last minute at 60 fps (the game's work %.1f ms a frame now)",
				100. * t60 / tall, work_ms);
			share_at = now;
			t60 = tall = 0.;
		}
	}
	if (sixty) {
		steps = 1u;
		if (frames++ % 3600u == 0u && frames > 1u)
			xsdk_log_write("vita: frame rate: 60 fps, the game's work %.1f ms a frame on average", work_ms);
		return steps;
	}
	/* the game time owed this frame: the smoothed frame time at the chosen speed, from 1/30 s at that speed (a
	 * frame of 30 fps moves the world 30 ms at 90%) to 1/20 s */
	float speed = step_speed(), floor_ms = 33.34f * speed;
	float target = avg_ms * speed;
	target = target < floor_ms ? floor_ms : target > 50.f ? 50.f : target;
	owed_ms += target;
	/* the nearest of 1, 2 and 3 vblanks to what the game owes (1 only below the real time: 2, 2, 2, 2, 1, ... at 90%) */
	steps = owed_ms >= 41.67f ? 3u : owed_ms >= 25.f || speed >= 0.999f ? 2u : 1u;
	owed_ms -= (float)steps * 16.667f;
	if (owed_ms > 25.f || owed_ms < -25.f)
		owed_ms = 0.f;
	if (++frames % 1800u == 0u)
		xsdk_log_write("vita: simulation step: frames of %.1f ms on average, the game moved %.0f%% of real time",
			avg_ms, 100.f * target / (avg_ms > 1.f ? avg_ms : 1.f));
	return steps;
}

static void fixed_step(uint32_t n)
{
	static const struct {
		const char *program;
		uint32_t flag, rate;
	} k[2] = {{"gow1", 0x812B75F4u, 0x812B75DCu}, {"gow2", 0x812DF6E8u, 0x812DF6DCu}};
	const char *program = gow_vita_program();
	for (int i = 0; i < 2; ++i) {
		if (strcmp(program, k[i].program) || n < 1u || n > 4u || step_mode() == STEP_REAL)
			continue;
		uint32_t flag = RD32(k[i].flag), rate = RD32(k[i].rate);
		if (flag > 7u || rate < 15u || rate > 60u || 60u % rate)
			return; /* not the data expected */
		uint32_t steps = step_vblanks(n);
		if (flag & 1u)
			WR32(k[i].flag, flag & ~1u);
		if (rate != 60u / steps)
			WR32(k[i].rate, 60u / steps);
	}
}

/* GoW II's save machinery, said in the log whenever it changes (the user: "the save in GoW II doesn't work"; no save
 * thread ever started there, where GoW I loads, makes the file and saves at the first save point): the front end's
 * state, the memory card machine's state, "save data loaded", the last load's state / result / code. GoW II's data;
 * read only. */
static void save_watch(void)
{
	static const uint32_t at[6] = {0x812EC498u, 0x812D7930u, 0x812EC6B8u, 0x812ECD58u, 0x812ECD5Cu, 0x812ECD60u};
	static uint32_t was[9] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u};
	static unsigned said;
	if (said >= 600u || strcmp(gow_vita_program(), "gow2"))
		return;
	uint32_t v[9];
	for (int i = 0; i < 6; ++i)
		v[i] = RD32(at[i]);
	/* the game object's save request (the front end saves when +0x398 is set: 8106c794), +0x390 the card message */
	uint32_t game = RD32(0x812CB1B8u);
	bool ok = game >= 0x81000000u && game < 0x98000000u;
	v[6] = ok ? RD32(game + 0x390u) : 0u;
	v[7] = ok ? RD32(game + 0x394u) : 0u;
	v[8] = ok ? RD32(game + 0x398u) : 0u;
	if (!memcmp(v, was, sizeof v))
		return;
	memcpy(was, v, sizeof was);
	++said;
	xsdk_log_write("vita: save watch: front end %u, card %d, loaded %u, load state %u status %u code 0x%08X; request %u kind %u "
		"message 0x%X", v[0], (int)v[1], v[2], v[3], v[4], v[5], v[8], v[7], v[6]);
}

/* GoW II's first save asks twice: "save the game?" (Yes marked), then, as there is no save file yet, "Create new God of
 * War II file?" with No marked: pressing A twice went back to the game with nothing saved and nothing said. The second
 * question is answered Yes (the slot list comes next, and it has a Cancel). The save machine's state 3 waits for the
 * answer at 0x812D792C (-1 none, 1 yes, 0 no); message 0x10 is that question. */
static void save_create_answer(void)
{
	if (strcmp(gow_vita_program(), "gow2") || RD32(0x812D7930u) != 3u || RD32(0x812EC498u) != 20u)
		return;
	uint32_t game = RD32(0x812CB1B8u);
	if (game < 0x81000000u || game >= 0x98000000u || RD32(0x812D792Cu) != ~0u)
		return;
	WR32(0x812D792Cu, 1u);
	xsdk_log_write("vita: save: \"create new file?\" answered yes");
}

static void wait_vblanks(uint32_t n)
{
	fixed_step(n);
	/* the 60 fps step: the game still asks for two vblanks a frame (its wait doesn't follow the rate written), and the
	 * frames stayed at 30 fps with 1/60 s of game time each: the world at half speed (the user: "at moments the game
	 * goes slow") */
	if (g_sixty && n == 2u)
		n = g_pace ? g_pace : 1u;
	save_watch();
	save_create_answer();
	uint32_t period;
	pthread_mutex_lock(&g_clock_lock);
	uint64_t now = gow_hle_now_us();
	if (!g_game_clock_us)
		g_game_clock_us = now;
	period = n == 2u ? 33333u : 16667u * n; /* (30 fps; no lower lock in heavy scenes, the user's choice) */
	g_game_clock_us += period;
	uint64_t debt = 250000u;
#ifdef GOW_GPU
	/* drawn by Xenos no frame's drawing is skipped: a late frame isn't paid back by rushing the next ones (frames of
	 * 110 ms, then 40, then 110), each takes its own time. But for a few ms: a frame of 37 ms before one of 30 is still
	 * 30 fps, the display's queue takes up the difference */
	if (gxm_gpu_active())
		debt = 7000;
#endif
	if (now > g_game_clock_us + debt)
		g_game_clock_us = now - debt;
	uint64_t due = g_game_clock_us;
	pthread_mutex_unlock(&g_clock_lock);
	if (due > now) {
		uint32_t ms = (uint32_t)((due - now) / 1000u);
		if (ms) {
			gow_hle_block_begin(); /* (counted as waiting: the debug overlay) */
			sleep_ms(ms);
			gow_hle_block_end();
		}
	}
	__atomic_add_fetch(&g_vblank_count, n, __ATOMIC_RELAXED);
}

static void h_display_wait_vblank(Cpu *c)
{
	wait_vblanks(1);
	RET(0);
}

static void h_display_wait_vblank_multi(Cpu *c)
{
	wait_vblanks(A0 ? A0 : 1u);
	RET(0);
}

static void h_display_get_vcount(Cpu *c)
{
	RET((uint32_t)__atomic_load_n(&g_vblank_count, __ATOMIC_RELAXED));
}

/* ---- AppUtil, Sysmodule, AppMgr ---- */
/* sceAppUtilSystemParamGetInt(id, value*): 1 language, 2 enter button, 3 date format, 4 time format, ... */
static void h_apputil_param_int(Cpu *c)
{
	uint32_t v = 0;
	switch (A0) {
	case 1: v = gow_lang() == LANG_ES ? 3 : 1; break; /* Spanish, or English (US): what pt-BR/ translates */
	case 2: v = 1; break; /* enter = cross */
	default: v = 0; break;
	}
	WR32(A1, v);
	RET(0);
}

static void h_apputil_init(Cpu *c)
{
	/* SceAppUtilInitParam (64 bytes) and SceAppUtilBootParam (40) are the game's: nothing to report back */
	if (A1)
		for (uint32_t i = 0; i < 40; i += 4)
			WR32(A1 + i, 0);
	RET(0);
}

static void h_sysmodule_is_loaded(Cpu *c)
{
	RET(0); /* loaded */
}

void (*gow_vita_load_exec_hook)(const char *path);

static void h_load_exec(Cpu *c)
{
	char path[128];
	guest_name(A0, path, sizeof path);
	xsdk_log_write("vita: sceAppMgrLoadExec(%s)", path);
	if (gow_vita_load_exec_hook)
		gow_vita_load_exec_hook(path); /* doesn't return when it can */
	gow_vita_stop("the menu chose a game: sceAppMgrLoadExec(%s)", path);
}

/* ---- RTC ---- */
static uint64_t rtc_tick(void)
{
	/* microseconds since 0001-01-01 */
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u + 62135596800ull * 1000000u;
}

static void h_rtc_current_tick(Cpu *c)
{
	if (A0)
		WR64(A0, rtc_tick());
	RET(0);
}

static void h_rtc_tick_resolution(Cpu *c)
{
	RET(1000000u);
}

/* sceRtcGetTime64_t(const SceDateTime *, uint64 *): seconds since 1970 of a date {year, month, day, hour, minute, second:
 * 16 bits each, microsecond: 32}. The date was taken for a tick count before: the saves' dates came out as 1906 */
static void h_rtc_get_time64(Cpu *c)
{
	int y = RD16(A0), m = RD16(A0 + 2), d = RD16(A0 + 4);
	if (y < 1 || m < 1 || m > 12 || d < 1) { /* an empty date */
		WR64(A1, 0);
		RET(0);
		return;
	}
	/* days from 1970-01-01, the years starting in March (the leap day last) */
	y -= m <= 2;
	int era = y / 400, yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	int64_t days = (int64_t)era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
	WR64(A1, (uint64_t)(days * 86400 + (int64_t)RD16(A0 + 6) * 3600 + (int64_t)RD16(A0 + 8) * 60 + RD16(A0 + 10)));
	RET(0);
}

static void h_system_time_wide(Cpu *c)
{
	uint64_t t = now_us();
	c->r[0] = (uint32_t)t;
	c->r[1] = (uint32_t)(t >> 32);
}

/* ---- thread queries ---- */
static void h_get_process_id(Cpu *c) { RET(0x10001u); }
static void h_thread_priority(Cpu *c) { RET(0x10000100u); }
static void h_affinity(Cpu *c) { RET(0x70000u); }
static void h_ok(Cpu *c) { RET(0); }
static void h_one(Cpu *c) { RET(1); }

/* sceKernelGetThreadInfo(uid, SceKernelThreadInfo *): size at +0 says how much to fill */
static void h_thread_info(Cpu *c)
{
	uint32_t size = RD32(A1);
	for (uint32_t i = 4; i + 4 <= size && i < 0x100u; i += 4)
		WR32(A1 + i, 0);
	RET(0);
}

static void h_assert(Cpu *c)
{
	gow_vita_stop("sceDbgAssertionHandler (lr 0x%08X)", (unsigned)c->r[14]);
}

const GowHleEntry gow_hle_sys[] = {
	{"sceKernelCreateSema", h_create_sema},
	{"sceKernelWaitSema", h_wait_sema},
	{"sceKernelSignalSema", h_signal_sema},
	{"sceKernelDeleteSema", h_delete_sync},
	{"sceKernelCloseSema", h_ok},
	{"sceKernelCreateEventFlag", h_create_evf},
	{"sceKernelSetEventFlag", h_set_evf},
	{"sceKernelClearEventFlag", h_clear_evf},
	{"sceKernelWaitEventFlag", h_wait_evf},
	{"sceKernelDeleteEventFlag", h_delete_sync},
	{"sceCtrlSetSamplingMode", h_ok},
	{"sceCtrlPeekBufferPositive", h_ctrl_peek},
	{"sceCtrlReadBufferPositive", h_ctrl_peek},
	/* the "2" forms (GoW reads the pad with these) take the same arguments and SceCtrlData */
	{"sceCtrlPeekBufferPositive2", h_ctrl_peek},
	{"sceCtrlReadBufferPositive2", h_ctrl_peek},
	{"sceCtrlPeekBufferPositiveExt", h_ctrl_peek},
	{"sceCtrlReadBufferPositiveExt", h_ctrl_peek},
	{"sceCtrlPeekBufferPositiveExt2", h_ctrl_peek},
	{"sceCtrlReadBufferPositiveExt2", h_ctrl_peek},
	{"sceCtrlSetSamplingModeExt", h_ok},
	{"sceTouchGetPanelInfo", h_touch_panel_info},
	{"sceTouchSetSamplingState", h_ok},
	{"sceTouchPeek", h_touch_peek},
	{"sceTouchRead", h_touch_peek},
	{"sceTouchPeek2", h_touch_peek},
	{"sceTouchRead2", h_touch_peek},
	{"sceMotionGetState", h_motion_state},
	{"sceMotionReset", h_ok},
	{"sceMotionStartSampling", h_ok},
	{"sceMotionStopSampling", h_ok},
	{"sceDisplaySetFrameBuf", h_display_set_framebuf},
	{"sceDisplayWaitVblankStart", h_display_wait_vblank},
	{"sceDisplayWaitVblankStartMulti", h_display_wait_vblank_multi},
	{"sceDisplayGetVcount", h_display_get_vcount},
	{"sceAppUtilInit", h_apputil_init},
	{"sceAppUtilSystemParamGetInt", h_apputil_param_int},
	{"sceAppUtilShutdown", h_ok},
	{"sceSysmoduleLoadModule", h_ok},
	{"sceSysmoduleUnloadModule", h_ok},
	{"sceSysmoduleIsLoaded", h_sysmodule_is_loaded},
	{"sceAppMgrLoadExec", h_load_exec},
	{"sceAppMgrIsGameProgram", h_one},
	{"sceKernelIsPSVitaTV", h_is_pstv},
	{"sceRtcGetCurrentTick", h_rtc_current_tick},
	{"sceRtcGetTickResolution", h_rtc_tick_resolution},
	{"sceRtcGetTime64_t", h_rtc_get_time64},
	{"sceKernelGetSystemTimeWide", h_system_time_wide},
	{"sceKernelGetProcessId", h_get_process_id},
	{"sceKernelGetThreadCurrentPriority", h_thread_priority},
	{"sceKernelChangeThreadPriority", h_ok},
	{"sceKernelGetThreadCpuAffinityMask2", h_affinity},
	{"sceKernelChangeThreadCpuAffinityMask", h_ok},
	{"sceKernelChangeThreadVfpException", h_ok},
	{"sceKernelGetThreadInfo", h_thread_info},
	{"sceDbgAssertionHandler", h_assert},
	{"sceCommonDialogUpdate", h_ok},
	{0, 0},
};
