#define _GNU_SOURCE
#include "seccomp.h"
#include "descriptors.h"
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>

/* Linux の TID は Supervisor の番号空間に属する。native pthread の ID と
 * 混ぜない。親の TID は exec 後も変わらず、fork した子には新たに割り当てる。 */
struct worker {
    registers start;
    struct seccomp_state *seccomp;
    int tid, port;
    struct file_table *files;
    struct local_credentials *credentials;
    int *clear;
    uint64_t mask;
};

/* poll で読み出し可能な FD を監視する側が直ちに再入すると、読み出す側が
 * いつまでも排他区間に入れない。到着順に通し、待機中は CPU を返す。 */
static uint32_t next_ticket, serving;
static uint32_t turn_seq[16];
static unsigned live = 1;
static _Thread_local int tid;
static _Thread_local int *clear_tid;
static _Thread_local jmp_buf finish;

struct robust_head {
    uintptr_t *first;
    long offset;
    uintptr_t *pending;
};
static _Thread_local struct robust_head *robust;

/* ロック取得とリスト追加の間に終了した場合は pending も対象になる。
 * PI 付きのエントリは通常の所有者ワードとして変更しない。 */
static void owner_died(uintptr_t *node)
{
    enum { OWNER = 0x3fffffff, DIED = 0x40000000, WAITERS = 0x80000000u };
    if (!node || (uintptr_t)node & 1) {
        return;
    }
    unsigned *word = (void *)((uintptr_t)node + robust->offset);
    unsigned old = __atomic_load_n(word, __ATOMIC_RELAXED);
    while ((old & OWNER) == (unsigned)thread_id()) {
        if (!__atomic_compare_exchange_n(word, &old, (old & WAITERS) | DIED, 0,
                                         __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
            continue;
        }
        if (old & WAITERS) {
            pacha_sys_futex_wake((struct pacha_wake){(uintptr_t)word, 1, 0});
        }
        break;
    }
}

static void release_robust(void)
{
    if (!robust) {
        return;
    }
    uintptr_t *node = robust->first;
    for (int i = 0; i < 2048 && node && node != (uintptr_t *)robust; ++i) {
        uintptr_t next = *(uintptr_t *)((uintptr_t)node & ~1UL);
        if (node != robust->pending) {
            owner_died(node);
        }
        node = (void *)next;
    }
    owner_died(robust->pending);
    robust = NULL;
}

void thread_exec(void)
{
    robust = NULL;
    clear_tid = NULL;
}

void runtime_lock(void)
{
    /* 待機者は 1 Thread に 1 枚だけで、同時に 2^32 枚は存在しない。
     * 番号ごとの待機スロットに分けることで、解放時に次の順番の Thread だけを起こす。 */
    uint32_t ticket = __atomic_fetch_add(&next_ticket, 1, __ATOMIC_SEQ_CST);
    uint32_t *slot = &turn_seq[ticket & 15];
    for (;;) {
        uint32_t seq = __atomic_load_n(slot, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&serving, __ATOMIC_SEQ_CST) == ticket) break;
        struct pacha_futex_wait wait = {(uintptr_t)slot, PACHA_FOREVER, seq, 0};
        int rc = pacha_sys_futex_wait(wait);
        if (rc && rc != PACHA_AGAIN && rc != PACHA_CANCELLED) sched_yield();
    }
    credentials_select();
}

void runtime_unlock(void)
{
    /* serving 更新後に次番号の待機スロットを更新して起こす。待機側の seq 読取りと
     * serving 確認の順序と対になるため、未登録の待機者も取りこぼさない。 */
    uint32_t next = __atomic_add_fetch(&serving, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&next_ticket, __ATOMIC_SEQ_CST) != next) {
        uint32_t *slot = &turn_seq[next & 15];
        __atomic_add_fetch(slot, 1, __ATOMIC_SEQ_CST);
        pacha_sys_futex_wake((struct pacha_wake){(uintptr_t)slot, INT32_MAX, 0});
    }
}

int thread_id(void)
{
    return tid ? tid : process_id();
}

int single_thread(void)
{
    return live == 1 && !tid;
}

void thread_after_fork(void)
{
    /* 親は FD 表を固定して clone する。親側のロック所有者は子にはいない。 */
    next_ticket = serving = 0;
    memset(turn_seq, 0, sizeof turn_seq);
    live = 1;
    tid = 0;
    seccomp_after_fork();
    credentials_after_fork();
    files_after_fork();
    thread_exec();
}

