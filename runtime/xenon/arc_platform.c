/* Xenon host personality for the ARM runtime. Vita HLE services are bound in VITART later. */
#include "../recompiler/arm/arc.h"

#include "xsdk/log.h"

void arc_platform_log(const char *message)
{
	xsdk_log_write("%s", message ? message : "(null)");
}

void arc_platform_exit(int code)
{
	xsdk_log_write("gow: ARM guest terminated with status %d", code);
	__builtin_trap();
	for (;;)
		;
}

void arc_dispatch_miss(arc_ctx *context, uint32_t target, uint32_t from)
{
	arc_dispatch_miss_fatal(context, target, from);
}

void arc_ret_mismatch(arc_ctx *context, uint32_t expected)
{
	(void)context;
	xsdk_log_write("gow: ARM return mismatch; expected 0x%08X", (unsigned)expected);
	arc_platform_exit(134);
}

void arc_import(arc_ctx *context, uint32_t nid, uint32_t stub)
{
	(void)context;
	xsdk_log_write("gow: unbound Vita import NID 0x%08X at 0x%08X", (unsigned)nid, (unsigned)stub);
	arc_platform_exit(134);
}

void arc_svc(arc_ctx *context, uint32_t immediate, uint32_t pc)
{
	(void)context;
	xsdk_log_write("gow: unhandled Vita SVC %u at 0x%08X", (unsigned)immediate, (unsigned)pc);
	arc_platform_exit(134);
}
