#ifndef GOW_XENON_CPU_SELFTEST_H
#define GOW_XENON_CPU_SELFTEST_H

#include <stdbool.h>
#include "../recompiler/module.h"

/* Etapa 1: executa os vetores do probe de CPU no Xenon e registra PASS/FAIL de cada um no log.
 * Retorna true so se todos passarem. */
bool gow_xenon_cpu_selftest(const GowRecompiledModule *module);

#endif