static void *start_worker(void *arg)
{
    struct worker child = *(struct worker *)arg;
    free(arg);
    tid = child.tid;
    seccomp_enter_thread(child.seccomp);
    files_enter(child.files);
    thread_port(child.port);
    credentials_enter(child.credentials);
    clear_tid = child.clear;
    signal_swap(child.mask, NULL);
    /* ゲストは exit 直前に自分のスタックを解除できる。native のスタックに
     * 戻ってからLPRの呼出用・例外用スタックを返し、pthread 自身の終了処理に任せる。 */
    if (!setjmp(finish)) {
        enter_linux(child.start);
    }
    release_linux_stacks();
    return NULL;
}

static long clone_thread(registers *r, const registers *original)
{
    const unsigned required = CLONE_VM | CLONE_SIGHAND | CLONE_THREAD | CLONE_FILES | CLONE_FS;
    const unsigned optional = CLONE_SETTLS | CLONE_PARENT_SETTID | CLONE_CHILD_SETTID |
                              CLONE_CHILD_CLEARTID | CLONE_SYSVSEM | CLONE_DETACHED;
    unsigned long flags = r->rdi;
    if (requests_namespace(flags)) return -EPERM;
    if ((flags & required) != required || !r->rsi) {
        return -EINVAL;
    }
    if (flags & ~(unsigned long)(required | optional)) {
        return -ENOSYS;
    }
    if (r->rsi >= (1ull << 47) || ((flags & CLONE_SETTLS) && r->r8 >= (1ull << 47))) {
        return -EINVAL;
    }
    if ((flags & CLONE_PARENT_SETTID) && !r->rdx) {
        return -EFAULT;
    }
    if ((flags & CLONE_CHILD_SETTID) && !r->r10) {
        return -EFAULT;
    }
    struct worker *w = calloc(1, sizeof *w);
    if (!w) {
        return -ENOMEM;
    }

    int id = register_thread(&w->port);
    if (id < 0) {
        free(w);
        return id;
    }

    w->start = *original;
    w->start.rsp = r->rsi;
    w->start.rax = 0;
    if (flags & CLONE_SETTLS) {
        w->start.fs = r->r8;
    }

    w->tid = id;
    w->files = files_share();
    w->credentials = credentials_share();
    w->mask = signal_mask();
    if (flags & CLONE_CHILD_CLEARTID) {
        w->clear = (int *)r->r10;
    }

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t native;
    w->seccomp = seccomp_clone(id);
    int rc = w->seccomp ? pthread_create(&native, &attr, start_worker, w) : ENOMEM;
    pthread_attr_destroy(&attr);
    if (rc) {
        if (w->seccomp) seccomp_drop(w->seccomp);
        job_call(LPRS_THREAD_EXIT, id, 0);
        pacha_sys_fd_close(w->port);
        files_leave(w->files);
        credentials_release(w->credentials);
        free(w);
        return -rc;
    }

    /* 子が最初の例外から復帰するまでは親が runtime を保持する。 */
    ++live;
    if (flags & CLONE_PARENT_SETTID) {
        *(int *)r->rdx = id;
    }

    if (flags & CLONE_CHILD_SETTID) {
        *(int *)r->r10 = id;
    }
    return id;
}

static _Noreturn void leave_thread(int status)
{
    /* longjmpで呼出用スタックを離れる前に、失効する配送先を解除する。 */
    disable_linux_signals();
    release_robust();
    if (clear_tid) {
        __atomic_store_n(clear_tid, 0, __ATOMIC_RELEASE);
        pacha_sys_futex_wake((struct pacha_wake){(uintptr_t)clear_tid, 1, 0});
    }
    if (!--live) {
        _Exit(status);
    }
    /* 最後の FIFO とソケットの閉鎖には、この Thread の要求端が必要。 */
    files_leave(NULL);
    job_call(LPRS_THREAD_EXIT, thread_id(), 0);
    if (tid) {
        pacha_sys_fd_close(job_port());
    }
    seccomp_drop(NULL);
    credentials_enter(NULL);
    runtime_unlock();
    if (tid) {
        longjmp(finish, 1);
    }
    pthread_exit(NULL);
}

_Noreturn void seccomp_kill_thread(int sig)
{
    leave_thread(-sig);
}

/* clone3 はスタックの下端と長さ、clone は初期 RSP を受け取る。
 * 子へ戻すレジスタは変換前の syscall 呼出時のものを残す。 */
static long clone3_thread(registers *r)
{
    struct clone_args {
        uint64_t flags, pidfd, child_tid, parent_tid, signal, stack, size, tls;
        uint64_t set_tid, set_tid_size, cgroup;
    } args = {0};
    if (r->rsi < 64) {
        return -EINVAL;
    }
    if (r->rsi > sizeof args) {
        return -E2BIG;
    }
    if (!r->rdi) {
        return -EFAULT;
    }
    memcpy(&args, (void *)r->rdi, r->rsi);
    if (args.set_tid_size || args.cgroup) {
        return -ENOSYS;
    }
    if (!(args.flags & CLONE_THREAD)) {
        return clone_process(r, args.flags, args.signal, args.stack, args.size, args.parent_tid,
                             args.child_tid, args.tls, args.pidfd);
    }
    if (args.signal || !args.stack || !args.size || args.stack > UINT64_MAX - args.size) {
        return -EINVAL;
    }
    registers call = {.rdi = args.flags,
                      .rsi = args.stack + args.size,
                      .rdx = args.parent_tid,
                      .r10 = args.child_tid,
                      .r8 = args.tls};
    return clone_thread(&call, r);
}

