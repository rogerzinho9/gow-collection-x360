#include "cpu_selftest.h"

#include <string.h>

#include "cpu.h"
#include "xsdk/log.h"

typedef struct {
	const char *name;
	uint32_t address;          /* chave do arc_func_table (com bit Thumb) */
	uint32_t in[4];            /* r0..r3 de entrada */
	uint32_t out_r0;
	uint8_t n, z, c, v;
	bool check_cv;             /* a funcao real so define N e Z */
} CpuVector;

#define LR_SENTINEL 0xDEADBEEFu

static const CpuVector g_vectors[] = {
	{"gow1 fn_81016b18 (real)", 0x81016b19u, {0x12345678u, 0, 0, 0}, 0, 0, 1, 0, 0, false},

	{"adds 1+2", 0x00010001u, {1, 2, 0, 0}, 3, 0, 0, 0, 0, true},
	{"adds carry", 0x00010001u, {0xFFFFFFFFu, 1, 0, 0}, 0, 0, 1, 1, 0, true},
	{"adds overflow", 0x00010001u, {0x7FFFFFFFu, 1, 0, 0}, 0x80000000u, 1, 0, 0, 1, true},
	{"adds carry+overflow", 0x00010001u, {0x80000000u, 0x80000000u, 0, 0}, 0, 0, 1, 1, 1, true},

	{"bl direct", 0x00010011u, {40, 1, 0, 0}, 42, 0, 0, 0, 0, true},
	{"bl direct wrap", 0x00010011u, {0xFFFFFFFEu, 1, 0, 0}, 0, 0, 1, 1, 0, true},

	{"blx table -> adds", 0x00010021u, {20, 22, 0x00010001u, 0}, 42, 0, 0, 0, 0, true},
	{"blx table -> bl", 0x00010021u, {0x7FFFFFFEu, 0, 0x00010011u, 0}, 0x7FFFFFFFu, 0, 0, 0, 0, true},
	{"blx table -> gow1 real", 0x00010021u, {7, 0, 0x81016b19u, 0}, 0, 0, 1, 0, 0, false},
};

static bool table_is_sorted(const GowRecompiledModule *module)
{
	for (uint32_t i = 1; i < module->function_count; ++i)
		if (module->functions[i - 1].key >= module->functions[i].key)
			return false;
	return true;
}

bool gow_xenon_cpu_selftest(const GowRecompiledModule *module)
{
	if (!module) {
		xsdk_log_write("gow: cpu selftest: no module");
		return false;
	}
	if (!table_is_sorted(module)) {
		xsdk_log_write("gow: cpu selftest: arc_func_table is not sorted (arc_dispatch needs binary search)");
		return false;
	}
	xsdk_log_write("gow: cpu selftest: module %s, %u functions", module->module_name,
		(unsigned)module->function_count);

	unsigned passed = 0, total = sizeof g_vectors / sizeof g_vectors[0];
	for (unsigned i = 0; i < total; ++i) {
		const CpuVector *t = &g_vectors[i];
		GowGuestContext ctx;
		memset(&ctx, 0, sizeof ctx);
		for (int r = 0; r < 4; ++r)
			ctx.r[r] = t->in[r];
		ctx.r[4] = 0xA5A5A5A5u;
		ctx.r[5] = 0x5A5A5A5Au;
		ctx.r[14] = LR_SENTINEL;
		ctx.n = ctx.z = ctx.c = ctx.v = 0;

		bool called = gow_xenon_call_function(module, t->address, 0, &ctx);
		bool ok = called && ctx.r[0] == t->out_r0 && ctx.n == t->n && ctx.z == t->z &&
			ctx.r[14] == LR_SENTINEL;
		if (t->check_cv)
			ok = ok && ctx.c == t->c && ctx.v == t->v;

		xsdk_log_write("gow: cpu selftest %-4s %-24s @0x%08X r0=0x%08X NZCV=%u%u%u%u lr=0x%08X (want r0=0x%08X NZCV=%u%u%u%u)",
			ok ? "PASS" : "FAIL", t->name, (unsigned)t->address, (unsigned)ctx.r[0],
			(unsigned)ctx.n, (unsigned)ctx.z, (unsigned)ctx.c, (unsigned)ctx.v, (unsigned)ctx.r[14],
			(unsigned)t->out_r0, t->n, t->z, t->c, t->v);
		passed += ok;
	}
	xsdk_log_write("gow: cpu selftest result: %u/%u passed", passed, total);
	return passed == total;
}
