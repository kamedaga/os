#ifndef PACHA_ABI_INVOKE_H
#define PACHA_ABI_INVOKE_H
#include "syscall.h"

/* x86-64ではSYSCALLがRCXとR11を上書きするため、第4引数はR10に置く。 */
static inline int64_t pacha_invoke(uint64_t group, uint64_t op, int64_t fd, const void *input,
                                   uint64_t size, void *output, uint64_t capacity)
{
    register uint64_t bytes __asm__("r10") = size;
    register void *out __asm__("r8") = output;
    register uint64_t room __asm__("r9") = capacity;
    __asm__ volatile("syscall" : "+a"(group)
                     : "D"(op), "S"(fd), "d"(input), "r"(bytes), "r"(out), "r"(room)
                     : "rcx", "r11", "cc", "memory");
    return group;
}

#endif
