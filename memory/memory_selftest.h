#ifndef GOW_MEMORY_SELFTEST_H
#define GOW_MEMORY_SELFTEST_H

#include <stdbool.h>

/* Etapa 2: guest memory on Xenon. Synthetic checks of the slice table, byte order, alignment, exclusives and heap,
 * then (when the build linked them, GOW_RECOMP_DIR) real GoW 1 functions run against guest memory and stack.
 * Logs one PASS/FAIL line per check; true if all pass. */
bool gow_memory_selftest(void);

#endif
