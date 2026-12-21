/* The port's own words on the screen ("= Collection Menu" on the title screens, the controls screen's actions) in the
 * game's letters and in the player's language, put together from the font read by pack_load (the user's own
 * xbox_font_gow1.bin / _gow2.bin: the two games lay it out the same way). Here are only the letters' places in it.
 * Included by gxm_soft.c.
 * (21 December, the user: "make the texts the same style": the label had a letter of its own beside the game's, and the
 * controls screen was in English whatever the language.) */
typedef struct {
	uint16_t ch;             /* Latin-1; a lower case letter is the font's small capital */
	int16_t x0, y0, x1, y1;  /* in the 1024 x 1024 font */
	int16_t base;            /* the baseline's row */
} UiGlyph;
static const UiGlyph g_ui_glyphs[] = {
	{'M', 172, 3, 288, 106, 80}, {'G', 856, 3, 956, 106, 80}, {'F', 812, 117, 884, 220, 194}, {'P', 888, 117, 966, 220, 194}, {'R', 292, 225, 396, 326, 302},
	{'A', 524, 616, 622, 693, 692}, {'O', 413, 616, 515, 693, 692}, {'H', 632, 616, 732, 693, 692}, {'W', 264, 616, 404, 692, 692},
	{'N', 848, 616, 944, 693, 692}, {'U', 4, 703, 100, 780, 779}, {'D', 212, 703, 304, 781, 779}, {'C', 312, 703, 398, 780, 779},
	{'T', 695, 704, 777, 780, 779}, {'B', 880, 703, 960, 781, 779}, {'E', 4, 787, 84, 865, 864}, {'J', 488, 787, 556, 865, 864},
	{'S', 563, 787, 632, 865, 864}, {'I', 912, 787, 956, 865, 864},
	{'a', 292, 872, 372, 933, 932}, {'b', 156, 947, 220, 1009, 1008}, {'c', 820, 871, 889, 933, 932}, {'d', 900, 871, 972, 933, 932},
	{'e', 228, 947, 293, 1009, 1008}, {'f', 4, 616, 65, 696, 677}, {'g', 464, 440, 544, 520, 501}, {'h', 380, 871, 460, 933, 932},
	{'i', 496, 947, 536, 1009, 1008}, {'j', 435, 947, 488, 1009, 1008}, {'k', 408, 703, 492, 780, 764}, {'l', 300, 947, 364, 1009, 1008},
	{'m', 896, 335, 989, 416, 396}, {'n', 468, 871, 548, 933, 932}, {'o', 200, 871, 282, 933, 932}, {'p', 584, 528, 648, 608, 589},
	{'q', 5, 440, 86, 520, 501}, {'r', 504, 703, 588, 780, 764}, {'s', 371, 947, 428, 1009, 1008}, {'t', 3, 947, 69, 1008, 1008},
	{'u', 556, 871, 636, 933, 932}, {'v', 644, 871, 724, 932, 932}, {'w', 80, 871, 192, 932, 932}, {'y', 268, 528, 344, 608, 589},
	{0xE2, 728, 440, 808, 521, 520}, {0xFA, 4, 528, 84, 609, 608}, {0xF3, 189, 440, 270, 521, 520},
	{'=', 743, 948, 808, 984, 994}, {'/', 110, 4, 163, 108, 92}, {'+', 4, 872, 70, 940, 938},
};
#define UI_SPACE 38
#define UI_WIDE 1.36f /* the games draw their letters this much wider than the font has them */

static const UiGlyph *ui_glyph(uint32_t ch)
{
	for (unsigned i = 0; i < sizeof g_ui_glyphs / sizeof g_ui_glyphs[0]; ++i)
		if (g_ui_glyphs[i].ch == ch)
			return &g_ui_glyphs[i];
	return 0;
}

/* the width of text (Latin-1) with the font's rows scaled by sy and its columns by sx */
static float ui_text_width(const char *text, float sx)
{
	float w = 0.f;
	for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
		const UiGlyph *g = ui_glyph(*p);
		w += (g ? (float)(g->x1 - g->x0) + 1.f : (float)UI_SPACE) * sx;
	}
	return w;
}

