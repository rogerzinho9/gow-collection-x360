/* The Xbox buttons (graphics/xenos/gxm_gpu.h's gxm_gpu_button, _key, _trigger, _icon) drawn by the CPU, with the same
 * art and sizes: for tests on a PC (-DGOW_SOFT_UI), so that what the console shows in the game's prompts can be looked
 * at there. Included by gxm_soft.c. With a file called "pieces" in the working folder, the next frame's small 2D draws
 * are said in the log; while "raw" is there the game's own buttons stay, while "up" is there the 2D pieces are 120 lines
 * higher (a quick time event's clip in a message falls under the screen). */
#include <unistd.h>
typedef struct { uint32_t clip_x0, clip_y0, clip_x1, clip_y1; bool depth_test; } GxmGpuDraw;
extern const unsigned gow_xbox_button_size, gow_xbox_key_w, gow_xbox_key_h, gow_xbox_trigger_size, gow_xbox_name_w, gow_xbox_name_h;
extern const uint32_t gow_xbox_buttons[], gow_xbox_keys[], gow_xbox_triggers[], gow_xbox_names[];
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

static float g_ui_z = -2.f; /* > -2: ui_image's window depth, hidden by what's nearer */
static void ui_image(const uint32_t *img, unsigned w, unsigned h, float x0, float y0, float x1, float y1, float alpha)
{
	alpha = fminf(fmaxf(alpha, 0.f), 1.f);
	for (int y = (int)floorf(y0); y < (int)ceilf(y1); ++y)
		for (int x = (int)floorf(x0); x < (int)ceilf(x1); ++x) {
			float u = ((float)x + 0.5f - x0) / (x1 - x0), v = ((float)y + 0.5f - y0) / (y1 - y0);
			if (u < 0.f || v < 0.f || u >= 1.f || v >= 1.f)
				continue;
			if (g_ui_z > -2.f && g_ui_s->depth && x >= 0 && y >= 0 && (uint32_t)x < g_ui_s->depth_w &&
				(uint32_t)y < g_ui_s->target_height && g_ui_s->depth[(uint32_t)y * g_ui_s->depth_w + (uint32_t)x] < g_ui_z)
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
	ui_image(gow_xbox_triggers + (size_t)(which & 3) * n * n, n, n, cx - h, cy - h, cx + h, cy + h, alpha);
}

static void gxm_gpu_icon(float cx, float cy, float rx, float ry, int kind, int which, float alpha, float z,
	const GxmGpuDraw *st)
{
	float sx = kind ? 1.f : 1.2f;
	unsigned n = kind ? gow_xbox_trigger_size : gow_xbox_button_size;
	g_ui_z = st->depth_test ? z : -2.f;
	ui_image((kind ? gow_xbox_triggers : gow_xbox_buttons) + (size_t)which * n * n, n, n, cx - rx * sx, cy - ry * sx,
		cx + rx * sx, cy + ry * sx, alpha);
	g_ui_z = -2.f;
}

static void gxm_gpu_name(float x0, float y0, float x1, float y1, int which, float alpha, const GxmGpuDraw *st)
{
	(void)st;
	ui_image(gow_xbox_names + (size_t)(which & 1) * gow_xbox_name_w * gow_xbox_name_h, gow_xbox_name_w, gow_xbox_name_h, x0,
		y0, x1, y1, alpha);
}

static void gxm_gpu_return_label(float x0, float y0, float x1, float y1, int language, float alpha, const GxmGpuDraw *st)
{
	extern const unsigned gow_xbox_return_w, gow_xbox_return_h;
	extern const uint32_t gow_xbox_returns[];
	const uint32_t n = gow_xbox_return_w * gow_xbox_return_h;
	static uint32_t *img;
	(void)st;
	if (!img && (img = malloc(n * 4u)) && !gow_ui_return_label(img, (int)gow_xbox_return_w, (int)gow_xbox_return_h, language))
		memcpy(img, gow_xbox_returns + (size_t)language * n, n * 4u);
	ui_image(img, gow_xbox_return_w, gow_xbox_return_h, x0, y0, x1, y1, alpha);
}

static void gxm_gpu_controls(float x0, float y0, float x1, float y1, int language, const GxmGpuDraw *st)
{
	extern const unsigned gow_xbox_controls_w, gow_xbox_controls_h;
	extern const uint32_t gow_xbox_controls[];
	const uint32_t n = gow_xbox_controls_w * gow_xbox_controls_h;
	static uint32_t *img;
	(void)st;
	if (!img && (img = malloc(n * 4u))) {
		memcpy(img, gow_xbox_controls, n * 4u);
		gow_ui_controls(img, (int)gow_xbox_controls_w, (int)gow_xbox_controls_h, language);
	}
	ui_image(img, gow_xbox_controls_w, gow_xbox_controls_h, x0, y0, x1, y1, 1.f);
}
static uint32_t gxm_gpu_frame(void) { return g_frame; }
