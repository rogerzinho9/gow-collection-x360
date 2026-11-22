#ifndef GOW_XENOS_RENDERER_H
#define GOW_XENOS_RENDERER_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
	uint32_t width;
	uint32_t height;
	bool initialized;
} GowXenosRenderer;

bool gow_xenos_renderer_init(GowXenosRenderer *renderer);
void gow_xenos_renderer_frame(GowXenosRenderer *renderer, const char *game_title);
void gow_xenos_renderer_shutdown(GowXenosRenderer *renderer);

#endif
