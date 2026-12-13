#ifndef GOW_NATIV_MODULE_H
#define GOW_NATIV_MODULE_H

#include "rt.h"
#include <stdbool.h>

typedef struct {
	const char *name;
	uint32_t entry_address;
	GuestFn entry;
} GowNativModule;

bool gow_xenon_nativ_call(const GowNativModule *module, uint32_t address, Cpu *cpu);
void recomp_call_external(Cpu *cpu, uint32_t address);
void recomp_unimplemented(Cpu *cpu, uint32_t address);
GuestFnQ recomp_lookup(uint32_t address);
const char *recomp_import_name(uint32_t address);
void recomp_enter(Cpu *cpu, uint32_t address);
void recomp_trace(Cpu *cpu, uint32_t address);

#endif
