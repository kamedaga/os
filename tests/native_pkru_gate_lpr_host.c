/* SPDX-License-Identifier: MIT */
/* Native-call shim for running native_pkru_gate.c inside a Linux process
 * under LPR. zpoline rewrites every SYSCALL in file-backed executable code,
 * so native calls use a "syscall; ret" trampoline in an anonymous page,
 * which LPR leaves unpatched by design (intentional raw native access). */
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include "pacha/ipc.h"
#include "pacha/syscall.h"

static void *trampoline;

__attribute__((constructor)) static void trampoline_init(void) {
    unsigned char *page = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) __builtin_trap();
    static const unsigned char code[] = { 0x0f, 0x05, 0xc3 };
    memcpy(page, code, sizeof(code));
    if (mprotect(page, 4096, PROT_READ | PROT_EXEC)) __builtin_trap();
    trampoline = page;
}

static long raw6(uint64_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
    for (;;) {
        uint64_t status = nr, rdx = c;
        register uint64_t r10 __asm__("r10") = d;
        register uint64_t r8 __asm__("r8") = e;
        register uint64_t r9 __asm__("r9") = f;
        __asm__ volatile("call *%[t]" : "+a"(status), "+d"(rdx), "+r"(r10), "+r"(r8), "+r"(r9)
            : [t] "r"(trampoline), "D"(a), "S"(b) : "rcx", "r11", "memory");
        if ((long)status != PACHA_SYSCALL_ERR_PAGER_ABSENT) return (long)status;
        (void)*(volatile const uint8_t *)(uintptr_t)rdx;
    }
}
long pacha_syscall1(uint64_t nr, uint64_t a0) { return raw6(nr, a0, 0, 0, 0, 0, 0); }
long pacha_syscall2(uint64_t nr, uint64_t a0, uint64_t a1) { return raw6(nr, a0, a1, 0, 0, 0, 0); }
long pacha_syscall3(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2) { return raw6(nr, a0, a1, a2, 0, 0, 0); }
long pacha_syscall4(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) { return raw6(nr, a0, a1, a2, a3, 0, 0); }
long pacha_syscall6(uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    return raw6(nr, a0, a1, a2, a3, a4, a5);
}
long pacha_ipc_registers(uint64_t nr, uint64_t fd, uint64_t flags, uint64_t timeout, uint64_t words[4],
    struct pacha_ipc_extension *extension, int *committed) {
    for (;;) {
        uint64_t status = nr, result = timeout;
        register uint64_t r10 __asm__("r10") = words[0];
        register uint64_t r8 __asm__("r8") = words[1];
        register uint64_t r9 __asm__("r9") = words[2];
        register uint64_t r12 __asm__("r12") = words[3];
        register uint64_t r13 __asm__("r13") = extension ? extension->send_array : 0;
        register uint64_t rbx __asm__("rbx") = extension ? extension->receive_array : 0;
        register uint64_t r15 __asm__("r15") = extension ? extension->send_count | (extension->receive_capacity << 32) : 0;
        __asm__ volatile("call *%[t]"
            : "+a"(status), "+d"(result), "+r"(r10), "+r"(r8), "+r"(r9), "+r"(r12), "+r"(r15)
            : [t] "r"(trampoline), "D"(fd), "S"(flags), "r"(r13), "r"(rbx) : "rcx", "r11", "memory");
        if ((long)status == PACHA_SYSCALL_ERR_PAGER_ABSENT) { (void)*(volatile const uint8_t *)(uintptr_t)result; continue; }
        words[0] = r10; words[1] = r8; words[2] = r9; words[3] = r12;
        if (extension) extension->received_count = status == 0 ? r15 : 0;
        if (committed) *committed = (int)result;
        return (long)status;
    }
}
