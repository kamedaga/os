#ifndef WIN7_LPR_GUEST_MEMORY_H
#define WIN7_LPR_GUEST_MEMORY_H

#include <stdbool.h>
#include <stdint.h>
#include <windows.h>

void win7_lock_guest_memory(void);
void win7_unlock_guest_memory(void);
bool win7_guest_code_address(uintptr_t address);

static inline bool win7_guest_memory(const void *pointer, size_t size, bool write)
{
    uintptr_t start = (uintptr_t)pointer;
    if (start < 65536 || size > UINTPTR_MAX - start) return false;
    uintptr_t end = start + size;
    while (start < end) {
        MEMORY_BASIC_INFORMATION memory;
        if (!VirtualQuery((void *)start, &memory, sizeof(memory)) || memory.State != MEM_COMMIT ||
            (memory.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
        if (write && !(memory.Protect & (PAGE_READWRITE | PAGE_WRITECOPY |
                                        PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) return false;
        if (!write && memory.Protect == PAGE_EXECUTE) return false;
        uintptr_t next = (uintptr_t)memory.BaseAddress + memory.RegionSize;
        if (next <= start) return false;
        start = next;
    }
    return true;
}

#endif
