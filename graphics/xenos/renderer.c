#include "renderer.h"
#if defined(GOW_MENU)
#include "../../runtime/vita/vita_runtime.h"
#include "../../memory/guest_memory.h"
#include "../../../xsdk/tests/tiled_index.h"

/* The Vita's frame (sceDisplaySetFrameBuf: 32-bit pixels, R in the low byte, in guest memory) scaled by the CPU into
 * the front buffer, which is 32x32-tiled 0xAARRGGBB, byte-swapped. */
static bool show_vita_frame(volatile uint32_t *pixels, uint32_t width, uint32_t height)
{
	uint32_t base, pitch, w, h;
	if (!pixels || !gow_hle_display_frame(&base, &pitch, &w, &h) || !w || !h || !pitch)
		return false;
	if (!gow_guest_range_valid(base, pitch * h * 4u))
		return false;
	/* each front buffer is rewritten only when the Vita shows a new frame: the scaling copy is a whole screen of
	 * guest reads, and every vsync it ran took time from the game */
	static volatile uint32_t *buffer_of[4];
	static uint32_t frame_of[4];
	uint32_t id = gow_hle_display_frame_id(), slot = 0;
	while (slot < 3u && buffer_of[slot] && buffer_of[slot] != pixels)
		++slot;
	if (buffer_of[slot] == pixels && frame_of[slot] == id)
		return true;
	buffer_of[slot] = pixels;
	frame_of[slot] = id;
	static uint32_t xmap[1920];
	for (uint32_t x = 0; x < width && x < 1920u; ++x)
		xmap[x] = x * w / width;
	for (uint32_t y = 0; y < height; ++y) {
		uint32_t row = base + (y * h / height) * pitch * 4u;
		for (uint32_t x = 0; x < width; ++x) {
			uint32_t v = RD32(row + xmap[x] * 4u);
			uint32_t argb = 0xFF000000u | (v & 0xFFu) << 16 | (v & 0xFF00u) | ((v >> 16) & 0xFFu);
			pixels[tiled_index(x, y, width)] = __builtin_bswap32(argb);
		}
	}
	__asm__ volatile("sync" ::: "memory");
	return true;
}
#endif

#include <string.h>

#include "xsdk/gpu.h"
#include "xsdk/log.h"
#include "xsdk/present.h"
#include "xsdk/text.h"
#include "xsdk/thread.h"
#ifdef GOW_GPU
#include "gxm_gpu.h"
#endif

enum {
	GOW_BUFFER_COUNT = 3,
	GOW_SWAP_INTERVAL = 1,
	GOW_WAIT_TIMEOUT_MS = 5000,
	GOW_CLEAR_ARGB = 0xFF000000,
	GOW_TEXT_WHITE = 0xFFF0F0F0,
	GOW_TEXT_GOLD = 0xFFE5B94F,
	GOW_TEXT_GREEN = 0xFF78D2A0,
	GOW_TEXT_SCALE = 2,
	GOW_LEFT_MARGIN = 64,
	GOW_TITLE_Y = 96,
	GOW_BODY_Y = 176,
	GOW_FOOTER_Y = 624,
};

static bool g_text_open;
static bool g_present_open;
static bool g_first_frame;
static bool g_gpu_open;

bool gow_xenos_renderer_init(GowXenosRenderer *renderer)
{
	if (!renderer)
		return false;
	memset(renderer, 0, sizeof *renderer);
	g_text_open = false;
	g_present_open = false;
	g_first_frame = true;
	g_gpu_open = false;

	NTSTATUS status = xsdk_gpu_open();
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("gow: Xenos GPU init failed: 0x%08X", (unsigned)status);
		return false;
	}
	g_gpu_open = true;
	status = xsdk_text_open();
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("gow: Xenos text renderer init failed: 0x%08X", (unsigned)status);
		gow_xenos_renderer_shutdown(renderer);
		return false;
	}
	g_text_open = true;
	status = xsdk_present_open(XSDK_DISPLAY_720P, GOW_BUFFER_COUNT, GOW_SWAP_INTERVAL,
		&renderer->width, &renderer->height);
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("gow: Xenos display init failed: 0x%08X", (unsigned)status);
		gow_xenos_renderer_shutdown(renderer);
		return false;
	}
	g_present_open = true;
	renderer->initialized = true;
