#ifndef WIN7_LPR_PATCH_H
#define WIN7_LPR_PATCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct win7_fs_site {
    uintptr_t address;
    int32_t displacement;
    uint32_t immediate;
    uint8_t length;
    uint8_t reg;
    uint8_t width;
    uint8_t operation;
};

bool win7_patch_code(uint8_t *code, size_t size, uintptr_t *failure_address);
bool win7_find_fs_site(uintptr_t address, struct win7_fs_site *site);

bool win7_patch_elf_mapping(void *file, void *mapping, uint64_t offset, uint64_t length);
void win7_forget_fs_sites(uintptr_t start, size_t size);

struct win7_fork_memory;
bool win7_patch_fork_save(struct win7_fork_memory *memory);
bool win7_patch_fork_load(struct win7_fork_memory *memory);

#endif
