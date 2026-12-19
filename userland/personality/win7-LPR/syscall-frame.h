#ifndef WIN7_LPR_SYSCALL_FRAME_H
#define WIN7_LPR_SYSCALL_FRAME_H

/* Offsets in the frame produced by zpoline_entry in musl-stub.S. */
#define WIN7_SYSCALL_REGISTER_FRAME 576
#define WIN7_SYSCALL_RESULT 584
#define WIN7_SYSCALL_SIGNAL_STACK 592
#define WIN7_SYSCALL_RESUME_IP 96
#define WIN7_SYSCALL_RED_ZONE 144
#define WIN7_RESTART_SYSCALL (-512)
#define WIN7_RESTART_BLOCK (-516)

#ifndef __ASSEMBLER__
#include <stddef.h>
#include <stdint.h>

struct win7_syscall_registers {
    uint64_t r15, r14, r13, r12, rbp, rbx, rsi, rdi;
    uint64_t r10, r9, r8, rdx, rip, rflags;
};

struct win7_syscall_frame {
    uint64_t windows_args[8];
    unsigned char fx[512];
    struct win7_syscall_registers *regs;
    uint64_t result;
    uintptr_t signal_stack;
    uint64_t restart_nr;
};

_Static_assert(offsetof(struct win7_syscall_registers, rip) == WIN7_SYSCALL_RESUME_IP, "syscall RIP");
_Static_assert(offsetof(struct win7_syscall_frame, regs) == WIN7_SYSCALL_REGISTER_FRAME, "syscall registers");
_Static_assert(offsetof(struct win7_syscall_frame, result) == WIN7_SYSCALL_RESULT, "syscall result");
_Static_assert(offsetof(struct win7_syscall_frame, signal_stack) == WIN7_SYSCALL_SIGNAL_STACK, "signal stack");
_Static_assert(sizeof(struct win7_syscall_frame) == 608, "zpoline syscall frame size");

static inline uintptr_t win7_guest_rsp(const struct win7_syscall_frame *frame)
{
    return (uintptr_t)(frame->regs + 1) + WIN7_SYSCALL_RED_ZONE;
}
#endif

#endif
