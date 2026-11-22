/* Vita HLE: the system functions the game and its modules import, implemented on the host.
 * Each family keeps its own table (hle_kernel.c, ...); gow_hle_find searches them in turn. */
#include "vita_runtime.h"

#include <string.h>

#include "../../memory/guest_memory.h"
#include "xsdk/log.h"

extern const GowHleEntry gow_hle_kernel[];
extern const GowHleEntry gow_hle_thread[];
extern const GowHleEntry gow_hle_io[];
extern const GowHleEntry gow_hle_sys[];
extern const GowHleEntry gow_hle_ngs[];
extern const GowHleEntry gow_hle_gxm[];

static const GowHleEntry *const g_tables[] = {gow_hle_kernel, gow_hle_thread, gow_hle_io, gow_hle_sys, gow_hle_ngs, gow_hle_gxm, 0};

GowHleFn gow_hle_find(const char *name)
{
	for (int t = 0; g_tables[t]; ++t)
		for (const GowHleEntry *e = g_tables[t]; e->name; ++e)
			if (!strcmp(e->name, name))
				return e->fn;
	return 0;
}

/* Imported variables: each has a 0x1000-byte slot from 0xFFF00000 (analyze.py); the system fills it. */
void gow_hle_import_var(const char *name, uint32_t address)
{
	if (!strcmp(name, "__stack_chk_guard")) {
		WR32(address, 0x2A6B3C1Du); /* any non-zero canary */
		return;
	}
	xsdk_log_write("vita: imported variable %s at 0x%08X left zero", name, (unsigned)address);
}

/* What an unimplemented import returns: 0, except the families that don't exist here, which say "not initialised"
 * so the game takes its offline path instead of waiting on a fake success. */
uint32_t gow_hle_stub_result(const char *name)
{
	static const struct {
		const char *prefix;
		uint32_t error;
	} families[] = {{"sceNetCtl", 0x80412101u}, {"sceNet", 0x80410101u}, {"sceNp", 0x80550002u}, {0, 0}};
	for (int i = 0; families[i].prefix; ++i)
		if (!strncmp(name, families[i].prefix, strlen(families[i].prefix)))
			return families[i].error;
	return 0;
}

void gow_hle_init(Cpu *main_thread)
{
	(void)main_thread;
}
