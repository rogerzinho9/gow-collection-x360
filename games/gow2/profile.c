#include "../game_profile.h"

#if defined(GOW_HAS_RECOMPILED_GOW2)
extern GowRecompiledModule gow2_recompiled_module;
#define GOW2_MAIN_MODULE (&gow2_recompiled_module)
#else
#define GOW2_MAIN_MODULE 0
#endif

static const GowGameProfile g_profile = {
	.id = GOW_GAME_2,
	.short_name = "gow2",
	.title = "God of War II",
	.data_directory = "games/gow2",
	.main_module = GOW2_MAIN_MODULE,
};

const GowGameProfile *gow2_profile(void)
{
	return &g_profile;
}
