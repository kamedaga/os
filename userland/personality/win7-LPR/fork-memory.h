#ifndef WIN7_LPR_FORK_MEMORY_H
#define WIN7_LPR_FORK_MEMORY_H

#include <stdbool.h>
#include <stdint.h>
#include <windows.h>

struct win7_fork_memory {
    unsigned char *data;
    size_t size, used;
};

bool win7_fork_memory_write(struct win7_fork_memory *memory, const void *value, size_t size);
bool win7_fork_memory_read(struct win7_fork_memory *memory, void *value, size_t size);
bool win7_fork_memory_save_region(struct win7_fork_memory *memory, uintptr_t base, size_t size, bool copy_pages);
bool win7_fork_memory_load_region(struct win7_fork_memory *memory, uintptr_t base, size_t size, bool copy_pages);

#endif