/* a pixel of the overlay's images (0xAABBGGRR, straight alpha): colour rgb (0xBBGGRR) over it with coverage a */
static void ui_over(uint32_t *px, uint32_t rgb, float a)
{
	if (a <= 0.002f)
		return;
	a = a > 1.f ? 1.f : a;
	float da = (float)(*px >> 24) * (1.f / 255.f), oa = a + da * (1.f - a);
	uint32_t o = (uint32_t)(oa * 255.f + 0.5f) << 24;
	for (int k = 0; k < 24; k += 8) {
		float c = ((float)((rgb >> k) & 255u) * a + (float)((*px >> k) & 255u) * da * (1.f - a)) / oa;
		o |= (uint32_t)(c + 0.5f) << k;
	}
	*px = o;
}

/* text from x along the baseline at y; grown by `grow` pixels all around for its dark edge */
static void ui_text(uint32_t *img, int w, int h, float x, float y, float sx, float sy, const char *text, uint32_t rgb,
	float alpha, float grow)
{
	const float k = (float)g_pack.w / 1024.f;
	for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
		const UiGlyph *g = ui_glyph(*p);
		if (!g) {
			x += (float)UI_SPACE * sx;
			continue;
		}
		float gw = (float)(g->x1 - g->x0) * sx, top = y - (float)(g->base - g->y0) * sy, gh = (float)(g->y1 - g->y0) * sy;
		for (int py = (int)floorf(top - grow - 1.f); py <= (int)ceilf(top + gh + grow); ++py)
			for (int px = (int)floorf(x - grow - 1.f); px <= (int)ceilf(x + gw + grow); ++px) {
				if (px < 0 || py < 0 || px >= w || py >= h)
					continue;
				float cover = 0.f;
				const int r = grow > 0.f ? 1 : 0;
				for (int oy = -r; oy <= r; ++oy)
					for (int ox = -r; ox <= r; ++ox) {
						float sum = 0.f;
						for (int j = 0; j < 3; ++j)
							for (int i = 0; i < 3; ++i) {
								float fx = ((float)px + ((float)i + 0.5f) / 3.f + (float)ox * grow - x) / sx;
								float fy = ((float)py + ((float)j + 0.5f) / 3.f + (float)oy * grow - top) / sy;
								if (fx < 0.f || fy < 0.f || fx >= (float)(g->x1 - g->x0) || fy >= (float)(g->y1 - g->y0))
									continue;
								uint32_t tx = (uint32_t)(((float)g->x0 + fx) * k), ty = (uint32_t)(((float)g->y0 + fy) * k);
								if (tx < g_pack.w && ty < g_pack.h)
									sum += (float)(g_pack.rgba[ty * g_pack.w + tx] >> 24);
							}
						cover = fmaxf(cover, sum * (1.f / (9.f * 255.f)));
					}
				ui_over(&img[py * w + px], rgb, cover * alpha);
			}
		x += gw + sx;
	}
}

/* a line `wide` pixels thick */
static void ui_line(uint32_t *img, int w, int h, float x0, float y0, float x1, float y1, float wide, uint32_t rgb)
{
	float dx = x1 - x0, dy = y1 - y0, l2 = dx * dx + dy * dy;
	for (int py = (int)(fminf(y0, y1) - wide - 1.f); py <= (int)(fmaxf(y0, y1) + wide + 1.f); ++py)
		for (int px = (int)(fminf(x0, x1) - wide - 1.f); px <= (int)(fmaxf(x0, x1) + wide + 1.f); ++px) {
			if (px < 0 || py < 0 || px >= w || py >= h)
				continue;
			float cx = (float)px + 0.5f - x0, cy = (float)py + 0.5f - y0, t = l2 > 0.f ? (cx * dx + cy * dy) / l2 : 0.f;
			t = fminf(fmaxf(t, 0.f), 1.f);
			float ex = cx - t * dx, ey = cy - t * dy;
			ui_over(&img[py * w + px], rgb, wide * 0.5f + 0.5f - sqrtf(ex * ex + ey * ey));
		}
}

