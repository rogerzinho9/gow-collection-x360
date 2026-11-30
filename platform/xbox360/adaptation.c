#include <math.h>
#include "adaptation.h"
#ifdef GOW_GPU
#include "../../graphics/xenos/gxm_gpu.h"
#endif

#include <string.h>

#include "xsdk/kernel.h"
#include "xsdk/log.h"

#if defined(GOW_MENU)
#include "../../runtime/vita/vita_runtime.h"

/* Xbox pad -> Vita buttons (SCE_CTRL_*): A cross, B circle, X square, Y triangle, Start, Back select, d-pad, LB/RB */
static uint32_t vita_buttons(uint32_t x)
{
	uint32_t v = 0;
	if (x & INPUT_GAMEPAD_A) v |= 0x4000u;
	if (x & INPUT_GAMEPAD_B) v |= 0x2000u;
	if (x & INPUT_GAMEPAD_X) v |= 0x8000u;
	if (x & INPUT_GAMEPAD_Y) v |= 0x1000u;
	if (x & INPUT_GAMEPAD_START) v |= 0x0008u;
	if (x & INPUT_GAMEPAD_BACK) v |= 0x0001u; /* Select */
	if (x & INPUT_GAMEPAD_DPAD_UP) v |= 0x0010u;
	if (x & INPUT_GAMEPAD_DPAD_RIGHT) v |= 0x0020u;
	if (x & INPUT_GAMEPAD_DPAD_DOWN) v |= 0x0040u;
	if (x & INPUT_GAMEPAD_DPAD_LEFT) v |= 0x0080u;
	if (x & INPUT_GAMEPAD_LEFT_SHOULDER) v |= 0x0100u;
	if (x & INPUT_GAMEPAD_RIGHT_SHOULDER) v |= 0x0200u;
	return v;
}

/* Xbox stick (-32768..32767, y up) -> Vita (0..255, 128 centred, y down) */
static uint8_t stick(int v, bool flip)
{
	int u = (v + 32768) >> 8;
	if (u > 255)
		u = 255;
	return (uint8_t)(flip ? 255 - u : u);
}

/* a stick's x, y with Microsoft's dead zone (radial; 7849 left, 8689 right) and the rest stretched back to the full
 * range: a pad at rest reads up to a few thousand off centre, which the game took as a push (its menu kept moving
 * the selection and replaying its text's fade-in: letters flickering) */
static void dead_zone(int16_t x, int16_t y, int zone, int *ox, int *oy)
{
	float fx = (float)x, fy = (float)y, m = sqrtf(fx * fx + fy * fy);
	if (m <= (float)zone) {
		*ox = *oy = 0;
		return;
	}
	float k = (m > 32767.f ? 32767.f : m) - (float)zone;
	k = k / (32767.f - (float)zone) * 32767.f / m;
	*ox = (int)(fx * k);
	*oy = (int)(fy * k);
}
#endif

bool gow_xbox360_init(GowXbox360 *platform)
{
	if (!platform)
		return false;
	memset(platform, 0, sizeof *platform);
	if (!gow_xenos_renderer_init(&platform->renderer))
		return false;
	xsdk_log_write("gow: Xbox 360 adaptation online (Xenon CPU + Xenos GPU)");
	return true;
}

bool gow_xbox360_frame(GowXbox360 *platform, const char *game_title)
{
	if (!platform || !platform->renderer.initialized)
		return false;

	INPUT_STATE input = { 0 };
	bool have = XamInputGetState(0, 0, &input) == ERROR_SUCCESS;
#if defined(GOW_MENU)
	/* Back is the Vita's Select; Back + Start leaves */
	uint32_t b = have ? input.gamepad.buttons : 0;
#ifdef GOW_GPU
	{
		/* the debug tool (graphics/xenos/gxm_gpu.c): Back + LB shows or hides its overlay, Back + RB the next mode,
		 * Back + X the one before; held so, the game sees neither Back nor the other button */
		static uint32_t was;
		bool back = (b & INPUT_GAMEPAD_BACK) != 0;
		uint32_t keys = b & (INPUT_GAMEPAD_LEFT_SHOULDER | INPUT_GAMEPAD_RIGHT_SHOULDER | INPUT_GAMEPAD_X);
		if (back && keys) {
			uint32_t pressed = keys & ~was;
			if (pressed & INPUT_GAMEPAD_LEFT_SHOULDER)
				gxm_gpu_overlay_toggle();
			if (pressed & INPUT_GAMEPAD_RIGHT_SHOULDER)
				gxm_gpu_overlay_mode_step(1);
			if (pressed & INPUT_GAMEPAD_X)
				gxm_gpu_overlay_mode_step(-1);
			b &= ~(INPUT_GAMEPAD_BACK | keys);
		}
		was = back ? keys : 0;
	}
#endif
	uint32_t vb = vita_buttons(b);
	{
		/* Back (Select) during a movie also skips it */
		static bool back_was;
		bool back = (b & INPUT_GAMEPAD_BACK) && !(b & INPUT_GAMEPAD_START);
		if (back && !back_was)
			gow_hle_video_skip();
		back_was = back;
	}

	/* the Vita's touch actions on the triggers and the sticks (the user's mapping): LT is L with the rear panel
	 * touched (magic), RT is R with the front screen touched (objects), LS + RS pressed both panels (Rage of the
	 * Gods) */
	bool lt = have && input.gamepad.left_trigger > 64, rt = have && input.gamepad.right_trigger > 64;
	bool rage = (b & INPUT_GAMEPAD_LEFT_THUMB) && (b & INPUT_GAMEPAD_RIGHT_THUMB);
	if (lt) vb |= 0x0100u;
	if (rt) vb |= 0x0200u;
	gow_hle_touch_set(rt || rage, lt || rage);
	gow_hle_ctrl_set_buttons(vb);
	if (have) {
		int lx, ly, rx, ry;
		dead_zone(input.gamepad.thumb_lx, input.gamepad.thumb_ly, 7849, &lx, &ly);
		dead_zone(input.gamepad.thumb_rx, input.gamepad.thumb_ry, 8689, &rx, &ry);
		{
			/* raw readings off centre, said now and then (diagnostics) */
			static unsigned said;
			int ax = input.gamepad.thumb_lx, ay = input.gamepad.thumb_ly;
			if ((ax > 2000 || ax < -2000 || ay > 2000 || ay < -2000) && said < 20u) {
				++said;
				xsdk_log_write("gow: left stick at %d, %d (to the game: %d, %d)", ax, ay, lx, ly);
			}
		}
		gow_hle_ctrl_set_sticks(stick(lx, false), stick(ly, true), stick(rx, false), stick(ry, true));
	} else
		gow_hle_ctrl_set_sticks(128, 128, 128, 128);
	if ((b & INPUT_GAMEPAD_BACK) && (b & INPUT_GAMEPAD_START))
		return false;
#else
	if (have && (input.gamepad.buttons & INPUT_GAMEPAD_BACK) != 0)
		return false;
#endif

	gow_xenos_renderer_frame(&platform->renderer, game_title);
	return true;
}

void gow_xbox360_shutdown(GowXbox360 *platform)
{
	if (!platform)
		return;
	gow_xenos_renderer_shutdown(&platform->renderer);
}
