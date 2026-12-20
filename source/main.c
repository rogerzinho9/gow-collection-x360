#include <stdint.h>
#include "../games/game_profile.h"
#include "../platform/xbox360/adaptation.h"
#include "../runtime/vitart/vitart.h"

#include "xsdk/log.h"

/* newlib's heap holds only the host side; guest memory is reserved by memory/guest_memory.c. */
const uint32_t xsdk_sbrk_max_bytes = 80u << 20;

#if defined(GOW_MENU)
#ifndef GOW_GOW1_ENTRY
#define GOW_GOW1_ENTRY 0u
#endif
#ifndef GOW_GOW2_ENTRY
#define GOW_GOW2_ENTRY 0u
#endif
#include <pthread.h>
#include "../memory/guest_memory.h"
#include "../memory/host_pages.h"
#include "../runtime/vita/vita_runtime.h"
#include "../runtime/vita/gxm_soft.h"

/* Etapa 3: the collection's menu (eboot.bin) with libc and libfios2, recompiled and linked into the XEX; their
 * images (eboot.img, libc.img, libfios2.img) and System.psarc sit beside the .xex. */
#include <stdio.h>
#include <string.h>
#include "xsdk/kernel.h"
#include "xsdk/xam.h"
#ifdef GOW_GPU
#include "../graphics/xenos/gxm_gpu.h"
#endif

/* the console's memory as the kernel counts it: the title's free pages and what its image, heap and stacks hold */
static void log_memory(const char *when)
{
	MM_QUERY_STATISTICS_RESULT st;
	memset(&st, 0, sizeof st);
	st.size = sizeof st;
	if (!NT_SUCCESS(MmQueryStatistics(&st))) {
		xsdk_log_write("gow: memory %s: MmQueryStatistics failed", when);
		return;
	}
	const MM_QUERY_STATISTICS_SECTION *t = &st.title;
	xsdk_log_write("gow: memory %s: title free %u MB (image %u MB, heap %u MB, physical %u MB, virtual %u MB, stack %u MB)",
		when, (unsigned)(t->available_pages >> 8), (unsigned)(t->image_pages >> 8), (unsigned)(t->heap_pages >> 8),
		(unsigned)(t->physical_pages >> 8), (unsigned)(t->virtual_pages >> 8), (unsigned)(t->stack_pages >> 8));
}

/* The console darkens the screen, then switches itself off, when no pad is touched for a while, which a game left open
 * or a long cutscene comes to. XamResetInactivity (xam.xex ordinal 0x1A1) counts as a touch; xsdk doesn't import it, so
 * it's looked up here, and left alone where it isn't found. */
static void keep_awake(void)
{
	static void (*reset)(void);
	static bool looked;
	if (!looked) {
		looked = true;
		HANDLE xam = 0;
		void *f = 0;
		if (XexGetModuleHandle("xam.xex", &xam) == 0 && xam && NT_SUCCESS(XexGetProcedureAddress(xam, 0x1A1, &f)))
			reset = (void (*)(void))(uintptr_t)f;
		xsdk_log_write("gow: XamResetInactivity %s", reset ? "found: the screen stays on" : "not found");
	}
	if (reset)
		reset();
}

/* Before the title ends: its sound, its motors and its draws stopped, in this order. (20 December, the console froze on
 * the title screen's "X = Collection Menu": the collection starts a game from its own thread, at rest then, but X comes
 * from the pad's, with the game still drawing on two threads while the GPU was closed under them, and its sound still
 * registered.) The log is written line by line from here, to say how far it came */
static bool g_gpu_kept;
static void quiet(void)
{
	xsdk_log_set_async(false);
	xsdk_log_write("gow: ending: the sound");
	gow_hle_audio_stop();
	INPUT_VIBRATION still = {0};
	(void)XamInputSetState(0, 0, &still);
#ifdef GOW_GPU
	xsdk_log_write("gow: ending: the draws");
	g_gpu_kept = gxm_gpu_stop();
	if (!g_gpu_kept)
		xsdk_log_write("gow: ending: a thread kept the GPU");
#endif
	xsdk_log_write("gow: ending: all stopped");
}

