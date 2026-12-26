/* lpr_seccomp_bpf_check / lpr_seccomp_bpf_run against the host Linux kernel.
 *
 * Fixed cases pin the documented rules. The differential part installs each
 * generated program with seccomp(2) in a forked child and compares:
 * - acceptance: the child stores seccomp()'s result in shared memory;
 * - the filter's value: programs end in AND 0xffff; OR TRAP; RET A (or RET K
 *   with a TRAP value), so the kernel's result is the SIGSYS si_errno, which
 *   the handler stores; a 0 result (division by X == 0) kills the child with
 *   SIGSYS before any handler runs. After seccomp() returns, the child makes
 *   no syscall other than the probe, so nothing else is filtered. */

#include <assert.h>
#include <errno.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "../runtime/lpr_seccomp_bpf.h"

_Static_assert(sizeof(struct sock_filter) == sizeof(struct lpr_seccomp_insn), "insn");
_Static_assert(sizeof(struct seccomp_data) == sizeof(struct lpr_seccomp_data), "data");
_Static_assert(SECCOMP_RET_KILL_PROCESS == LPR_SECCOMP_RET_KILL_PROCESS, "ret");
_Static_assert(SECCOMP_RET_KILL_THREAD == LPR_SECCOMP_RET_KILL_THREAD, "ret");
_Static_assert(SECCOMP_RET_TRAP == LPR_SECCOMP_RET_TRAP, "ret");
_Static_assert(SECCOMP_RET_ERRNO == LPR_SECCOMP_RET_ERRNO, "ret");
_Static_assert(SECCOMP_RET_USER_NOTIF == LPR_SECCOMP_RET_USER_NOTIF, "ret");
_Static_assert(SECCOMP_RET_TRACE == LPR_SECCOMP_RET_TRACE, "ret");
_Static_assert(SECCOMP_RET_LOG == LPR_SECCOMP_RET_LOG, "ret");
_Static_assert(SECCOMP_RET_ALLOW == LPR_SECCOMP_RET_ALLOW, "ret");
_Static_assert(SECCOMP_RET_ACTION_FULL == LPR_SECCOMP_RET_ACTION_FULL, "ret");
_Static_assert(SECCOMP_RET_DATA == LPR_SECCOMP_RET_DATA, "ret");
_Static_assert(BPF_MAXINSNS == LPR_SECCOMP_MAX_INSNS, "len");

#define I(c, t, f, kk) ((struct lpr_seccomp_insn){.code = (c), .jt = (t), .jf = (f), .k = (kk)})
#define N(a) ((uint32_t)(sizeof(a) / sizeof(*(a))))

static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint64_t next(void)
{
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return rng;
}
static uint32_t below(uint32_t n) { return (uint32_t)(next() % n); }

