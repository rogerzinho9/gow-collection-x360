#include "module.h"
#include "arc.h"

/* VitaRecompiler emits one arc_* module table per linked game module. This adapter exposes the
 * selected table through the port's profile ABI, so the Xenon backend can bind indirect dispatch.
 * arc_entry/arc_func_count/arc_module live in another translation unit, so in C they are not constant
 * initializers: the descriptor is filled at startup by gow_recompiled_modules_init(). */
static void fill(GowRecompiledModule *module)
{
	module->abi_version = GOW_RECOMPILER_ABI_VERSION;
	module->module_name = arc_module.name;
	module->entry_address = arc_entry;
	module->functions = arc_func_table;
	module->function_count = arc_func_count;
}

#if defined(GOW_HAS_RECOMPILED_GOW1)
GowRecompiledModule gow1_recompiled_module;
void gow_recompiled_modules_init(void) { fill(&gow1_recompiled_module); }
#elif defined(GOW_HAS_RECOMPILED_GOW2)
GowRecompiledModule gow2_recompiled_module;
void gow_recompiled_modules_init(void) { fill(&gow2_recompiled_module); }
#else
void gow_recompiled_modules_init(void) { (void)fill; }
#endif
