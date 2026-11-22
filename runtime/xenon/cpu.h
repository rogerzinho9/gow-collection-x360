#ifndef GOW_XENON_CPU_H
#define GOW_XENON_CPU_H

#include <stdbool.h>
#include "../recompiler/module.h"

/* Invoke one translated Vita address using the PPC/Xenon calling convention. */
bool gow_xenon_call_function(const GowRecompiledModule *module, uint32_t guest_address,
	uint8_t *guest_memory, GowGuestContext *context);

#endif