static void fixed_cases(void)
{
    const struct lpr_seccomp_data data = {.nr = 39, .arch = LPR_SECCOMP_AUDIT_ARCH_X86_64,
        .instruction_pointer = 0x1122334455667788ull,
        .args = {0xaaaabbbbccccddddull, 2, 3, 4, 5, 0xffffffff00000006ull}};
    assert(lpr_seccomp_bpf_check(NULL, 1) == -22);
    const struct lpr_seccomp_insn allow[] = {I(BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ALLOW)};
    assert(lpr_seccomp_bpf_check(allow, 0) == -22);
    assert(!lpr_seccomp_bpf_check(allow, 1));
    assert(lpr_seccomp_bpf_run(allow, 1, &data) == SECCOMP_RET_ALLOW);
    /* Loads: nr, arch, IP halves, the 64-bit args as two words. */
    const uint32_t offsets[] = {0, 4, 8, 12, 16, 20, 56, 60};
    const uint32_t words[] = {39, LPR_SECCOMP_AUDIT_ARCH_X86_64, 0x55667788, 0x11223344,
        0xccccdddd, 0xaaaabbbb, 6, 0xffffffff};
    for (unsigned i = 0; i < N(offsets); ++i) {
        const struct lpr_seccomp_insn p[] = {I(BPF_LD | BPF_W | BPF_ABS, 0, 0, offsets[i]),
            I(BPF_RET | BPF_A, 0, 0, 0)};
        assert(!lpr_seccomp_bpf_check(p, 2) && lpr_seccomp_bpf_run(p, 2, &data) == words[i]);
    }
    const struct lpr_seccomp_insn unaligned[] = {I(BPF_LD | BPF_W | BPF_ABS, 0, 0, 2),
        I(BPF_RET | BPF_A, 0, 0, 0)};
    const struct lpr_seccomp_insn outside[] = {I(BPF_LD | BPF_W | BPF_ABS, 0, 0, 64),
        I(BPF_RET | BPF_A, 0, 0, 0)};
    const struct lpr_seccomp_insn half[] = {I(BPF_LD | BPF_H | BPF_ABS, 0, 0, 0),
        I(BPF_RET | BPF_A, 0, 0, 0)};
    const struct lpr_seccomp_insn mod[] = {I(BPF_ALU | BPF_MOD | BPF_K, 0, 0, 3),
        I(BPF_RET | BPF_A, 0, 0, 0)};
    const struct lpr_seccomp_insn no_ret[] = {I(BPF_LD | BPF_IMM, 0, 0, 1)};
    const struct lpr_seccomp_insn ret_x[] = {I(BPF_RET | BPF_X, 0, 0, 0)};
    const struct lpr_seccomp_insn div0[] = {I(BPF_ALU | BPF_DIV | BPF_K, 0, 0, 0),
        I(BPF_RET | BPF_A, 0, 0, 0)};
    const struct lpr_seccomp_insn shift32[] = {I(BPF_ALU | BPF_LSH | BPF_K, 0, 0, 32),
        I(BPF_RET | BPF_A, 0, 0, 0)};
    const struct lpr_seccomp_insn mem16[] = {I(BPF_ST, 0, 0, 16), I(BPF_RET | BPF_A, 0, 0, 0)};
    const struct lpr_seccomp_insn ja_out[] = {I(BPF_JMP | BPF_JA, 0, 0, 1), I(BPF_RET | BPF_A, 0, 0, 0)};
    const struct lpr_seccomp_insn jt_out[] = {I(BPF_JMP | BPF_JEQ | BPF_K, 1, 0, 0),
        I(BPF_RET | BPF_A, 0, 0, 0)};
    /* A load whose slot is written on only one of the paths. */
    const struct lpr_seccomp_insn half_stored[] = {I(BPF_JMP | BPF_JEQ | BPF_K, 0, 1, 0),
        I(BPF_ST, 0, 0, 3), I(BPF_LD | BPF_MEM, 0, 0, 3), I(BPF_RET | BPF_A, 0, 0, 0)};
    const struct lpr_seccomp_insn both_stored[] = {I(BPF_ST, 0, 0, 3),
        I(BPF_JMP | BPF_JEQ | BPF_K, 0, 1, 0), I(BPF_ST, 0, 0, 4),
        I(BPF_LD | BPF_MEM, 0, 0, 3), I(BPF_RET | BPF_A, 0, 0, 0)};
    assert(lpr_seccomp_bpf_check(unaligned, 2) == -22);
    assert(lpr_seccomp_bpf_check(outside, 2) == -22);
    assert(lpr_seccomp_bpf_check(half, 2) == -22);
    assert(lpr_seccomp_bpf_check(mod, 2) == -22);
    assert(lpr_seccomp_bpf_check(no_ret, 1) == -22);
    assert(lpr_seccomp_bpf_check(ret_x, 1) == -22);
    assert(lpr_seccomp_bpf_check(div0, 2) == -22);
    assert(lpr_seccomp_bpf_check(shift32, 2) == -22);
    assert(lpr_seccomp_bpf_check(mem16, 2) == -22);
    assert(lpr_seccomp_bpf_check(ja_out, 2) == -22);
    assert(lpr_seccomp_bpf_check(jt_out, 2) == -22);
    assert(lpr_seccomp_bpf_check(half_stored, 4) == -22);
    assert(!lpr_seccomp_bpf_check(both_stored, 5));
    /* Arithmetic is 32-bit unsigned; X == 0 division returns 0. */
    const struct lpr_seccomp_insn arith[] = {I(BPF_LD | BPF_IMM, 0, 0, 0xfffffffe),
        I(BPF_ALU | BPF_ADD | BPF_K, 0, 0, 3), I(BPF_ALU | BPF_NEG, 0, 0, 0),
        I(BPF_RET | BPF_A, 0, 0, 0)};
    assert(!lpr_seccomp_bpf_check(arith, 4) && lpr_seccomp_bpf_run(arith, 4, &data) == 0xffffffffu);
    const struct lpr_seccomp_insn div_x0[] = {I(BPF_LD | BPF_IMM, 0, 0, 7),
        I(BPF_ALU | BPF_DIV | BPF_X, 0, 0, 0), I(BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ALLOW)};
    assert(!lpr_seccomp_bpf_check(div_x0, 3) && lpr_seccomp_bpf_run(div_x0, 3, &data) == 0);
    const struct lpr_seccomp_insn shift_x[] = {I(BPF_LD | BPF_IMM, 0, 0, 1),
        I(BPF_LDX | BPF_IMM, 0, 0, 33), I(BPF_ALU | BPF_LSH | BPF_X, 0, 0, 0),
        I(BPF_RET | BPF_A, 0, 0, 0)};
    assert(!lpr_seccomp_bpf_check(shift_x, 4) && lpr_seccomp_bpf_run(shift_x, 4, &data) == 2);
    const struct lpr_seccomp_insn len[] = {I(BPF_LDX | BPF_W | BPF_LEN, 0, 0, 0),
        I(BPF_LD | BPF_W | BPF_LEN, 0, 0, 0), I(BPF_ALU | BPF_ADD | BPF_X, 0, 0, 0),
        I(BPF_RET | BPF_A, 0, 0, 0)};
    assert(!lpr_seccomp_bpf_check(len, 4) && lpr_seccomp_bpf_run(len, 4, &data) == 128);
    /* Too long. */
    static struct lpr_seccomp_insn longest[LPR_SECCOMP_MAX_INSNS + 1];
    for (unsigned i = 0; i < N(longest); ++i) longest[i] = I(BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ALLOW);
    assert(!lpr_seccomp_bpf_check(longest, LPR_SECCOMP_MAX_INSNS));
    assert(lpr_seccomp_bpf_check(longest, LPR_SECCOMP_MAX_INSNS + 1) == -22);
    /* Precedence: signed action order, newest kept on a tie. */
    assert(lpr_seccomp_select(SECCOMP_RET_ALLOW, SECCOMP_RET_ERRNO | 5) == (SECCOMP_RET_ERRNO | 5));
    assert(lpr_seccomp_select(SECCOMP_RET_ERRNO | 5, SECCOMP_RET_ERRNO | 6) == (SECCOMP_RET_ERRNO | 5));
    assert(lpr_seccomp_select(SECCOMP_RET_KILL_THREAD, SECCOMP_RET_KILL_PROCESS) == SECCOMP_RET_KILL_PROCESS);
    assert(lpr_seccomp_select(SECCOMP_RET_TRAP, SECCOMP_RET_KILL_THREAD) == SECCOMP_RET_KILL_THREAD);
    assert(lpr_seccomp_select(SECCOMP_RET_TRAP, 0x00010000) == 0x00010000);
    assert(lpr_seccomp_select(SECCOMP_RET_LOG, SECCOMP_RET_TRACE) == SECCOMP_RET_TRACE);
    /* Chain budget: 32768 with 4 per existing filter. */
    assert(lpr_seccomp_chain_fits(4096, 0, 0));
    assert(lpr_seccomp_chain_fits(32768 - 4096 * 7 - 4 * 7, 4096 * 7, 7));
    assert(!lpr_seccomp_chain_fits(32768 - 4096 * 7 - 4 * 7 + 1, 4096 * 7, 7));
    assert(!lpr_seccomp_chain_fits(1, UINT64_MAX, 1));
}

