#ifndef PERSONALITY_LINUX_SIGNAL_H
#define PERSONALITY_LINUX_SIGNAL_H

#include <stdint.h>

#define LPR_LINUX_SIGNAL_MAX 64u
#define LPR_LINUX_SIG_BLOCK 0ull
#define LPR_LINUX_SIG_UNBLOCK 1ull
#define LPR_LINUX_SIG_SETMASK 2ull
#define LPR_LINUX_SIG_DFL 0ull
#define LPR_LINUX_SIGKILL 9u
#define LPR_LINUX_SIGPIPE 13u
#define LPR_LINUX_SIGALRM 14u
#define LPR_LINUX_SIGCHLD 17u
#define LPR_LINUX_SIGCONT 18u
#define LPR_LINUX_SIGSTOP 19u
#define LPR_LINUX_SIGTSTP 20u
#define LPR_LINUX_SIGTTIN 21u
#define LPR_LINUX_SIGTTOU 22u
#define LPR_LINUX_SIGURG 23u
#define LPR_LINUX_SIGWINCH 28u
#define LPR_LINUX_SIG_IGN 1ull
#define LPR_LINUX_SA_SIGINFO 0x00000004ull
#define LPR_LINUX_SA_RESTORER 0x04000000ull
#define LPR_LINUX_SA_ONSTACK 0x08000000ull
#define LPR_LINUX_SA_RESTART 0x10000000ull
#define LPR_LINUX_SA_NODEFER 0x40000000ull
#define LPR_LINUX_SA_RESETHAND 0x80000000ull
#define LPR_LINUX_SS_ONSTACK 1u
#define LPR_LINUX_SS_DISABLE 2u
#define LPR_LINUX_SS_AUTODISARM 0x80000000u

enum {
    LPR_GREG_R8 = 0,
    LPR_GREG_R9 = 1,
    LPR_GREG_R10 = 2,
    LPR_GREG_R11 = 3,
    LPR_GREG_R12 = 4,
    LPR_GREG_R13 = 5,
    LPR_GREG_R14 = 6,
    LPR_GREG_R15 = 7,
    LPR_GREG_RDI = 8,
    LPR_GREG_RSI = 9,
    LPR_GREG_RBP = 10,
    LPR_GREG_RBX = 11,
    LPR_GREG_RDX = 12,
    LPR_GREG_RAX = 13,
    LPR_GREG_RCX = 14,
    LPR_GREG_RSP = 15,
    LPR_GREG_RIP = 16,
    LPR_GREG_EFL = 17,
    LPR_GREG_CSGSFS = 18,
};

typedef struct lpr_linux_sigaction_record {
    uint64_t handler;
    uint64_t flags;
    uint64_t restorer;
    uint64_t mask;
} lpr_linux_sigaction_record_t;

typedef struct lpr_linux_siginfo {
    int32_t si_signo;
    int32_t si_errno;
    int32_t si_code;
    uint32_t reserved0;
    uint64_t payload[14];
} lpr_linux_siginfo_t;

typedef struct lpr_linux_stack {
    uint64_t ss_sp;
    uint32_t ss_flags;
    uint32_t reserved0;
    uint64_t ss_size;
} lpr_linux_stack_t;

typedef struct lpr_linux_mcontext {
    uint64_t gregs[23];
    uint64_t fpregs;
    uint64_t reserved[8];
} lpr_linux_mcontext_t;

typedef struct lpr_linux_ucontext {
    uint64_t uc_flags;
    uint64_t uc_link;
    lpr_linux_stack_t uc_stack;
    lpr_linux_mcontext_t uc_mcontext;
    uint64_t uc_sigmask[16];
    unsigned char fpregs_mem[512];
} lpr_linux_ucontext_t;

_Static_assert(sizeof(lpr_linux_siginfo_t) == 128, "Linux siginfo size");
_Static_assert(sizeof(lpr_linux_mcontext_t) == 256, "Linux mcontext size");
_Static_assert(sizeof(lpr_linux_ucontext_t) == 936, "Linux ucontext size");

#endif