/* "= Collection Menu" in a cleared w x h image, as wide as asked for on the screen (sw x sh pixels); false: no font */
bool gow_ui_return_label(uint32_t *img, int w, int h, int language);
bool gow_ui_return_label(uint32_t *img, int w, int h, int language)
{
	static const char *const text[3] = {"= Collection Menu", "= Menu da Colet\xE2nea", "= Men\xFA de la Colecci\xF3n"};
	const char *t = text[language < 0 || language > 2 ? 0 : language];
	pack_load();
	if (!g_pack.rgba)
		return false;
	memset(img, 0, (size_t)w * (size_t)h * 4u);
	float sy = 0.265f, sx = sy * UI_WIDE * 0.95f, tw = ui_text_width(t, sx), room = (float)w - 12.f;
	if (tw > room)
		sx *= room / tw;
	ui_text(img, w, h, 6.f, 44.f, sx, sy, t, 0x000000u, 1.f, 1.5f);
	ui_text(img, w, h, 6.f, 44.f, sx, sy, t, 0xFFFFFFu, 1.f, 0.f);
	return true;
}

/* the controls screen's actions, on their leader lines, over the controller's picture (1024 x 576, make_xbox_ui.py) */
bool gow_ui_controls(uint32_t *img, int w, int h, int language);
bool gow_ui_controls(uint32_t *img, int w, int h, int language)
{
	extern const float gow_xbox_controls_parts[13][2];
	static const struct {
		const char *text[3];
		int16_t x, y; /* the text's left end, or its right one; its underline's row */
		bool right;
	} lab[13] = {
		{{"Magic", "Magia", "Magia"}, 28, 62, false},
		{{"Block", "Defender", "Bloquear"}, 28, 124, false},
		{{"Walk / Run", "Andar / Correr", "Andar / Correr"}, 28, 242, false},
		{{"Change Magic", "Trocar Magia", "Cambiar Magia"}, 28, 432, false},
		{{"Interact", "Interagir", "Interactuar"}, 996, 62, true},
		{{"Push", "Empurrar", "Empujar"}, 996, 124, true},
		{{"Heavy Attack", "Ataque Forte", "Ataque Fuerte"}, 996, 202, true},
		{{"Grab", "Agarrar", "Agarrar"}, 996, 264, true},
		{{"Attack", "Ataque", "Ataque"}, 996, 326, true},
		{{"Jump", "Pular", "Saltar"}, 996, 388, true},
		{{"Roll / Evade", "Rolar / Esquivar", "Rodar / Esquivar"}, 996, 462, true},
		{{"Menus", "Menus", "Menus"}, 362, 52, false},
		{{"Pause", "Pausa", "Pausa"}, 662, 52, true},
	};
	const uint32_t gold = 0x8CC4E8u; /* 0xBBGGRR */
	pack_load();
	if (!g_pack.rgba)
		return false;
	const int l = language < 0 || language > 2 ? 0 : language;
	const float sy = 0.27f, sx = sy * UI_WIDE * 0.86f;
	for (int i = 0; i < 13; ++i) {
		float tw = ui_text_width(lab[i].text[l], sx), x0 = lab[i].right ? (float)lab[i].x - tw : (float)lab[i].x, x1 = x0 + tw;
		float uy = (float)lab[i].y, ex = gow_xbox_controls_parts[i][0], ey = gow_xbox_controls_parts[i][1];
		ui_line(img, w, h, x0, uy, x1, uy, 2.f, gold);
		ui_line(img, w, h, lab[i].right ? x0 : x1, uy, ex, ey, 1.5f, gold);
		ui_line(img, w, h, ex, ey, ex, ey, 8.f, gold);
		ui_text(img, w, h, x0, uy - 8.f, sx, sy, lab[i].text[l], 0x000000u, 0.85f, 1.5f);
		ui_text(img, w, h, x0, uy - 8.f, sx, sy, lab[i].text[l], gold, 1.f, 0.f);
	}
	/* LS + RS, drawn at the bottom left in the picture */
	static const char *const rage[3] = {"Rage", "F\xFAria", "Furia"};
	ui_text(img, w, h, 190.f, 534.f, sx, sy, rage[l], 0x000000u, 0.85f, 1.5f);
	ui_text(img, w, h, 190.f, 534.f, sx, sy, rage[l], gold, 1.f, 0.f);
	return true;
}
