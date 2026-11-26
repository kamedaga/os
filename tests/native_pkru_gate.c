/* SPDX-License-Identifier: MIT */
/* PROCESS_CREATE PKRU gate: a gated child may SYSCALL only while
 * (PKRU & mask) == value. A denied SYSCALL does not run and returns
 * SYSCALL_ERR_INVALID, leaving PKRU as it was. A denied EXIT does not exit
 * and a denied SEND/CALL is not delivered to a waiting receiver. CLONE keeps
 * the gate and EXEC_FROM may neither drop nor change it.
 * Boot-only init image. */
#include <stdint.h>
#include <stddef.h>
#include "pacha/ipc.h"
#include "pacha/syscall.h"
#ifdef PKRU_GATE_LPR_HOST
/* Hosted in a Linux process under LPR on real hardware: native calls go
 * through tests/native_pkru_gate_lpr_host.c, output through Linux write. */
#include <string.h>
#include <unistd.h>
#endif

#define STR1(x) #x
#define STR(x) STR1(x)
#define PAGE 4096ul
#define CONTROL 0x42000000ul
#define CODE 0x44000000ul
#define STACK 0x45000000ul
#define RW (PACHA_PROT_READ | PACHA_PROT_WRITE)
#define VMO_RIGHTS (PACHA_FD_RIGHT_MAP_READ | PACHA_FD_RIGHT_MAP_WRITE | PACHA_FD_RIGHT_MAP_EXEC | PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_DUP)
#define PROCESS_RIGHTS (PACHA_FD_RIGHT_MAP_INTO | PACHA_FD_RIGHT_SPAWN | PACHA_FD_RIGHT_SET_CONTEXT | PACHA_FD_RIGHT_KILL | PACHA_FD_RIGHT_WAIT | PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_DUP)
#define LOAD(x) __atomic_load_n(&(x), __ATOMIC_ACQUIRE)
#define STORE(x, v) __atomic_store_n(&(x), (v), __ATOMIC_RELEASE)

/* Key 1 is the "trusted" key: closed = AD|WD for key 1 (bits 2,3). */
#define GATE_MASK 0xcu
#define GATE_VALUE 0u
#define PKRU_CLOSED 0xcu
/* Key 2 closed, key 1 open: admitted, and distinct from every default. */
#define PKRU_OPEN_MARK 0x30u

/* Every field is written by the child without a syscall; the parent reads. */
struct control {
    uint64_t phase;            /* 0 */
    uint64_t initial_pkru;     /* 8 */
    uint64_t unused0[11];      /* 16 */
    uint64_t after_rax[2];     /* 104, 112: denied GETTID, EXIT */
    uint64_t after_pkru;       /* 120: PKRU after the denied GETTID */
    uint64_t resched_bad;      /* 128 */
    uint64_t admitted_tid;     /* 136 */
    uint64_t survived_exit;    /* 144 */
    uint64_t past_fatal;       /* 152 */
    uint64_t setup_error;      /* 160 */
    uint64_t release;          /* 168: parent ends phase 2 */
    uint64_t spins;            /* 176 */
    uint64_t clone_rights;     /* 184: written by the parent */
    uint64_t fork_started;     /* 192 */
    uint64_t fork_past_fatal;  /* 200 */
    uint64_t exec_denied_rax;  /* 208: denied GETTID in the exec'd image */
    uint64_t unused1;          /* 216 */
    uint64_t clone_rax;        /* 224 */
    uint64_t exec_none_rax;    /* 232 */
    uint64_t exec_diff_rax;    /* 240 */
    uint64_t exec_ok;          /* 248 */
    uint64_t exec_pkru;        /* 256 */
    uint64_t exec_past_fatal;  /* 264 */
    uint64_t fork_status[4];   /* 272 */
    uint64_t fork_wait_rax;    /* 304 */
    uint64_t exec_same_rax;    /* 312: only written if EXEC_FROM returned */
    uint64_t unused2[16];      /* 320 */
    uint64_t ipc_after_rax[2]; /* 448: SEND, CALL */
    uint64_t unused3[2];       /* 464 */
    uint64_t fork_denied_rax;  /* 480: denied GETTID in the clone child */
};
_Static_assert(offsetof(struct control, after_rax) == 104 && offsetof(struct control, fork_denied_rax) == 480,
    "control layout");
