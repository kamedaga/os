#ifndef LPR_MINCORE_H
#define LPR_MINCORE_H
#include <stdint.h>
int64_t lpr_linux_mincore(uint64_t address, uint64_t length, uint64_t vec);
int64_t lpr_mincore_store(void *output, uint64_t count);
uintptr_t lpr_mincore_fault_target(uint64_t vector, uint64_t error, uint64_t rip);
#endif
