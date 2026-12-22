#define _GNU_SOURCE
#include "pthread_impl.h"
#include <pacha/invoke.h>
#include <pachaos/start.h>
#include <stdarg.h>
#include <stdint.h>

/* muslが割り当てた子スタックの先頭に起動情報を置く。
 * 子がTLSを設定して実際のTIDを返すまで親はスレッド一覧を公開しない。 */
struct launch {
    int (*entry)(void *);
    void *arg, *tls;
    int *tid;
};

static void __attribute__((used, noreturn)) start_child(struct launch *l)
{
    struct pacha_ids ids;
    if (__set_thread_area(l->tls) ||
        pacha_invoke(PACHA_SYS_THREAD, PACHA_THREAD_SELF, PACHA_NO_FD, 0, 0, &ids, sizeof ids))
        a_crash();
    __atomic_store_n(l->tid, (int)ids.thread, __ATOMIC_RELEASE);
    __wake(l->tid, 1, 1);
    l->entry(l->arg);
    a_crash();
    __builtin_unreachable();
}

__attribute__((naked)) static void trampoline(void)
{
    __asm__("mov %rsp,%rdi\ncall start_child\nud2");
}

int __clone(int (*entry)(void *), void *stack, int flags, void *arg, ...)
{
    (void)flags;
    va_list ap;
    va_start(ap, arg);
    int *tid = va_arg(ap, int *);
    void *tls = va_arg(ap, void *);
    va_end(ap);
    struct launch *l = (void *)(((uintptr_t)stack - sizeof *l) & -16UL);
    *l = (struct launch){entry, arg, tls, tid};
    *tid = 0;

    struct pacha_system_info info;
    if (pacha_invoke(PACHA_SYS_SYSTEM, PACHA_SYSTEM_INFO, PACHA_NO_FD, 0, 0, &info, sizeof info))
        return -EAGAIN;
    if (!info.cpus || info.cpus > PACHA_BATCH * 64) return -EAGAIN;
    uint64_t mask[PACHA_BATCH];
    for (unsigned i = 0; i < PACHA_BATCH; ++i)
        mask[i] = UINT64_MAX;
    struct pacha_new_thread request = {
        .create = {PACHA_NO_FD, 0, PACHA_R_START},
        .entry = (uintptr_t)trampoline,
        .stack = (uintptr_t)l,
        .affinity = {(uintptr_t)mask, (info.cpus + 63) / 64},
    };
    long fd = pacha_invoke(PACHA_SYS_THREAD, PACHA_THREAD_CREATE, PACHA_LIBC_SELF, &request,
                           sizeof request, 0, 0);
    if (fd < 0) return fd == PACHA_DENIED ? -EPERM : -EAGAIN;
    long rc = pacha_invoke(PACHA_SYS_THREAD, PACHA_THREAD_START, fd, 0, 0, 0, 0);
    pacha_invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, fd, 0, 0, 0, 0);
    if (rc) return -EAGAIN;
    while (!__atomic_load_n(tid, __ATOMIC_ACQUIRE))
        __wait(tid, 0, 0, 1);
    return *tid;
}

/* join側は一覧ロックが外れた瞬間からスタックを破棄できる。
 * detachedなら自分で先に解除し、以後は静的な引数とレジスタだけを使う。 */
_Noreturn void __unmapself(void *base, size_t size)
{
    static const struct pacha_wake wake = {(uintptr_t)&__thread_list_lock, 1, 0};
    static const _Alignas(8) struct pacha_reason done = {0};
    struct pacha_range range = {(uintptr_t)base, size};
    __asm__ volatile(
        "xor %%r8d,%%r8d\n xor %%r9d,%%r9d\n"
        "test %[size],%[size]\n jz 1f\n"
        "mov %[mem],%%eax\n mov %[unmap],%%edi\n mov %[self],%%esi\n"
        "mov %[range],%%rdx\n mov %[rs],%%r10d\n syscall\n"
        "1: movl $0,__thread_list_lock(%%rip)\n"
        "mov %[futex],%%eax\n mov %[op],%%edi\n mov $-1,%%rsi\n"
        "mov %[wake],%%rdx\n mov %[ws],%%r10d\n syscall\n"
        "mov %[thread],%%eax\n mov %[exit],%%edi\n mov $-1,%%rsi\n"
        "mov %[done],%%rdx\n mov %[ds],%%r10d\n syscall\n ud2"
        :
        : [size] "r"(size), [range] "r"(&range), [wake] "r"(&wake), [done] "r"(&done),
          [mem] "i"(PACHA_SYS_MEMORY), [unmap] "i"(PACHA_MEMORY_UNMAP), [self] "i"(PACHA_LIBC_SELF),
          [futex] "i"(PACHA_SYS_FUTEX), [op] "i"(PACHA_FUTEX_WAKE), [thread] "i"(PACHA_SYS_THREAD),
          [exit] "i"(PACHA_THREAD_EXIT), [rs] "i"(sizeof range), [ws] "i"(sizeof wake),
          [ds] "i"(sizeof done)
        : "rax", "rcx", "rdx", "rdi", "rsi", "r8", "r9", "r10", "r11", "cc", "memory");
    __builtin_unreachable();
}
