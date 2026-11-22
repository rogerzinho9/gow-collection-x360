#ifndef GOW_RECOMPILER_MODULE_H
#define GOW_RECOMPILER_MODULE_H

#include <stdint.h>
#include "arm/arc_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* VitaRecompiler's generated C uses this ARM state and function table ABI. */
#define GOW_RECOMPILER_ABI_VERSION 1u
typedef arc_ctx GowGuestContext;
typedef arc_func GowRecompiledFunction;
typedef arc_func_entry GowRecompiledFunctionEntry;

typedef struct {
	uint32_t abi_version;
	const char *module_name;
	uint32_t entry_address;
	const GowRecompiledFunctionEntry *functions;
	uint32_t function_count;
} GowRecompiledModule;

/* Fills the linked module descriptor (gowN_recompiled_module) before VITART uses it. */
void gow_recompiled_modules_init(void);

/* Binds the active module's dispatch table and Vita guest memory for indirect calls. */
void arc_runtime_bind(const arc_func_entry *functions, unsigned count, uint8_t *guest_memory);
extern uint8_t *arc_mem;
void arc_dispatch(arc_ctx *context, uint32_t target, uint32_t from);

#ifdef __cplusplus
}
#endif

#endif