/* IPC endpoint granted to the gated child; a receiver in init waits on the peer. */
#define CHILD_IPC_FD 22
#define IPC_MARKER 0x5eed0001
#define WAIT_UNINTERRUPTIBLE 2
_Static_assert(WAIT_UNINTERRUPTIBLE == PACHA_WAIT_UNINTERRUPTIBLE, "wait flag");
#define CLONE_EXIT 0x55
/* PROCESS_WAIT state word for a normal exit (process_abi.state_exited). */
#define PROCESS_STATE_EXITED 2
#define EXEC_EXIT 0x66
/* Staged-image FD numbers inside the gated child, granted at creation. */
#define STAGED_NONE 16
#define STAGED_DIFF 18
#define STAGED_SAME 20
extern unsigned char gate_blob[], gate_blob_end[], gate_exec_entry[];

#ifndef PKRU_GATE_LPR_HOST
void *memset(void *p, int value, size_t n) {
    unsigned char *b = p; for (size_t i = 0; i < n; ++i) b[i] = (unsigned char)value; return p;
}
void *memcpy(void *p, const void *q, size_t n) {
    unsigned char *b = p; const unsigned char *s = q;
    for (size_t i = 0; i < n; ++i) b[i] = s[i]; return p;
}
#endif
static void log_line(const char *s) {
    size_t n = 0; while (s[n]) ++n;
#ifdef PKRU_GATE_LPR_HOST
    (void)!write(1, s, n);
#else
    (void)pacha_syscall2(1, (uintptr_t)s, n);
#endif
}
static void log_hex(const char *label, uint64_t v) {
    char buf[40]; unsigned n = 0;
    while (label[n] && n < 16) { buf[n] = label[n]; ++n; }
    buf[n++] = '0'; buf[n++] = 'x';
    for (int shift = 60; shift >= 0; shift -= 4) buf[n++] = "0123456789abcdef"[(v >> shift) & 15];
    buf[n++] = '\n'; buf[n] = 0; log_line(buf);
}
__attribute__((noreturn)) static void fail(unsigned line) {
    char buf[24]; unsigned n = 0; do {buf[n++] = '0' + line % 10; line /= 10;} while (line);
    for (unsigned i = 0; i < n / 2; ++i) {char c = buf[i]; buf[i] = buf[n-i-1]; buf[n-i-1] = c;}
    buf[n++] = '\n'; buf[n] = 0; log_line(buf); log_line("NATIVE_PKRU_GATE=FAIL\n");
#ifdef PKRU_GATE_LPR_HOST
    _exit(1);
#else
    (void)pacha_syscall1(PACHA_PROCESS_SYSCALL_EXIT, 1); __builtin_trap();
#endif
}
#define CHECK(x) do {if (!(x)) fail(__LINE__);} while (0)
static uint64_t now(void) {
    uint64_t ts[2]; CHECK(!pacha_syscall2(PACHA_RUNTIME_SYSCALL_CLOCK_GETTIME, 1, (uintptr_t)ts));
    return ts[0] * 1000000000ull + ts[1];
}
static long vmo(size_t size) {
    long fd = pacha_syscall3(PACHA_FD_SYSCALL_VMO_CREATE, size, VMO_RIGHTS, 0); CHECK(fd >= 16); return fd;
}
static void *alias(long fd, size_t size) {
    long va = pacha_syscall6(PACHA_VM_SYSCALL_MMAP, fd, 0, size, RW, PACHA_MMAP_SHARED, 0);
    CHECK(va >= (long)PAGE); return (void *)(uintptr_t)va;
}
static long map(long process, long fd, uintptr_t va, size_t size, uint64_t prot, uint64_t flags) {
    return pacha_syscall6(PACHA_PROCESS_SYSCALL_MAP, process, fd, va, size, prot, flags);
}
static long create_with(uint64_t flags, uint64_t gate_word,
    const struct pacha_process_fd_grant *grants, uint64_t count) {
    return pacha_syscall6(PACHA_PROCESS_SYSCALL_CREATE, flags, PROCESS_RIGHTS | PACHA_FD_RIGHT_TRANSFER,
        0, (uintptr_t)grants, count, gate_word);
}
static long create(uint64_t flags, uint64_t gate_word) { return create_with(flags, gate_word, NULL, 0); }
#define THREAD_RIGHTS (PACHA_FD_RIGHT_START | PACHA_FD_RIGHT_WAIT | PACHA_FD_RIGHT_CLOSE | \
    PACHA_FD_RIGHT_SET_CONTEXT | PACHA_FD_RIGHT_TRANSFER)
