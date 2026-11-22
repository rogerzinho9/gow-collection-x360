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
#include "../runtime/vita/vita_runtime.h"

/* Etapa 3: the collection's menu (eboot.bin) with libc and libfios2, recompiled and linked into the XEX; their
 * images (eboot.img, libc.img, libfios2.img) and System.psarc sit beside the .xex. */
#include <string.h>
#include "xsdk/xam.h"

/* sceAppMgrLoadExec: the Vita replaces the process; here the XEX starts again with the chosen program as launch data */
static void relaunch(const char *path)
{
	xsdk_log_write("gow: relaunching for %s", path);
	xsdk_launch("game:\\gow_collection.xex", path, strlen(path) + 1u);
	xsdk_log_write("gow: relaunch failed");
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
	uint32_t entry = entries[game];
	xsdk_log_write("gow: launch data \"%s\": starting %s", launch, program);
	gow_vita_status_set("Loading %s...", titles[game]);
	if (!entry) {
		/* a game this XEX wasn't built with: back to the collection menu rather than a black screen */
		xsdk_log_write("gow: %s is not linked into this XEX; back to the menu", program);
		gow_vita_status_set("%s is not linked into this XEX", titles[game]);
		if (game)
			relaunch("");
		return 0;
	}
	if (!gow_vita_runtime_init() || !gow_vita_select_program(program)) {
		gow_vita_status_set("%s is not linked into this XEX", program);
		return 0;
	}
	gow_vita_load_exec_hook = relaunch;
	const char *const images[] = {program_images[game], "libc.img", "libfios2.img"};
	for (unsigned i = 0; i < 3; ++i) {
		if (!gow_vita_load_image(images[i])) {
			gow_vita_status_set("Missing %s beside the XEX", images[i]);
			return 0;
		}
	}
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
	while (gow_xbox360_frame(&platform, game->title)) {
	}

	gow_xbox360_shutdown(&platform);
	gow_vitart_shutdown(&vitart);
	xsdk_log_write("gow: bootstrap exited cleanly");
	return 0;
}