/* sceAppMgrLoadExec: the Vita replaces the process; here an XEX starts with the chosen program as launch data. God of
 * War II is an XEX of its own (gow2.xex: the menu and GoW II), the collection and GoW I another (gow_collection.xex):
 * one XEX with both games took 80 MB of the console's 480 MB, and with what the games commit the console ran out. */
static void relaunch(const char *path)
{
	/* the collection's XEX is the one running, under whatever name it has (default.xex in its own folder, as the
	 * console's dashboards list games; gow_collection.xex beside the data on the phone), unless this is gow2.xex */
	char self[96] = "";
	const char *image = ExLoadedImageName ? ExLoadedImageName : "", *base = image;
	for (const char *c = image; *c; ++c)
		if (*c == '\\' || *c == '/' || *c == ':')
			base = c + 1;
	if (*base && !strstr(base, "gow2"))
		snprintf(self, sizeof self, "game:\\%s", base);
	const char *candidates[3] = {0, 0, 0};
	if (strstr(path, "GOW2") || strstr(path, "gow2")) {
		candidates[0] = "game:\\gow2.xex";
	} else {
		candidates[0] = *self ? self : "game:\\default.xex";
		candidates[1] = "game:\\default.xex";
		candidates[2] = "game:\\gow_collection.xex";
	}
	/* the language chosen goes along (gow_lang_choose reads it there) */
	char data[160];
	snprintf(data, sizeof data, "%s;lang=%s", path, gow_lang_code());
	quiet();
	for (int i = 0; i < 3 && candidates[i]; ++i) {
		xsdk_log_write("gow: relaunching %s for %s", candidates[i], data);
		xsdk_launch(candidates[i], data, strlen(data) + 1u);
	}
	xsdk_log_write("gow: relaunch failed");
#ifdef GOW_GPU
	if (g_gpu_kept)
		gxm_gpu_unlock(); /* the game goes on, without its sound */
	g_gpu_kept = false;
#endif
}

static void *menu_thread(void *arg)
{
	(void)arg;
	char launch[128] = {0};
	xsdk_launch_data(launch, sizeof launch - 1u);
	/* sceAppMgrLoadExec's path names the game: app0:GOW1.self or app0:GOW2.self; none is the collection menu */
	int game = strstr(launch, "GOW1") || strstr(launch, "gow1") ? 1 : strstr(launch, "GOW2") || strstr(launch, "gow2") ? 2 : 0;
	static const char *const programs[] = {"eboot", "gow1", "gow2"};
	static const char *const titles[] = {"the collection menu", "God of War", "God of War II"};
	static const char *const program_images[] = {"eboot.img", "gow1.img", "gow2.img"};
	const uint32_t entries[] = {GOW_MENU_ENTRY, GOW_GOW1_ENTRY, GOW_GOW2_ENTRY};
	const char *program = programs[game];
	log_memory("at start");
	/* English or Portuguese: the screen before the collection's start (or the choice the other XEX passed on) */
	gow_lang_choose(launch);
	uint32_t entry = entries[game];
	xsdk_log_write("gow: launch data \"%s\": starting %s", launch, program);
	/* GoW I runs in the collection's XEX, whose log (default.log) the menu's next start overwrites: the game's own
	 * file keeps it. GoW II has its XEX, and so its log, already. */
	if (game == 1)
		xsdk_log_rename("gow1.log");
	gow_vita_status_set("Loading %s...", titles[game]);
	if (!entry) {
		/* a game this XEX wasn't built with: back to the collection menu rather than a black screen */
		xsdk_log_write("gow: %s is not linked into this XEX; back to the menu", program);
		gow_vita_status_set("%s is not linked into this XEX", titles[game]);
		if (game)
			relaunch("");
		return 0;
	}
	if (!gow_vita_runtime_init()) {
		gow_vita_status_set("The Vita runtime didn't start");
		return 0;
	}
	if (!gow_vita_select_program(program)) {
		/* the game is in the other XEX (relaunch picks it) */
		xsdk_log_write("gow: %s is not linked into this XEX: starting the one that has it", program);
		gow_vita_status_set("Loading %s...", titles[game]);
		relaunch(game ? (game == 1 ? "app0:GOW1.self" : "app0:GOW2.self") : "");
		return 0;
	}
	gow_vita_load_exec_hook = relaunch;
	gxm_soft_preload();
	const char *const images[] = {program_images[game], "libc.img", "libfios2.img"};
	for (unsigned i = 0; i < 3; ++i) {
		if (!gow_vita_load_image(images[i])) {
			gow_vita_status_set("Missing %s beside the XEX", images[i]);
			return 0;
		}
	}
	log_memory("before the game starts");
	int r = gow_vita_boot(entry);
	gow_guest_memory_log();
	if (!r)
		gow_vita_status_set("module_start returned");
	return 0;
}
#endif