/* ---- host kernel ---------------------------------------------------- */

struct shared {
    volatile int state; /* 1 installed, 2 trapped, 3 install failed */
    volatile int error;
    volatile uint32_t data;
    volatile int nr;
    volatile uint32_t arch;
    volatile uint64_t ip;
};
static struct shared *shared;

static void on_sigsys(int sig, siginfo_t *info, void *context)
{
    (void)sig; (void)context;
    shared->data = (uint32_t)info->si_errno;
    shared->nr = info->si_syscall;
    shared->arch = info->si_arch;
    shared->ip = (uint64_t)(uintptr_t)info->si_call_addr;
    shared->state = 2;
    for (;;) __asm__ volatile("pause");
}

__attribute__((noinline)) static void probe_syscall(const struct lpr_seccomp_data *d)
{
    register uint64_t r10 __asm__("r10") = d->args[3];
    register uint64_t r8 __asm__("r8") = d->args[4];
    register uint64_t r9 __asm__("r9") = d->args[5];
    uint64_t rax = (uint64_t)(int64_t)d->nr;
    __asm__ volatile("syscall" : "+a"(rax) : "D"(d->args[0]), "S"(d->args[1]),
        "d"(d->args[2]), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
}

enum outcome { REJECTED, ACCEPTED, TRAPPED, KILLED };

/* Installs PROG in a child; with PROBE, then makes the probe syscall. */
static enum outcome kernel_run(const struct lpr_seccomp_insn *prog, uint32_t len,
    const struct lpr_seccomp_data *probe, uint32_t *data, int *error)
{
    memset((void *)shared, 0, sizeof(*shared));
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        /* Expected SIGSYS deaths must not wait for a host crash-reporting service. */
        if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0)) _exit(90);
        struct sigaction action = {.sa_sigaction = on_sigsys, .sa_flags = SA_SIGINFO};
        if (sigaction(SIGSYS, &action, NULL) || prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) _exit(90);
        struct sock_fprog fprog = {.len = (unsigned short)len, .filter = (struct sock_filter *)prog};
        if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &fprog)) {
            shared->error = errno;
            shared->state = 3;
            _exit(0);
        }
        shared->state = 1;
        if (probe) probe_syscall(probe);
        for (;;) __asm__ volatile("pause");
    }
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    int status = 0, reaped = 0;
    for (;;) {
        int s = shared->state;
        if (s == 3 || s == 2 || (s == 1 && !probe)) break;
        pid_t r = waitpid(child, &status, WNOHANG);
        if (r == child) { reaped = 1; break; }
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - start.tv_sec > 5) {
            kill(child, SIGKILL);
            (void)waitpid(child, &status, 0);
            fprintf(stderr, "child timeout: state %d probe %d len %u\n", s, probe != NULL, len);
            for (uint32_t i = 0; i < len; ++i)
                fprintf(stderr, "  %2u: code %#06x jt %u jf %u k %#x\n", i, prog[i].code,
                    prog[i].jt, prog[i].jf, prog[i].k);
            abort();
        }
        sched_yield();
    }
    if (!reaped) { kill(child, SIGKILL); assert(waitpid(child, &status, 0) == child); }
    int state = shared->state;
    *error = shared->error;
    *data = shared->data;
    if (state == 3) return REJECTED;
    if (!probe) { assert(state == 1); return ACCEPTED; }
    if (state == 2) return TRAPPED;
    /* Killed by the filter itself: SIGSYS without a handler run. */
    assert(state == 1 && WIFSIGNALED(status) && WTERMSIG(status) == SIGSYS);
    return KILLED;
}

