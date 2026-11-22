#ifndef GOW_VITART_H
#define GOW_VITART_H

#include <stdbool.h>
#include <stdint.h>
#include "../../games/game_profile.h"

typedef struct {
	const GowGameProfile *game;
	uint8_t *guest_memory;
	bool initialized;
} GowVitart;

bool gow_vitart_init(GowVitart *runtime, const GowGameProfile *game);
void gow_vitart_bind_guest_memory(GowVitart *runtime, uint8_t *guest_memory);
bool gow_vitart_call_function(GowVitart *runtime, uint32_t guest_address, GowGuestContext *context);
void gow_vitart_shutdown(GowVitart *runtime);

#endif