int main(void)
{
	xsdk_log_write("gow: Xbox 360 port bootstrap started");
	/* each line held the thread that logged it for milliseconds (the USB stick), several as a scene first shows */
	xsdk_log_set_async(true);
	const GowGameProfile *game = 0;
#if defined(GOW_ACTIVE_GAME_GOW2)
	game = gow2_profile();
#else
	game = gow1_profile();
#endif
	GowVitart vitart;
	if (!gow_vitart_init(&vitart, game)) {
		xsdk_log_write("gow: VITART initialization failed");
		return 1;
	}

	GowXbox360 platform;
	if (!gow_xbox360_init(&platform)) {
		xsdk_log_write("gow: Xbox 360 adaptation initialization failed");
		gow_xbox360_shutdown(&platform);
		gow_vitart_shutdown(&vitart);
		return 1;
	}

#if defined(GOW_MENU)
	pthread_t menu;
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 4u << 20); /* recompiled frames are large */
	if (pthread_create(&menu, &attr, menu_thread, 0))
		xsdk_log_write("gow: could not start the menu thread");
	pthread_attr_destroy(&attr);
#endif
	/* the watchdog: no new GXM frame for 20 s (the console once stopped before its first) dumps where each game thread
	 * is to the log, up to 5 times */
	uint64_t last_change = 0;
	unsigned last_frames = ~0u, dumps = 0;
	while (gow_xbox360_frame(&platform, game->title)) {
#if defined(GOW_MENU)
		uint64_t now = 0;
		KeQuerySystemTime(&now);
		static uint64_t awake_at, memory_at;
		if (now - awake_at > 300000000ull) { /* 30 s */
			awake_at = now;
			keep_awake();
		}
		if (!memory_at)
			memory_at = now;
		if (now - memory_at > 3000000000ull) { /* 5 minutes: whether a long session runs the console out of memory */
			memory_at = now;
			log_memory("now");
			gow_host_lazy_log();
		}
		unsigned frames = gow_hle_gxm_frames();
		if (frames != last_frames || !last_change) {
			last_frames = frames;
			last_change = now;
		} else if (now - last_change > 200000000ull && dumps < 5u) { /* 100 ns units: 20 s */
			char why[64];
			snprintf(why, sizeof why, "no frame for 20 s, %u frames drawn", frames);
			gow_vita_dump_threads(why);
			log_memory("at the watchdog");
			++dumps;
			last_change = now;
		}
#endif
	}

#if defined(GOW_MENU)
	quiet();
#endif
	gow_xbox360_shutdown(&platform);
	gow_vitart_shutdown(&vitart);
	xsdk_log_write("gow: bootstrap exited cleanly");
	return 0;
}
