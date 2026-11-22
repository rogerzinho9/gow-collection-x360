#ifndef GOW_GAME_PROFILE_H
#define GOW_GAME_PROFILE_H

#include <stdint.h>
#include "../runtime/recompiler/module.h"

typedef enum {
	GOW_GAME_1 = 1,
	GOW_GAME_2 = 2,
} GowGameId;

typedef struct {
	GowGameId id;
	const char *short_name;
	const char *title;
	const char *data_directory;
	const GowRecompiledModule *main_module;
} GowGameProfile;

const GowGameProfile *gow1_profile(void);
const GowGameProfile *gow2_profile(void);

#endif