/* Code, control and stack mapped identically in every image of this test. */
static long populate(long process, long code_fd, long control_fd, uintptr_t entry) {
    CHECK(map(process, code_fd, CODE, PAGE, PACHA_PROT_READ | PACHA_PROT_EXEC, PACHA_PROCESS_MAP_SHARED) == CODE);
    CHECK(map(process, control_fd, CONTROL, PAGE, RW, PACHA_PROCESS_MAP_SHARED) == CONTROL);
    CHECK(map(process, 0, STACK, 8 * PAGE, RW, PACHA_PROCESS_MAP_PRIVATE | PACHA_PROCESS_MAP_ANONYMOUS) == STACK);
    long thread = pacha_syscall6(PACHA_THREAD_SYSCALL_CREATE, process, entry, STACK + 4 * PAGE - 64,
        0, 0, THREAD_RIGHTS);
    CHECK(thread >= 16);
    return thread;
}
static int os_pke(void) {
    uint32_t a = 7, b, c = 0, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    return (c >> 4) & 1; /* OSPKE mirrors this CPU's CR4.PKE */
}

/* Position-independent child. r13 = control. WRPKRU needs ECX = EDX = 0.
 * Every admitted syscall runs with PKRU_OPEN_MARK (key 1 open), every
 * denied one with PKRU_CLOSED. */
#ifdef PKRU_GATE_LPR_HOST
/* Data, not code, in the host: zpoline would rewrite SYSCALLs in an executable
 * file mapping. Only the copy in the child's code VMO is ever executed. */
