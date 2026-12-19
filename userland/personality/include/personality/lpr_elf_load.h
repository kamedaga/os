#ifndef PERSONALITY_LPR_ELF_LOAD_H
#define PERSONALITY_LPR_ELF_LOAD_H

#include <stdint.h>
#include "lpr_image_abi.h"

/* Validate the file range and compute the Linux page span of a PT_LOAD. */
static inline int lpr_elf_load_range(uint64_t offset, uint64_t va,
    uint64_t filesz, uint64_t memsz, uint64_t size, uint64_t *begin, uint64_t *end)
{
    const uint64_t mask = LPR_IMAGE_PAGE_SIZE - 1;
    if (filesz > memsz || offset > size || filesz > size - offset ||
        va > UINT64_MAX - memsz || (va & mask) != (offset & mask))
        return -8;
    *begin = va & ~mask;
    if (!memsz) {
        *end = *begin;
        return 0;
    }
    if (va + memsz > UINT64_MAX - mask) return -75;
    *end = (va + memsz + mask) & ~mask;
    return 0;
}

#endif
