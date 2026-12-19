#include "fork-memory.h"

struct committed_pages {
    size_t offset, size;
    DWORD protection;
};

bool win7_fork_memory_write(struct win7_fork_memory *memory, const void *value, size_t size)
{
    if (size > memory->size - memory->used) return false;
    if (memory->data && size) __builtin_memcpy(memory->data + memory->used, value, size);
    memory->used += size;
    return true;
}

bool win7_fork_memory_read(struct win7_fork_memory *memory, void *value, size_t size)
{
    if (!memory->data || size > memory->size - memory->used) return false;
    if (size) __builtin_memcpy(value, memory->data + memory->used, size);
    memory->used += size;
    return true;
}

bool win7_fork_memory_save_region(struct win7_fork_memory *memory, uintptr_t base, size_t size, bool copy_pages)
{
    for (size_t offset = 0; offset < size;) {
        void *address = (void *)(base + offset);
        MEMORY_BASIC_INFORMATION info;
        if (!VirtualQuery(address, &info, sizeof(info)) || info.AllocationBase != (void *)base ||
            info.BaseAddress != address || !info.RegionSize) return false;
        size_t length = info.RegionSize < size - offset ? info.RegionSize : size - offset;
        if (info.State == MEM_COMMIT) {
            struct committed_pages pages = {.offset = offset, .size = length, .protection = info.Protect};
            if (!win7_fork_memory_write(memory, &pages, sizeof(pages))) return false;
            if (copy_pages) {
                bool protect = memory->data && ((info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) ||
                                                 (info.Protect & 255) == PAGE_EXECUTE);
                DWORD old;
                if (protect && !VirtualProtect(address, length, PAGE_READONLY, &old)) return false;
                bool copied = win7_fork_memory_write(memory, address, length);
                if (protect && !VirtualProtect(address, length, old, &info.Protect)) return false;
                if (!copied) return false;
            }
        } else if (info.State != MEM_RESERVE) return false;
        offset += length;
    }
    const struct committed_pages end = {0};
    return win7_fork_memory_write(memory, &end, sizeof(end));
}

bool win7_fork_memory_load_region(struct win7_fork_memory *memory, uintptr_t base, size_t size, bool copy_pages)
{
    void *reservation = copy_pages ? VirtualAlloc((void *)base, size, MEM_RESERVE, PAGE_NOACCESS)
                                   : (void *)base;
    if (reservation != (void *)base) {
        if (reservation) VirtualFree(reservation, 0, MEM_RELEASE);
        return false;
    }
    struct committed_pages pages;
    size_t end = 0;
    while (win7_fork_memory_read(memory, &pages, sizeof(pages))) {
        if (!pages.size) return true;
        if (pages.offset < end || pages.offset > size || pages.size > size - pages.offset) break;
        void *address = (void *)(base + pages.offset);
        DWORD old;
        if ((copy_pages && (VirtualAlloc(address, pages.size, MEM_COMMIT, PAGE_READWRITE) != address ||
                           !win7_fork_memory_read(memory, address, pages.size))) ||
            !VirtualProtect(address, pages.size, pages.protection, &old)) break;
        if (pages.protection & (PAGE_EXECUTE | PAGE_EXECUTE_READ |
                                PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) {
            if (!FlushInstructionCache(GetCurrentProcess(), address, pages.size)) break;
        }
        end = pages.offset + pages.size;
    }
    if (copy_pages) VirtualFree(reservation, 0, MEM_RELEASE);
    return false;
}