#define GATE_SECTION_FLAGS "\"a\""
#else
#define GATE_SECTION_FLAGS "\"ax\""
#endif
__asm__(".pushsection gate_code," GATE_SECTION_FLAGS ",@progbits\n"
    ".global gate_blob,gate_blob_end,gate_blob_resume0,gate_blob_resume1,gate_exec_entry\n"
    ".global gate_blob_resume2,gate_blob_resume3\n"
    "gate_blob:\n"
    "mov $" STR(CONTROL) ",%r13\n"
    "xor %ecx,%ecx; rdpkru; mov %rax,8(%r13)\n"
    "movq $1,0(%r13)\n"
    /* Phase 1: denied GETTID returns ERR_INVALID; PKRU stays closed. */
    "mov $" STR(PKRU_CLOSED) ",%eax; xor %ecx,%ecx; xor %edx,%edx; wrpkru\n"
    "mov $" STR(PACHA_RUNTIME_SYSCALL_GETTID) ",%eax; syscall\n"
    "mov %rax,104(%r13)\n"
    "xor %ecx,%ecx; rdpkru; mov %rax,120(%r13)\n"
    /* Phase 2: an admitted PKRU must survive preemption. No syscall until
     * the parent releases; the parent only gets there by running while this
     * loop has not finished, i.e. after this thread was preempted (1 CPU) or
     * while SPINNERS threads compete for the CPUs. */
    "mov $" STR(PKRU_OPEN_MARK) ",%eax; xor %ecx,%ecx; xor %edx,%edx; wrpkru\n"
    "movq $2,0(%r13)\n"
    "2: xor %ecx,%ecx; rdpkru; cmp $" STR(PKRU_OPEN_MARK) ",%eax; je 3f; incq 128(%r13)\n"
    "3: incq 176(%r13); pause; cmpq $0,168(%r13); je 2b\n"
    "mov $" STR(PACHA_RUNTIME_SYSCALL_GETTID) ",%eax; syscall; mov %rax,136(%r13)\n"
    "movq $3,0(%r13)\n"
    /* Phase 3: a denied PROCESS_EXIT must not exit. */
    "mov $" STR(PKRU_CLOSED) ",%eax; xor %ecx,%ecx; xor %edx,%edx; wrpkru\n"
    "mov $0x77,%edi; mov $" STR(PACHA_PROCESS_SYSCALL_EXIT) ",%eax; syscall\n"
    "mov %rax,112(%r13); movq $1,144(%r13)\n"
    /* Phase 3b: denied SEND and CALL (direct IPC) to a waiting receiver.
     * R13/RBX/R15 are IPC extension registers, so they are zeroed. */
    "mov $" STR(PKRU_CLOSED) ",%eax; xor %ecx,%ecx; xor %edx,%edx; wrpkru\n"
    "xor %r13d,%r13d; xor %ebx,%ebx; xor %r15d,%r15d; xor %r8d,%r8d; xor %r9d,%r9d; xor %r12d,%r12d\n"
    "mov $" STR(CHILD_IPC_FD) ",%edi; xor %esi,%esi; xor %edx,%edx; mov $" STR(IPC_MARKER) ",%r10d\n"
    "mov $" STR(PACHA_IPC_SYSCALL_SEND) ",%eax; syscall\n"
    "mov $" STR(CONTROL) ",%r13; mov %rax,448(%r13)\n"
    "mov $" STR(PKRU_CLOSED) ",%eax; xor %ecx,%ecx; xor %edx,%edx; wrpkru\n"
    "xor %r13d,%r13d; xor %ebx,%ebx; xor %r15d,%r15d; xor %r8d,%r8d; xor %r9d,%r9d; xor %r12d,%r12d\n"
    "mov $" STR(CHILD_IPC_FD) ",%edi; mov $" STR(WAIT_UNINTERRUPTIBLE) ",%esi; mov $-1,%rdx\n"
    "mov $" STR(IPC_MARKER) "+1,%r10d\n"
    "mov $" STR(PACHA_IPC_SYSCALL_CALL) ",%eax; syscall\n"
    "mov $" STR(CONTROL) ",%r13; mov %rax,456(%r13)\n"
    "mov $" STR(PKRU_OPEN_MARK) ",%eax; xor %ecx,%ecx; xor %edx,%edx; wrpkru\n"
    "movq $5,0(%r13)\n"
    /* Phase 5: the CLONE child inherits the gate: its denied call returns
     * ERR_INVALID, then an admitted EXIT ends it normally. */
    "mov 184(%r13),%rdi; mov $1,%esi; xor %edx,%edx\n"
    "mov $" STR(PACHA_PROCESS_SYSCALL_CLONE) ",%eax; syscall\n"
    "test %rax,%rax; jnz 5f\n"
    "movq $1,192(%r13)\n"
    "mov $" STR(PKRU_CLOSED) ",%eax; xor %ecx,%ecx; xor %edx,%edx; wrpkru\n"
    "mov $" STR(PACHA_RUNTIME_SYSCALL_GETTID) ",%eax; syscall; mov %rax,480(%r13)\n"
    "mov $" STR(PKRU_OPEN_MARK) ",%eax; xor %ecx,%ecx; xor %edx,%edx; wrpkru\n"
    "mov $" STR(CLONE_EXIT) ",%edi; mov $" STR(PACHA_PROCESS_SYSCALL_EXIT) ",%eax; syscall\n"
    "movq $1,200(%r13); jmp gate_hang\n"
    "5: mov %rax,224(%r13); cmp $16,%rax; jb gate_hang; mov %rax,%rbx\n"
    "6: mov %rbx,%rdi; lea 272(%r13),%rsi; mov $" STR(PACHA_PROCESS_SYSCALL_WAIT) ",%eax; syscall\n"
    "cmp $" STR(PACHA_SYSCALL_ERR_NOT_READY) ",%rax; je 6b; mov %rax,304(%r13)\n"
    "movq $6,0(%r13)\n"
    /* Phase 6: EXEC_FROM into an ungated or differently gated image fails;
     * the three staged images differ only in their gate. */
    "mov $" STR(STAGED_NONE) ",%edi; mov $" STR(STAGED_NONE) "+1,%esi; xor %edx,%edx\n"
    "mov $" STR(PACHA_PROCESS_SYSCALL_EXEC_FROM) ",%eax; syscall; mov %rax,232(%r13)\n"
    "mov $" STR(STAGED_DIFF) ",%edi; mov $" STR(STAGED_DIFF) "+1,%esi; xor %edx,%edx\n"
    "mov $" STR(PACHA_PROCESS_SYSCALL_EXEC_FROM) ",%eax; syscall; mov %rax,240(%r13)\n"
    "movq $7,0(%r13)\n"
    /* Phase 7: the same gate is accepted and gate_exec_entry runs gated. */
    "mov $" STR(STAGED_SAME) ",%edi; mov $" STR(STAGED_SAME) "+1,%esi; xor %edx,%edx\n"
    "mov $" STR(PACHA_PROCESS_SYSCALL_EXEC_FROM) ",%eax; syscall; mov %rax,312(%r13)\n"
    "movq $1,152(%r13)\n"
    "gate_hang: pause; jmp gate_hang\n"
    "gate_exec_entry:\n"
    "mov $" STR(CONTROL) ",%r13; movq $1,248(%r13)\n"
    "xor %ecx,%ecx; rdpkru; mov %rax,256(%r13)\n"
    "mov $" STR(PKRU_CLOSED) ",%eax; xor %ecx,%ecx; xor %edx,%edx; wrpkru\n"
    "mov $" STR(PACHA_RUNTIME_SYSCALL_GETTID) ",%eax; syscall; mov %rax,208(%r13)\n"
    "mov $" STR(PKRU_OPEN_MARK) ",%eax; xor %ecx,%ecx; xor %edx,%edx; wrpkru\n"
    "mov $" STR(EXEC_EXIT) ",%edi; mov $" STR(PACHA_PROCESS_SYSCALL_EXIT) ",%eax; syscall\n"
    "movq $1,264(%r13); jmp gate_hang\n"
    "gate_blob_end:\n"
    ".popsection\n");

