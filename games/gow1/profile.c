#include "../game_profile.h"

#if defined(GOW_HAS_RECOMPILED_GOW1)
extern GowRecompiledModule gow1_recompiled_module;
#define GOW1_MAIN_MODULE (&gow1_recompiled_module)
#else
#define GOW1_MAIN_MODULE 0
#endif

static const GowGameProfile g_profile = {
	.id = GOW_GAME_1,
	.short_name = "gow1",
	.title = "God of War",
	.data_directory = "games/gow1",
	.main_module = GOW1_MAIN_MODULE,
};

const GowGameProfile *gow1_profile(void)
{
	return &g_profile;
}
