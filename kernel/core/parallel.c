#include "parallel.h"
#include "internal.h"
#include "api.h"
#include "vm_internal.h"

#ifdef __FRAMAC__
extern uint32_t read_atomic(uint32_t *, int);
extern void write_atomic(uint32_t *, uint32_t, int);
extern uint32_t add_atomic(uint32_t *, uint32_t, int);
#define __atomic_load_n read_atomic
#define __atomic_store_n write_atomic
#define __atomic_fetch_add add_atomic
#endif

static void cpu_relax(void)
{
#if defined(__x86_64__) && !defined(__FRAMAC__)
    __asm__ volatile("pause" ::: "memory");
#endif
}

bool parallel_try_enter(struct publication *p, uint32_t cpu)
{
    if (cpu >= p->count || __atomic_load_n(&p->members[cpu].active, __ATOMIC_RELAXED))
        __builtin_trap();
    uint32_t *active = &p->members[cpu].active;
    if (__atomic_load_n(&p->editing, __ATOMIC_ACQUIRE))
        return false;
    /* 編集側の禁止公開と参加側の在席公開がすれ違わないよう、双方の
     * store→loadを同じ全順序に置く。acquire/releaseだけでは両方0を読める。 */
    __atomic_store_n(active, 1, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&p->editing, __ATOMIC_SEQ_CST))
        return true;
    __atomic_store_n(active, 0, __ATOMIC_RELEASE);
    return false;
}

void parallel_enter(struct publication *p, uint32_t cpu)
{
    while (!parallel_try_enter(p, cpu))
        cpu_relax();
}

void parallel_leave(struct publication *p, uint32_t cpu)
{
    if (cpu >= p->count || !__atomic_load_n(&p->members[cpu].active, __ATOMIC_RELAXED))
        __builtin_trap();
    __atomic_store_n(&p->members[cpu].active, 0, __ATOMIC_RELEASE);
}

void edit_begin(struct publication *p)
{
    /* 編集要求を到着順に処理する。未完了数は固定した参加CPU数以下。 */
    uint32_t ticket = __atomic_fetch_add(&p->next, 1, __ATOMIC_RELAXED);
    while (__atomic_load_n(&p->owner, __ATOMIC_ACQUIRE) != ticket)
        cpu_relax();
    __atomic_store_n(&p->editing, 1, __ATOMIC_SEQ_CST);
    for (uint32_t i = 0; i < p->count; ++i)
        while (__atomic_load_n(&p->members[i].active, __ATOMIC_SEQ_CST))
            cpu_relax();
}

void edit_end(struct publication *p)
{
    __atomic_store_n(&p->editing, 0, __ATOMIC_RELEASE);
    __atomic_fetch_add(&p->owner, 1, __ATOMIC_RELEASE);
}

void guard_take(struct lock_guard *guard, struct klock *lock, enum lock_rank rank, uint64_t id)
{
    if (lock_enter(lock_current(), guard, lock, rank, id))
        __builtin_trap();
}

void guard_drop(struct lock_guard *guard)
{
    if (lock_leave(lock_current(), guard))
        __builtin_trap();
}

int dispatch_ready(struct cpu *cpu, uint64_t time)
{
    struct lock_guard queue, thread;
    for (;;) {
        guard_take(&queue, &cpu->queue_lock, LOCK_CPU, cpu->id);
        struct thread *next = queue_next(cpu);
        guard_drop(&queue);
        if (!next)
            return AGAIN;
        /* 参加中なので格納領域は有効でも、先頭候補は移動済みかもしれない。 */
        guard_take(&thread, &next->run_lock, LOCK_THREAD, (uintptr_t)next);
        guard_take(&queue, &cpu->queue_lock, LOCK_CPU, cpu->id);
        bool same = next == queue_next(cpu);
        int error = same ? sched_dispatch(cpu, time) : AGAIN;
        guard_drop(&queue);
        guard_drop(&thread);
        if (same)
            return error;
    }
}

int steal_ready(struct cpu *source, struct cpu *idle)
{
    if (source == idle)
        return INVALID;
    struct lock_guard thread, a, b;
    guard_take(&a, &source->queue_lock, LOCK_CPU, source->id);
    struct thread *th = sched_candidate(source, idle);
    guard_drop(&a);
    if (!th)
        return AGAIN;
    struct cpu *first = source->id < idle->id ? source : idle;
    struct cpu *second = first == source ? idle : source;
    guard_take(&thread, &th->run_lock, LOCK_THREAD, (uintptr_t)th);
    guard_take(&a, &first->queue_lock, LOCK_CPU, first->id);
    guard_take(&b, &second->queue_lock, LOCK_CPU, second->id);
    int error = sched_steal(source, idle, th);
    guard_drop(&b);
    guard_drop(&a);
    guard_drop(&thread);
    return error;
}

enum scope { EDIT, LOCAL, ALLOCATE };

/* 新しい操作は、同時実行できる根拠をここで示すまで編集区間で扱う。
 * 入力に依存するFD転送などは、コピー確定後に入口でもう一度検査する。 */