#define SPINNERS 16
static unsigned char spin_stacks[SPINNERS][16384] __attribute__((aligned(4096)));
static volatile unsigned spin_stop;
extern void gate_spinner(void);
__asm__(".text\n.global gate_spinner\ngate_spinner: call gate_spin_body; ud2\n");
__attribute__((used, noreturn)) static void gate_spin_body(void) {
    while (!LOAD(spin_stop)) __asm__ volatile("pause");
    (void)pacha_syscall1(PACHA_THREAD_SYSCALL_EXIT, 0);
    __builtin_trap();
}

#define CHANNEL_RIGHTS (PACHA_FD_RIGHT_SEND | PACHA_FD_RIGHT_RECV | PACHA_FD_RIGHT_CALL | \
    PACHA_FD_RIGHT_WAIT | PACHA_FD_RIGHT_POLL | PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_TRANSFER)
static uint64_t channel[2];
static unsigned char receiver_stack[16384] __attribute__((aligned(4096)));
static volatile uint64_t receiver_armed, receiver_done, receiver_word0;
static volatile long receiver_rc = -1;
extern void gate_receiver(void);
__asm__(".text\n.global gate_receiver\ngate_receiver: call gate_receiver_body; ud2\n");
__attribute__((used, noreturn)) static void gate_receiver_body(void) {
    struct pacha_ipc_msg m = {0};
    STORE(receiver_armed, 1);
    receiver_rc = pacha_ipc_message_syscall(PACHA_IPC_SYSCALL_RECV_WAIT, channel[1], 0, &m,
        UINT64_MAX, PACHA_WAIT_UNINTERRUPTIBLE, 0);
    receiver_word0 = m.word0;
    STORE(receiver_done, 1);
    (void)pacha_syscall1(PACHA_THREAD_SYSCALL_EXIT, 0);
    __builtin_trap();
}

