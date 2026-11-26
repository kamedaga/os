#pragma once
/* Classic BPF for Linux seccomp(2) filters: the verifier and interpreter.
 *
 * The verifier accepts exactly the programs Linux accepts for
 * SECCOMP_SET_MODE_FILTER: bpf_check_classic() (allowed codes, jump targets,
 * shift and division constants, scratch memory written before it is read on
 * every path, a final RET) followed by seccomp_check_filter() (the seccomp
 * subset of codes, aligned 32-bit loads inside struct seccomp_data). The
 * interpreter runs a verified program against one seccomp_data with Linux's
 * semantics: 32-bit unsigned arithmetic, A and X starting at 0, a division
 * by X == 0 ending the program with 0 (SECCOMP_RET_KILL_THREAD), shifts by X
 * taken modulo 32. The layouts are the Linux UAPI ones. No libc is used. */
#include <stdint.h>

/* struct sock_filter */
struct lpr_seccomp_insn {
    uint16_t code;
    uint8_t jt, jf;
    uint32_t k;
};

/* struct seccomp_data */
struct lpr_seccomp_data {
    int32_t nr;
    uint32_t arch;
    uint64_t instruction_pointer;
    uint64_t args[6];
};

_Static_assert(sizeof(struct lpr_seccomp_insn) == 8, "sock_filter layout");
_Static_assert(sizeof(struct lpr_seccomp_data) == 64, "seccomp_data layout");

#define LPR_SECCOMP_MAX_INSNS 4096u           /* BPF_MAXINSNS */
#define LPR_SECCOMP_MAX_INSNS_PER_PATH 32768u /* MAX_INSNS_PER_PATH */
#define LPR_SECCOMP_CHAIN_PENALTY 4u          /* per older filter */
#define LPR_SECCOMP_AUDIT_ARCH_X86_64 0xc000003eu

#define LPR_SECCOMP_RET_KILL_PROCESS 0x80000000u
#define LPR_SECCOMP_RET_KILL_THREAD 0x00000000u
#define LPR_SECCOMP_RET_TRAP 0x00030000u
#define LPR_SECCOMP_RET_ERRNO 0x00050000u
#define LPR_SECCOMP_RET_USER_NOTIF 0x7fc00000u
#define LPR_SECCOMP_RET_TRACE 0x7ff00000u
#define LPR_SECCOMP_RET_LOG 0x7ffc0000u
#define LPR_SECCOMP_RET_ALLOW 0x7fff0000u
#define LPR_SECCOMP_RET_ACTION_FULL 0xffff0000u
#define LPR_SECCOMP_RET_DATA 0x0000ffffu

/* 0 when Linux would accept the program, -EINVAL otherwise (len == 0 or
 * len > LPR_SECCOMP_MAX_INSNS included). The program is not modified. */
int lpr_seccomp_bpf_check(const struct lpr_seccomp_insn *prog, uint32_t len);

/* The filter's return value. PROG must have passed lpr_seccomp_bpf_check. */
uint32_t lpr_seccomp_bpf_run(const struct lpr_seccomp_insn *prog, uint32_t len,
    const struct lpr_seccomp_data *data);

/* Linux evaluates every filter, newest first, starting from
 * SECCOMP_RET_ALLOW, and keeps a result only when its action is lower in
 * signed order (KILL_PROCESS lowest). Equal actions keep the newer filter's
 * data. Returns the value to keep. */
static inline uint32_t lpr_seccomp_select(uint32_t kept, uint32_t next)
{
    return (int32_t)(next & LPR_SECCOMP_RET_ACTION_FULL) <
        (int32_t)(kept & LPR_SECCOMP_RET_ACTION_FULL) ? next : kept;
}

/* Whether a filter of LEN instructions may be attached above a chain whose
 * filters have the given total length and count (MAX_INSNS_PER_PATH, with
 * LPR_SECCOMP_CHAIN_PENALTY counted for every existing filter). */
static inline int lpr_seccomp_chain_fits(uint32_t len, uint64_t chain_insns,
    uint64_t chain_filters)
{
    return chain_filters <= LPR_SECCOMP_MAX_INSNS_PER_PATH &&
        chain_insns <= LPR_SECCOMP_MAX_INSNS_PER_PATH &&
        (uint64_t)len + chain_insns + chain_filters * LPR_SECCOMP_CHAIN_PENALTY <=
            LPR_SECCOMP_MAX_INSNS_PER_PATH;
}
