#ifndef GOW_XBOX360_ADAPTATION_H
#define GOW_XBOX360_ADAPTATION_H

#include <stdbool.h>
#include "../../graphics/xenos/renderer.h"

typedef struct {
	GowXenosRenderer renderer;
} GowXbox360;

bool gow_xbox360_init(GowXbox360 *platform);
bool gow_xbox360_frame(GowXbox360 *platform, const char *game_title);
void gow_xbox360_shutdown(GowXbox360 *platform);

#endif