static void await_phase(volatile struct control *c, uint64_t phase) {
    const uint64_t until = now() + 20000000000ull;
    while (LOAD(c->phase) < phase) {
        if (c->setup_error) { log_hex("setup_error=", c->setup_error); fail(__LINE__); }
        CHECK(now() < until);
    }
}

int main(void) {
    log_line("NATIVE_PKRU_GATE=START\n");
    const uint64_t flag = PACHA_PROCESS_FLAG_SYSCALL_PKRU_GATE;
    const uint64_t word = ((uint64_t)GATE_VALUE << 32) | GATE_MASK;
    /* Malformed requests fail before any process exists. */
    CHECK(create(0, 1) == PACHA_SYSCALL_ERR_INVALID);
    CHECK(create(1ull << 1, 0) == PACHA_SYSCALL_ERR_INVALID);
    CHECK(create(flag, 0) == PACHA_SYSCALL_ERR_INVALID);
    CHECK(create(flag, (0x10ull << 32) | GATE_MASK) == PACHA_SYSCALL_ERR_INVALID);
    /* Scalar refusal precedes any grant-array access: an unmapped array
     * would otherwise report a mapping error (or raise a pager request). */
    const struct pacha_process_fd_grant *unmapped = (const void *)(uintptr_t)0x10000;
    CHECK(create_with(flag, 0, unmapped, 1) == PACHA_SYSCALL_ERR_INVALID);
    CHECK(create_with(0, 0, unmapped, 1) != PACHA_SYSCALL_ERR_INVALID);
    if (!os_pke()) {
        CHECK(create(flag, word) == PACHA_SYSCALL_ERR_INVALID);
        CHECK(create_with(flag, word, unmapped, 1) == PACHA_SYSCALL_ERR_INVALID);
        log_line("NATIVE_PKRU_GATE=UNSUPPORTED_PASS\n");
        return 0;
    }

    long code_fd = vmo(PAGE), control_fd = vmo(PAGE);
    unsigned char *code = alias(code_fd, PAGE);
    volatile struct control *c = alias(control_fd, PAGE);
    memset(code, 0xcc, PAGE);
    memcpy(code, gate_blob, (size_t)(gate_blob_end - gate_blob));
    memset((void *)c, 0, PAGE);
    c->clone_rights = PACHA_FD_RIGHT_WAIT | PACHA_FD_RIGHT_CLOSE;

    /* EXEC_FROM sources: identical images that differ only in their gate. */
    const uintptr_t exec_entry = CODE + (uintptr_t)(gate_exec_entry - gate_blob);
    const uint64_t diff_word = (0x4ull << 32) | GATE_MASK;
    long staged[3][2];
    const uint64_t staged_flags[3] = { 0, flag, flag }, staged_words[3] = { 0, diff_word, word };
    struct pacha_process_fd_grant grants[7];
    for (unsigned i = 0; i < 3; ++i) {
        staged[i][0] = create(staged_flags[i], staged_words[i]); CHECK(staged[i][0] >= 16);
        staged[i][1] = populate(staged[i][0], code_fd, control_fd, exec_entry);
        for (unsigned k = 0; k < 2; ++k)
            grants[2 * i + k] = (struct pacha_process_fd_grant){
                .source_fd = (uint64_t)staged[i][k], .target_fd = STAGED_NONE + 2 * i + k,
                .rights = k ? THREAD_RIGHTS : PROCESS_RIGHTS, .flags = 0 };
    }
    CHECK(!pacha_syscall3(PACHA_IPC_SYSCALL_CHANNEL_CREATE, (uintptr_t)channel, CHANNEL_RIGHTS, 0));
    grants[6] = (struct pacha_process_fd_grant){ .source_fd = channel[0], .target_fd = CHILD_IPC_FD,
        .rights = CHANNEL_RIGHTS, .flags = 0 };
    long process = create_with(flag, word, grants, 7); CHECK(process >= 16);
    long receiver = pacha_syscall6(PACHA_THREAD_SYSCALL_CREATE, PACHA_PROCESS_SELF_FD,
        (uintptr_t)gate_receiver, (uintptr_t)(receiver_stack + sizeof(receiver_stack)), 0, 0,
        PACHA_FD_RIGHT_START | PACHA_FD_RIGHT_WAIT | PACHA_FD_RIGHT_CLOSE);
    CHECK(receiver >= 16 && !pacha_syscall1(PACHA_THREAD_SYSCALL_START, receiver));
    while (!LOAD(receiver_armed)) __asm__ volatile("pause");
    /* Let it block in RECV_WAIT, so a delivered SEND/CALL would wake it. */
    for (const uint64_t settle = now() + 50000000ull; now() < settle;) {}
    long thread = populate(process, code_fd, control_fd, CODE);

    /* More runnable threads than CPUs, so phase 2 is preempted for real. */
    long spinners[SPINNERS];
    for (unsigned i = 0; i < SPINNERS; ++i) {
        spinners[i] = pacha_syscall6(PACHA_THREAD_SYSCALL_CREATE, PACHA_PROCESS_SELF_FD,
            (uintptr_t)gate_spinner, (uintptr_t)(spin_stacks[i] + sizeof(spin_stacks[i])), 0, 0,
            PACHA_FD_RIGHT_START | PACHA_FD_RIGHT_WAIT | PACHA_FD_RIGHT_CLOSE);
        CHECK(spinners[i] >= 16 && !pacha_syscall1(PACHA_THREAD_SYSCALL_START, spinners[i]));
    }
    CHECK(!pacha_syscall1(PACHA_THREAD_SYSCALL_START, thread));

    await_phase(c, 2);
    /* Run (and enter the kernel) for 300 ms while the child is mid-loop. */
    const uint64_t hold = now() + 300000000ull;
    while (now() < hold) CHECK(LOAD(c->phase) == 2);
    const uint64_t spins_at_release = LOAD(c->spins);
    STORE(c->release, 1);
    await_phase(c, 3);
    log_hex("spins=", spins_at_release);
    log_hex("initial_pkru=", c->initial_pkru);
    log_hex("after_pkru=", c->after_pkru);
    log_hex("resched_bad=", c->resched_bad);
    log_hex("admitted_tid=", c->admitted_tid);
    /* Denied: ERR_INVALID, and PKRU is left exactly as the caller set it. */
    CHECK(c->after_rax[0] == PACHA_SYSCALL_ERR_INVALID);
    CHECK(c->after_pkru == PKRU_CLOSED);
    CHECK(c->resched_bad == 0);
    CHECK(c->admitted_tid != PACHA_SYSCALL_ERR_INVALID && c->admitted_tid < 0x1000000ull);
    log_line("NATIVE_PKRU_GATE_DENY_RETURN=PASS\n");

    await_phase(c, 5);
    CHECK(c->survived_exit == 1 && c->after_rax[1] == PACHA_SYSCALL_ERR_INVALID);
    log_line("NATIVE_PKRU_GATE_NO_SIDE_EFFECT=PASS\n");
    for (unsigned i = 0; i < 2; ++i) CHECK(c->ipc_after_rax[i] == PACHA_SYSCALL_ERR_INVALID);
    /* Still blocked: neither denied message reached the waiting receiver. */
    for (const uint64_t settle = now() + 50000000ull; now() < settle;) CHECK(!LOAD(receiver_done));
    struct pacha_ipc_msg sentinel = { .word0 = 0x5e471e1 };
    CHECK(!pacha_ipc_message_syscall(PACHA_IPC_SYSCALL_SEND, channel[0], &sentinel, 0, 0, 0, 0));
    for (const uint64_t until = now() + 3000000000ull; !LOAD(receiver_done);) CHECK(now() < until);
    log_hex("receiver_rc=", (uint64_t)receiver_rc);
    log_hex("receiver_word0=", receiver_word0);
    CHECK(receiver_rc == 0 && receiver_word0 == 0x5e471e1);
    log_line("NATIVE_PKRU_GATE_IPC=PASS\n");

    await_phase(c, 6);
    log_hex("clone_rax=", c->clone_rax);
    log_hex("fork_status0=", c->fork_status[0]);
    log_hex("fork_status1=", c->fork_status[1]);
    log_hex("fork_denied=", c->fork_denied_rax);
    /* The clone child ran the same image and kept the gate: its denied call
     * returned ERR_INVALID, and its admitted EXIT ended it normally. */
    CHECK(c->fork_denied_rax == PACHA_SYSCALL_ERR_INVALID);
    CHECK(c->clone_rax >= 16 && c->fork_wait_rax == 0 && c->fork_started == 1 && c->fork_past_fatal == 0);
    CHECK(c->fork_status[0] == PROCESS_STATE_EXITED && c->fork_status[1] == CLONE_EXIT);
    log_line("NATIVE_PKRU_GATE_CLONE=PASS\n");

    uint64_t status[4] = {0}, deadline = now() + 10000000000ull;
    long waited;
    while ((waited = pacha_syscall2(PACHA_PROCESS_SYSCALL_WAIT, process,
        (uintptr_t)status)) == PACHA_SYSCALL_ERR_NOT_READY) CHECK(now() < deadline);
    log_hex("exec_none_rax=", c->exec_none_rax);
    log_hex("exec_diff_rax=", c->exec_diff_rax);
    log_hex("exec_pkru=", c->exec_pkru);
    log_hex("exec_denied=", c->exec_denied_rax);
    log_hex("wait_status0=", status[0]);
    log_hex("wait_status1=", status[1]);
    CHECK(c->exec_none_rax == PACHA_SYSCALL_ERR_INVALID && c->exec_diff_rax == PACHA_SYSCALL_ERR_INVALID);
    CHECK(LOAD(c->phase) == 7 && c->exec_ok == 1 && c->exec_same_rax == 0 && c->past_fatal == 0);
    /* The exec'd image is still gated: its denied call returned ERR_INVALID
     * and it ended by its own admitted EXIT, not the first image's denied
     * EXIT(0x77). */
    CHECK(c->exec_denied_rax == PACHA_SYSCALL_ERR_INVALID);
    CHECK(!waited && c->exec_past_fatal == 0);
    CHECK(status[0] == PROCESS_STATE_EXITED && status[1] == EXEC_EXIT);
    log_line("NATIVE_PKRU_GATE_EXEC=PASS\n");

    STORE(spin_stop, 1);
    for (unsigned i = 0; i < SPINNERS; ++i) {
        uint64_t st[4];
        deadline = now() + 3000000000ull;
        while ((waited = pacha_syscall2(PACHA_THREAD_SYSCALL_WAIT, spinners[i], (uintptr_t)st)) ==
            PACHA_SYSCALL_ERR_NOT_READY) CHECK(now() < deadline);
        CHECK(!waited && !pacha_syscall1(PACHA_FD_SYSCALL_CLOSE, spinners[i]));
    }
    CHECK(!pacha_syscall1(PACHA_FD_SYSCALL_CLOSE, thread));
    for (unsigned i = 0; i < 3; ++i)
        for (unsigned k = 0; k < 2; ++k)
            CHECK(!pacha_syscall1(PACHA_FD_SYSCALL_CLOSE, staged[i][k]) || i == 2);
    CHECK(!pacha_syscall1(PACHA_FD_SYSCALL_CLOSE, process));
    CHECK(!pacha_syscall1(PACHA_FD_SYSCALL_CLOSE, receiver));
    log_line("NATIVE_PKRU_GATE=PASS\n");
    return 0;
}
