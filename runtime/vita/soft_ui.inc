/* The Xbox buttons (graphics/xenos/gxm_gpu.h's gxm_gpu_button, _key, _trigger, _icon) drawn by the CPU, with the same
 * art and sizes: for tests on a PC (-DGOW_SOFT_UI), so that what the console shows in the game's prompts can be looked
 * at there. Included by gxm_soft.c. With a file called "pieces" in the working folder, the next frame's small 2D draws
 * are said in the log; while "raw" is there the game's own buttons stay, while "up" is there the 2D pieces are 120 lines
 * higher (a quick time event's clip in a message falls under the screen). */
#include <unistd.h>
typedef struct { uint32_t clip_x0, clip_y0, clip_x1, clip_y1; } GxmGpuDraw;
extern const unsigned gow_xbox_button_size, gow_xbox_key_w, gow_xbox_key_h, gow_xbox_trigger_size;
extern const uint32_t gow_xbox_buttons[], gow_xbox_keys[], gow_xbox_triggers[];
static GxmSoftState *g_ui_s;
static bool g_ui_raw;
static bool ui_test_files(void)
{
	static uint32_t frame;
	static bool up;
	if (frame != g_frame) {
		frame = g_frame;
		up = !access("up", F_OK);
		g_ui_raw = !access("raw", F_OK);
	}
	return up;
}
static void put_px(GxmSoftState *s, int x, int y, uint32_t rgb, uint32_t a);

static void ui_image(const uint32_t *img, unsigned w, unsigned h, float x0, float y0, float x1, float y1, float alpha)
{
	alpha = fminf(fmaxf(alpha, 0.f), 1.f);
	for (int y = (int)floorf(y0); y < (int)ceilf(y1); ++y)
		for (int x = (int)floorf(x0); x < (int)ceilf(x1); ++x) {
			float u = ((float)x + 0.5f - x0) / (x1 - x0), v = ((float)y + 0.5f - y0) / (y1 - y0);
			if (u < 0.f || v < 0.f || u >= 1.f || v >= 1.f)
				continue;
			uint32_t p = img ? img[(unsigned)(v * (float)h) * w + (unsigned)(u * (float)w)] : 0xFFFFFFFFu;
			put_px(g_ui_s, x, y, (p & 255u) << 16 | (p & 0xFF00u) | (p >> 16 & 255u), (uint32_t)((float)(p >> 24) * alpha));
		}
}

static void gxm_gpu_button(float x0, float y0, float x1, float y1, int button, float alpha, const GxmGpuDraw *st)
{
	float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f, r = fmaxf(((x1 - x0) + (y1 - y0)) * 0.25f, 3.f) * 1.2f + 1.f;
	unsigned n = gow_xbox_button_size;
	(void)st;
	if (button >= 0)
		ui_image(gow_xbox_buttons + (size_t)button * n * n, n, n, cx - r, cy - r, cx + r, cy + r, alpha);
}

static void gxm_gpu_key(float x0, float y0, float x1, float y1, int key, float alpha, const GxmGpuDraw *st)
{
	float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f, hh = (y1 - y0) * 0.8f + 2.f, hw = hh * 2.f;
	(void)st;
	ui_image(gow_xbox_keys + (size_t)(key & 1) * gow_xbox_key_w * gow_xbox_key_h, gow_xbox_key_w, gow_xbox_key_h, cx - hw,
		cy - hh, cx + hw, cy + hh, alpha);
}

static void gxm_gpu_trigger(float x0, float y0, float x1, float y1, int which, float alpha, const GxmGpuDraw *st)
{
	float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f, h = fmaxf(x1 - x0, y1 - y0) * 0.5f;
	unsigned n = gow_xbox_trigger_size;
	(void)st;
	ui_image(gow_xbox_triggers + (size_t)(which & 1) * n * n, n, n, cx - h, cy - h, cx + h, cy + h, alpha);
}

static void ui_dots(float cx, float cy, float a, float ring, float spin)
{
	float head = spin - floorf(spin), dot = ring * 0.11f + 0.8f;
	for (int k = 0; k < 12; ++k) {
		float at = (float)k / 12.f, behind = head - at;
		behind -= floorf(behind);
		float da = a * (0.18f + 0.82f * (1.f - behind) * (1.f - behind) * (1.f - behind));
		float x = cx + ring * sinf(at * 6.2831853f), y = cy - ring * cosf(at * 6.2831853f);
		ui_image(0, 1, 1, x - dot, y - dot, x + dot, y + dot, da);
	}
}

static void gxm_gpu_icon(float cx, float cy, float rx, float ry, int kind, int which, float alpha, float ring, float spin,
	const GxmGpuDraw *st)
{
	float sx = kind ? 1.f : 1.2f;
	unsigned n = kind ? gow_xbox_trigger_size : gow_xbox_button_size;
	(void)st;
	ui_image((kind ? gow_xbox_triggers : gow_xbox_buttons) + (size_t)which * n * n, n, n, cx - rx * sx, cy - ry * sx,
		cx + rx * sx, cy + ry * sx, alpha);
	if (ring > 0.f)
		ui_dots(cx, cy, alpha, ring, spin);
}

static void gxm_gpu_controls(float x0, float y0, float x1, float y1, const GxmGpuDraw *st)
{
	(void)x0; (void)y0; (void)x1; (void)y1; (void)st;
}
static uint32_t gxm_gpu_frame(void) { return g_frame; }