#ifdef GOW_GPU
	if (!gxm_gpu_init(renderer->width, renderer->height))
		xsdk_log_write("gow: GXM draws stay on the CPU rasterizer");
#endif
	xsdk_log_write("gow: Xenos renderer initialized at %ux%u", (unsigned)renderer->width,
		(unsigned)renderer->height);
	return true;
}

static void renderer_frame(GowXenosRenderer *renderer, const char *game_title);

void gow_xenos_renderer_frame(GowXenosRenderer *renderer, const char *game_title)
{
	if (!renderer || !renderer->initialized || !g_present_open || !g_text_open)
		return;
#ifdef GOW_GPU
	/* once the game draws on the GPU, it presents its own frames (graphics/xenos/gxm_gpu.c) */
	if (gxm_gpu_active()) {
		xsdk_thread_sleep(16);
		return;
	}
	gxm_gpu_lock();
	int sel = 0;
#if defined(GOW_MENU)
	if (gow_lang_screen(&sel) && gxm_gpu_language_screen(sel))
		;
	else
#endif
	if (!gxm_gpu_active())
		renderer_frame(renderer, game_title);
	gxm_gpu_unlock();
#else
	renderer_frame(renderer, game_title);
#endif
}

static void renderer_frame(GowXenosRenderer *renderer, const char *game_title)
{

	uint32_t address = 0;
	const NTSTATUS status = xsdk_present_begin(&address, GOW_WAIT_TIMEOUT_MS);
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("gow: Xenos frame begin failed: 0x%08X", (unsigned)status);
		return;
	}

#if defined(GOW_MENU)
	/* once the menu shows frames, the screen is the Vita's */
	if (show_vita_frame(xsdk_present_pixels(address), renderer->width, renderer->height)) {
		xsdk_present_end();
		return;
	}
#endif
	xsdk_gpu_set_target(renderer->width, renderer->height);
	g_first_frame = false;
#if !defined(GOW_MENU)
	/* the bootstrap build (no game linked) says so on screen; with the game, the screen stays black until its
	 * first frame: only the original game's menus are shown */
	xsdk_text_draw(GOW_LEFT_MARGIN, GOW_TITLE_Y, GOW_TEXT_SCALE, GOW_TEXT_GOLD, "GOD OF WAR COLLECTION");
	xsdk_text_draw(GOW_LEFT_MARGIN, GOW_BODY_Y + 36, 1, GOW_TEXT_GREEN,
		game_title ? game_title : "No game profile selected");
	xsdk_text_draw(GOW_LEFT_MARGIN, GOW_BODY_Y + 72, 1, GOW_TEXT_WHITE, "Translated game module is not linked yet.");
	xsdk_text_draw(GOW_LEFT_MARGIN, GOW_FOOTER_Y, 1, GOW_TEXT_WHITE, "Press Back to exit.");
#else
	(void)game_title;
#endif
	xsdk_gpu_resolve(address, renderer->width, renderer->height, GOW_CLEAR_ARGB);
	xsdk_present_end();
}

void gow_xenos_renderer_shutdown(GowXenosRenderer *renderer)
{
	if (g_present_open) {
		xsdk_present_close();
		g_present_open = false;
	}
	if (g_text_open) {
		xsdk_text_close();
		g_text_open = false;
	}
	if (renderer)
		memset(renderer, 0, sizeof *renderer);
	if (g_gpu_open) {
		const NTSTATUS status = xsdk_gpu_close();
		if (!NT_SUCCESS(status))
			xsdk_log_write("gow: Xenos GPU shutdown failed: 0x%08X", (unsigned)status);
		g_gpu_open = false;
	}
}