static const uint16_t seccomp_codes[] = {
    BPF_LD | BPF_W | BPF_ABS, BPF_LD | BPF_W | BPF_LEN, BPF_LDX | BPF_W | BPF_LEN,
    BPF_RET | BPF_K, BPF_RET | BPF_A,
    BPF_ALU | BPF_ADD | BPF_K, BPF_ALU | BPF_ADD | BPF_X, BPF_ALU | BPF_SUB | BPF_K,
    BPF_ALU | BPF_SUB | BPF_X, BPF_ALU | BPF_MUL | BPF_K, BPF_ALU | BPF_MUL | BPF_X,
    BPF_ALU | BPF_DIV | BPF_K, BPF_ALU | BPF_DIV | BPF_X, BPF_ALU | BPF_AND | BPF_K,
    BPF_ALU | BPF_AND | BPF_X, BPF_ALU | BPF_OR | BPF_K, BPF_ALU | BPF_OR | BPF_X,
    BPF_ALU | BPF_XOR | BPF_K, BPF_ALU | BPF_XOR | BPF_X, BPF_ALU | BPF_LSH | BPF_K,
    BPF_ALU | BPF_LSH | BPF_X, BPF_ALU | BPF_RSH | BPF_K, BPF_ALU | BPF_RSH | BPF_X,
    BPF_ALU | BPF_NEG, BPF_LD | BPF_IMM, BPF_LDX | BPF_IMM, BPF_MISC | BPF_TAX,
    BPF_MISC | BPF_TXA, BPF_LD | BPF_MEM, BPF_LDX | BPF_MEM, BPF_ST, BPF_STX,
    BPF_JMP | BPF_JA, BPF_JMP | BPF_JEQ | BPF_K, BPF_JMP | BPF_JEQ | BPF_X,
    BPF_JMP | BPF_JGT | BPF_K, BPF_JMP | BPF_JGT | BPF_X, BPF_JMP | BPF_JGE | BPF_K,
    BPF_JMP | BPF_JGE | BPF_X, BPF_JMP | BPF_JSET | BPF_K, BPF_JMP | BPF_JSET | BPF_X,
};
/* Valid classic BPF that seccomp refuses, plus near misses. */
static const uint16_t other_codes[] = {
    BPF_ALU | BPF_MOD | BPF_K, BPF_ALU | BPF_MOD | BPF_X, BPF_LD | BPF_H | BPF_ABS,
    BPF_LD | BPF_B | BPF_ABS, BPF_LD | BPF_W | BPF_IND, BPF_LD | BPF_H | BPF_IND,
    BPF_LD | BPF_B | BPF_IND, BPF_LDX | BPF_B | BPF_MSH, BPF_RET | BPF_X,
    BPF_LD | BPF_H | BPF_IMM, BPF_ALU | BPF_NEG | BPF_X, BPF_JMP | BPF_JA | BPF_X,
    BPF_LDX | BPF_W | BPF_ABS, BPF_MISC | 0x08, 0x0f, 0xff,
};