long thread_call(registers *r)
{
    switch (r->rax) {
    case SYS_clone:
        return clone_thread(r, r);
    case SYS_clone3:
        return clone3_thread(r);
    case SYS_set_robust_list:
        if (r->rsi != sizeof *robust) {
            return -EINVAL;
        }
        robust = (void *)r->rdi;
        return 0;
    case SYS_get_robust_list:
        if (r->rdi && (int)r->rdi != thread_id()) {
            return -ESRCH;
        }
        if (!r->rsi || !r->rdx) {
            return -EFAULT;
        }
        *(struct robust_head **)r->rsi = robust;
        *(size_t *)r->rdx = sizeof *robust;
        return 0;
    case SYS_exit:
        leave_thread(r->rdi);
    case SYS_gettid:
        return thread_id();
    case SYS_set_tid_address:
        clear_tid = (int *)r->rdi;
        return thread_id();
    default:
        return -ENOSYS;
    }
}

/* musl の時限待機は絶対時刻を渡す。WAIT は相対時刻なので、変換を
 * 一度だけ行い、カーネル側の値比較と待機登録を不可分にする。 */
long linux_futex(registers *r)
{
    enum {
        WAIT = 0, WAKE = 1,
        REQUEUE = 3,
        CMP_REQUEUE = 4,
        WAIT_BITSET = 9,
        WAKE_BITSET = 10,
        REALTIME = 256
    };
    int op = r->rsi & ~128;
    long result;
    if (op == REQUEUE || op == CMP_REQUEUE) {
        if (!r->rdi || !r->r8) {
            return -EFAULT;
        }
        if ((r->rdi | r->r8) & 3 || (int)r->rdx < 0 || (int)r->r10 < 0) {
            return -EINVAL;
        }
        struct pacha_requeue move = {r->rdi, r->r8, r->r9, r->rdx, r->r10, 0};
        /* native 側は必ず比較する。無条件の REQUEUE は値が変わったら再試行する。 */
        do {
            if (op == REQUEUE) {
                move.expected = __atomic_load_n((unsigned *)r->rdi, __ATOMIC_RELAXED);
            }
            result = pacha_sys_futex_requeue(move);
        } while (op == REQUEUE && result == PACHA_AGAIN);
        if (result == PACHA_AGAIN) {
            return -EAGAIN;
        }
        if (result == PACHA_FAULT) {
            return -EFAULT;
        }
        return result < 0 ? -EINVAL : result;
    }
    if (op == WAKE_BITSET || (op & ~REALTIME) == WAIT_BITSET) {
        if (!(unsigned)r->r9) return -EINVAL;
        if ((unsigned)r->r9 != UINT32_MAX) return -ENOSYS;
        if (op == WAKE_BITSET) op = WAKE;
    }
    if (op == WAIT || (op & ~REALTIME) == WAIT_BITSET) {
        uint64_t end = PACHA_FOREVER;
        if (r->r10) {
            if (to_ns(*(struct timespec *)r->r10, &end)) return -EINVAL;
            if (op & REALTIME) {
                struct pacha_time now;
                if (pacha_sys_time_read((struct pacha_value){PACHA_REALTIME}, &now))
                    return -EIO;
                end = end > now.ns ? end - now.ns : 0;
            }
            if (op == WAIT || (op & REALTIME)) {
                if (__builtin_add_overflow(monotonic_ns(), end, &end) || end == PACHA_FOREVER)
                    return -EOVERFLOW;
            }
            if (!end) end = 1;
        }
        struct pacha_futex_wait w = {r->rdi, end, r->rdx, 0};
        runtime_unlock();
        result = interruptible_futex_wait(w);
        runtime_lock();
        switch (result) {
        case PACHA_AGAIN: return -EAGAIN;
        case PACHA_TIMEOUT: return -ETIMEDOUT;
        case PACHA_CANCELLED: return -EINTR;
        case PACHA_FAULT: return -EFAULT;
        default: return result < 0 ? -EINVAL : result;
        }
    }
    runtime_unlock();
    result = __pachaos_native_syscall(SYS_futex, r->rdi, op, r->rdx, r->r10, r->r8, r->r9);
    runtime_lock();
    return result == -ECANCELED ? -EINTR : result;
}
