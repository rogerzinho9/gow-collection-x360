#include "cpu.h"

#include "../recompiler/module.h"
#include "xsdk/log.h"

bool gow_xenon_call_function(const GowRecompiledModule *module, uint32_t guest_address,
	uint8_t *guest_memory, GowGuestContext *context)
{
	if (!module || !context || module->abi_version != GOW_RECOMPILER_ABI_VERSION ||
		!module->functions || module->function_count == 0) {
		xsdk_log_write("gow: Xenon CPU backend has no compatible recompiled module");
		return false;
	}

	arc_runtime_bind(module->functions, module->function_count, guest_memory);
	const GowRecompiledFunctionEntry *target = 0;
	for (uint32_t i = 0; i < module->function_count; ++i) {
		const GowRecompiledFunctionEntry *entry = &module->functions[i];
		if (entry->key == guest_address && entry->fn) {
			target = entry;
			break;
		}
	}
	if (target) {
		xsdk_log_write("gow: Xenon arc_func_table dispatch %s:%s at 0x%08X",
			module->module_name ? module->module_name : "(unnamed)",
			target->name ? target->name : "entry", (unsigned)guest_address);
		arc_dispatch(context, guest_address, guest_address);
		return true;
	}

	xsdk_log_write("gow: function 0x%08X missing in recompiled module %s",
		(unsigned)guest_address, module->module_name ? module->module_name : "(unnamed)");
	return false;
}
