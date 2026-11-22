#ifndef GOW_EXTRACTED_H
#define GOW_EXTRACTED_H

#include "rt.h"

/* Real game functions copied out of the local recompilation at build time (tools/extract_recomp_functions.py). */
typedef struct {
	uint32_t address;
	GuestFn fn;
	const char *name;
} GowExtractedFunction;

extern const GowExtractedFunction gow_extracted_functions[];
extern const unsigned gow_extracted_function_count;

#endif