static uint32_t pick_k(void)
{
    static const uint32_t ks[] = {0, 1, 2, 3, 4, 8, 12, 15, 16, 20, 31, 32, 33, 56, 60, 63, 64,
        0xffff, 0x10000, 0x7fffffff, 0x80000000, 0xfffff000, 0xffffffff};
    switch (below(4)) {
    case 0: return (uint32_t)next();
    case 1: return below(70);
    default: return ks[below(N(ks))];
    }
}

static void random_program(struct lpr_seccomp_insn *p, uint32_t len)
{
    for (uint32_t i = 0; i < len; ++i) {
        uint32_t r = below(100);
        uint16_t code = r < 80 ? seccomp_codes[below(N(seccomp_codes))] :
            r < 95 ? other_codes[below(N(other_codes))] : (uint16_t)next();
        p[i] = I(code, (uint8_t)below(len + 1), (uint8_t)below(len + 1), pick_k());
        if (code == BPF_ST || code == BPF_STX || code == (BPF_LD | BPF_MEM) || code == (BPF_LDX | BPF_MEM))
            p[i].k = below(18);
        if (code == (BPF_JMP | BPF_JA)) p[i].k = below(len + 1);
        if (code == (BPF_LD | BPF_W | BPF_ABS) && below(2)) p[i].k = 4 * below(17);
    }
    if (below(10) < 8) p[len - 1] = I(below(2) ? BPF_RET | BPF_K : BPF_RET | BPF_A, 0, 0, pick_k());
}

static void verifier_differential(unsigned rounds)
{
    struct lpr_seccomp_insn p[24];
    unsigned accepted = 0;
    for (unsigned round = 0; round < rounds; ++round) {
        uint32_t len = 1 + below(N(p));
        random_program(p, len);
        uint32_t data; int error;
        enum outcome kernel = kernel_run(p, len, NULL, &data, &error);
        int ours = lpr_seccomp_bpf_check(p, len);
        if ((kernel == ACCEPTED) != !ours || (kernel == REJECTED && error != EINVAL)) {
            fprintf(stderr, "verifier mismatch round %u: kernel %s errno %d, ours %d\n", round,
                kernel == ACCEPTED ? "accepts" : "rejects", error, ours);
            for (uint32_t i = 0; i < len; ++i)
                fprintf(stderr, "  %2u: code %#06x jt %u jf %u k %#x\n", i, p[i].code, p[i].jt, p[i].jf, p[i].k);
            abort();
        }
        accepted += kernel == ACCEPTED;
    }
    printf("verifier vs kernel: %u programs, %u accepted, all agree\n", rounds, accepted);
}