static enum scope scope_of(const struct pacha_regs *r)
{
    uint64_t op = r->rdi & ~PACHA_INLINE;
    switch (r->rax) {
    case PACHA_SYS_FD:
        if (op == PACHA_FD_TABLE)
            return ALLOCATE;
        return op == PACHA_FD_DUP || op == PACHA_FD_CLOSE ||
               op == PACHA_FD_INSPECT || op == PACHA_FD_FLAGS ? LOCAL : EDIT;
    case PACHA_SYS_IPC:
        if (op == PACHA_IPC_PAIR || op == PACHA_IPC_ENDPOINT)
            return ALLOCATE;
        return op >= PACHA_IPC_SEND && op <= PACHA_IPC_TAKE ? LOCAL : EDIT;
    case PACHA_SYS_IO:
        if (op == PACHA_IO_PIPE || op == PACHA_IO_EVENT)
            return ALLOCATE;
        return op == PACHA_IO_READ || op == PACHA_IO_WRITE ? LOCAL : EDIT;
    case PACHA_SYS_MEMORY:
        return op == PACHA_MEMORY_CREATE ? ALLOCATE : op == PACHA_MEMORY_QUERY ? LOCAL : EDIT;
    case PACHA_SYS_FUTEX:
        return op == PACHA_FUTEX_WAIT || op == PACHA_FUTEX_WAKE ? LOCAL : EDIT;
    case PACHA_SYS_TIME:
        return op == PACHA_TIME_TIMER ? ALLOCATE : op == PACHA_TIME_READ ? LOCAL : EDIT;
    case PACHA_SYS_THREAD:
        return op == PACHA_THREAD_YIELD || op == PACHA_THREAD_SELF ||
               op == PACHA_THREAD_TLS ? LOCAL : EDIT;
    case PACHA_SYS_SYSTEM:
        if (op == PACHA_SYSTEM_USAGE) return ALLOCATE; /* 空き数の読取りも割当と直列化する。 */
        return op == PACHA_SYSTEM_INFO || op == PACHA_SYSTEM_RANDOM ||
               op == PACHA_SYSTEM_LOG_READ || op == PACHA_SYSTEM_LOG_WRITE ? LOCAL : EDIT;
    case PACHA_SYS_DEVICE:
        /* 形状と経路は編集区間でだけ変わる。件数の確認はIRQ前半と同じ原子語で
         * 完了できるので、他Taskの通信や別装置の確認を止めない。 */
        return op == PACHA_DEVICE_ACK || op == PACHA_DEVICE_LIST ||
               op == PACHA_DEVICE_INSPECT ? LOCAL : EDIT;
    case PACHA_SYS_WAIT:
        return op == PACHA_WAIT_SLEEP || op == PACHA_WAIT_NEXT || op == PACHA_WAIT_ONCE ?
               LOCAL : EDIT;
    default:
        return EDIT;
    }
}

int64_t sys_parallel(struct sys_context *c, const struct pacha_regs *regs)
{
    const struct pacha_regs *r = regs ? regs : &c->regs;
    enum scope scope = scope_of(r);
    /* 実行権の確認後に終了要求が入ることがある。sys_abortは購読や他の
     * 所有者の資源も外すので、再開時に終了を観測したら必ず編集側に渡す。 */
    if (scope == EDIT || (!regs && (!c->local || c->thread->exiting)))
        return SYS_RELOCK;
    struct task *task = c->thread->task;
    struct lock_guard allocation;
    /* 資源生成は課金と割当を先に保護する。使用中のFDと固定はTask内で閉じ、
     * 退避・再開をまたいでどちらのロックも持ち越さない。 */
    if (scope == ALLOCATE)
        guard_take(&allocation, &c->runtime->allocation, LOCK_FACTORY, (uintptr_t)c->runtime);
    guard_take(&c->access, &task->access, LOCK_FD, (uintptr_t)task);
    if (regs)
        c->local = (r->rdi & PACHA_INLINE) ||
                   (space_local(task->space, r->rdx, r->r10, false) &&
                    space_local(task->space, r->r8, r->r9, true));
    int64_t result = SYS_RELOCK;
    if (c->local)
        result = regs ? pacha_syscall(c, regs) : sys_resume(c);
    guard_drop(&c->access);
    if (scope == ALLOCATE)
        guard_drop(&allocation);
    return result;
}

bool sys_private_fault(struct sys_runtime *rt, struct task *t, uint64_t va, unsigned access)
{
    if (va >= USER_END)
        return false;
    struct lock_guard allocation, task;
    guard_take(&allocation, &rt->allocation, LOCK_FACTORY, (uintptr_t)rt);
    guard_take(&task, &t->access, LOCK_FD, (uintptr_t)t);
    struct address_space *s = t->space;
    uint64_t span, request;
    struct vm_entry *e = vm_lookup(s, va, &span);
    /* 未配置の匿名ページには古いTLBも共有元もない。空間を凍結せず、
     * 初期化した葉から順に公開する。COWと共有ページは編集側で再検査する。 */
    bool done = !s->frozen && e->map && !e->map->memory && !e->map->mmio && !e->page &&
                space_fault(s, va, access, &request) == OK;
    guard_drop(&task);
    guard_drop(&allocation);
    return done;
}
