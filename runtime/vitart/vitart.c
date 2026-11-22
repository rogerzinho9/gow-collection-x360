#include "vitart.h"

#include <string.h>

#include "../xenon/cpu.h"
#include "../xenon/cpu_selftest.h"
#include "../../memory/guest_memory.h"
#include "../../memory/memory_selftest.h"
#include "xsdk/log.h"

bool gow_vitart_init(GowVitart *runtime, const GowGameProfile *game)
{
	if (!runtime || !game || !game->short_name || !game->title)
		return false;

	gow_recompiled_modules_init();
	memset(runtime, 0, sizeof *runtime);
	runtime->game = game;
	runtime->initialized = true;
	xsdk_log_write("gow: VITART initialized for %s (%s)", game->short_name, game->title);

	if (game->main_module) {
		xsdk_log_write("gow: translated module %s linked (%u functions)",
			game->main_module->module_name ? game->main_module->module_name : game->short_name,
			(unsigned)game->main_module->function_count);
#if defined(GOW_CPU_PROBE)
		if (!gow_xenon_cpu_selftest(game->main_module)) {
			xsdk_log_write("gow: ETAPA 1 (CPU) FALHOU");
			return false;
		}
		xsdk_log_write("gow: ETAPA 1 (CPU) OK: funcoes ARM recompiladas executaram no Xenon");
#endif
	} else {
		xsdk_log_write("gow: no translated %s module linked yet", game->short_name);
	}

	/* Etapa 2: guest address space, variable slots and heap. */
	if (!gow_guest_memory_init() ||
		!gow_guest_region_create("vars", GOW_GUEST_VAR_BASE, GOW_GUEST_VAR_SIZE, GOW_GUEST_VAR_SIZE) ||
		!gow_guest_heap_init(GOW_GUEST_HEAP_MB * 1024u * 1024u)) {
		xsdk_log_write("gow: ETAPA 2 (MEMORIA) FALHOU: guest memory setup");
		return false;
	}
#if defined(GOW_MEMORY_PROBE)
	if (!gow_memory_selftest()) {
		xsdk_log_write("gow: ETAPA 2 (MEMORIA) FALHOU");
		return false;
	}
	xsdk_log_write("gow: ETAPA 2 (MEMORIA) OK: codigo recompilado le e grava a memoria convidada no Xenon");
#endif
	return true;
}

void gow_vitart_bind_guest_memory(GowVitart *runtime, uint8_t *guest_memory)
{
	if (runtime && runtime->initialized)
		runtime->guest_memory = guest_memory;
}

bool gow_vitart_call_function(GowVitart *runtime, uint32_t guest_address, GowGuestContext *context)
{
	if (!runtime || !runtime->initialized || !runtime->game || !runtime->game->main_module || !context)
		return false;
	return gow_xenon_call_function(runtime->game->main_module, guest_address,
		runtime->guest_memory, context);
}

void gow_vitart_shutdown(GowVitart *runtime)
{
	if (!runtime)
		return;
	runtime->initialized = false;
	runtime->guest_memory = 0;
	gow_guest_memory_shutdown();
	runtime->game = 0;
}