/* Programs that always end in TRAP | (value & 0xffff). */
static uint32_t trap_program(struct lpr_seccomp_insn *p, uint32_t body)
{
    for (uint32_t i = 0; i < body; ++i) {
        uint32_t r = below(100);
        uint16_t code = r < 4 ? BPF_RET | BPF_K : seccomp_codes[below(N(seccomp_codes))];
        if (code == (BPF_RET | BPF_A)) code = BPF_MISC | BPF_TAX;
        uint32_t k = pick_k();
        switch (code) {
        case BPF_RET | BPF_K: k = SECCOMP_RET_TRAP | (k & 0xffff); break;
        case BPF_LD | BPF_W | BPF_ABS: k = 4 * below(16); break;
        case BPF_ALU | BPF_DIV | BPF_K: if (!k) k = 1; break;
        case BPF_ALU | BPF_LSH | BPF_K: case BPF_ALU | BPF_RSH | BPF_K: k &= 31; break;
        case BPF_ST: case BPF_STX: case BPF_LD | BPF_MEM: case BPF_LDX | BPF_MEM: k = below(16); break;
        case BPF_JMP | BPF_JA: k = below(body - i); break;
        }
        /* Jumps land inside the body or on the epilogue's first insn. */
        uint8_t room = (uint8_t)(body - i);
        p[i] = I(code, (uint8_t)below(room), (uint8_t)below(room), k);
    }
    p[body] = I(BPF_ALU | BPF_AND | BPF_K, 0, 0, 0xffff);
    p[body + 1] = I(BPF_ALU | BPF_OR | BPF_K, 0, 0, SECCOMP_RET_TRAP);
    p[body + 2] = I(BPF_RET | BPF_A, 0, 0, 0);
    return body + 3;
}

static void interpreter_differential(unsigned rounds)
{
    struct lpr_seccomp_insn p[64 + 3];
    struct lpr_seccomp_data probe = {0};
    uint32_t data; int error;
    /* The IP is the probe's return address: learn it once. */
    const struct lpr_seccomp_insn always[] = {I(BPF_RET | BPF_K, 0, 0, SECCOMP_RET_TRAP | 0x1234)};
    probe.nr = 39;
    assert(kernel_run(always, 1, &probe, &data, &error) == TRAPPED && data == 0x1234);
    assert(shared->nr == 39 && shared->arch == LPR_SECCOMP_AUDIT_ARCH_X86_64);
    const uint64_t ip = shared->ip;
    unsigned compared = 0, killed = 0;
    for (unsigned round = 0; round < rounds; ++round) {
        uint32_t len = trap_program(p, 1 + below(64));
        if (lpr_seccomp_bpf_check(p, len)) continue; /* scratch read before write */
        /* Linux passes uretprobe (335) and uprobe (336) through without
         * running the filters; that is the entry's rule, not cBPF's. */
        int32_t nr;
        do nr = (int32_t)below(1024); while (nr == 335 || nr == 336);
        probe = (struct lpr_seccomp_data){.nr = nr,
            .arch = LPR_SECCOMP_AUDIT_ARCH_X86_64, .instruction_pointer = ip};
        for (unsigned i = 0; i < 6; ++i) probe.args[i] = below(3) ? next() : pick_k();
        uint32_t ours = lpr_seccomp_bpf_run(p, len, &probe);
        enum outcome kernel = kernel_run(p, len, &probe, &data, &error);
        int agree = kernel == TRAPPED ? ours == (SECCOMP_RET_TRAP | data) && shared->ip == ip :
            kernel == KILLED && ours == 0;
        if (!agree) {
            fprintf(stderr, "interpreter mismatch round %u: kernel %d data %#x, ours %#x\n",
                round, kernel, data, ours);
            for (uint32_t i = 0; i < len; ++i)
                fprintf(stderr, "  %2u: code %#06x jt %u jf %u k %#x\n", i, p[i].code, p[i].jt, p[i].jf, p[i].k);
            abort();
        }
        ++compared;
        killed += kernel == KILLED;
    }
    printf("interpreter vs kernel: %u programs (%u divided by X == 0), all agree\n", compared, killed);
}

int main(int argc, char **argv)
{
    fixed_cases();
    puts("seccomp cBPF fixed cases: PASS");
    if (argc > 1 && !strcmp(argv[1], "--no-kernel")) return 0;
    shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(shared != MAP_FAILED);
    unsigned rounds = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 0) : 3000;
    verifier_differential(rounds);
    interpreter_differential(rounds);
    puts("seccomp cBPF vs host kernel: PASS");
    return 0;
}
