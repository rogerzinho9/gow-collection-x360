#include "../recompiler/nativ/module.h"

#include <string.h>
#include "xsdk/log.h"

/* rt.h's per-thread exclusive monitor (LDREX/STREX) and user TLS register */
__thread uint32_t recomp_excl_addr, recomp_excl_val;
__thread int recomp_excl_valid;
__thread uint64_t recomp_excl_val64;
__thread uint32_t recomp_tpidruro;

/* recomp_call_external, recomp_unimplemented, recomp_lookup, recomp_import_name, recomp_enter and recomp_trace live in
 * the Vita runtime (runtime/vita/vita_runtime.c). */

bool gow_xenon_nativ_call(const GowNativModule *module, uint32_t address, Cpu *cpu)
{
	if (!module || !module->entry || !cpu || module->entry_address != address)
		return false;
	cpu->r[15] = address;
	module->entry(cpu);
	return cpu->stop == 0;
}

