#include "entry_internal.h"
#include "internal.h"

/*@ assigns \nothing;
    ensures \result != 0 <==> 0 <= value < USER_END;
*/
static bool user_address(uint64_t value)
{
    return value < USER_END;
}

/* FSGSBASEで設定した上位の正準値も割込みをまたいで保持する。
 * 基底はカーネルから参照しない。非正準値は復元命令で#GPになる。 */
/*@ assigns \nothing;
    ensures \result != 0 <==> (base < USER_END || base >= UINT64_MAX - USER_END + 1);
*/
static bool canonical_base(uint64_t base)
{
    return base < USER_END || base >= UINT64_MAX - USER_END + 1;
}

/*@ requires \valid_read(r);
    assigns \nothing;
    ensures \result != 0 ==> 0 <= r->rip < USER_END && 0 <= r->rsp < USER_END;
    ensures \result != 0 ==> (r->fs < USER_END || r->fs >= UINT64_MAX - USER_END + 1);
    ensures \result != 0 ==> (r->gs < USER_END || r->gs >= UINT64_MAX - USER_END + 1);
    ensures \result != 0 ==> (r->rflags & 0x3202) == 0x202;
*/
bool valid_context(const struct pacha_context *r)
{
    /* IOPL、NT、VMなどを復帰先から指定させない。割込み許可は常に維持する。 */
    return user_address(r->rip) && user_address(r->rsp) &&
           canonical_base(r->fs) && canonical_base(r->gs) &&
           (r->rflags & 0x202) == 0x202 && !(r->rflags & ~UINT64_C(0x240fd7));
}

static int initial_files(struct sys_context *c, struct task *t)
{
    struct pacha_new_task a = c->in.new_task;
    struct pacha_initial_fd list[PACHA_BATCH];
    int error = sys_list(c, a.initial, list, sizeof *list);
    if (error)
        return error;
    uint32_t capacity = PACHA_BATCH;
    for (unsigned i = 0; i < a.initial.count; ++i) {
        if (list[i].dest >= INT32_MAX || list[i].source < -1)
            return INVALID;
        if (list[i].dest >= capacity)
            capacity = list[i].dest + 1;
    }
    error = sys_grow(c, &t->files, capacity);
    for (unsigned i = 0; i < a.initial.count && !error; ++i) {
        struct pacha_initial_fd e = list[i];
        struct capability cap = {0};
        if (e.source == -1) {
            if (e.rights & ~a.create.rights)
                return DENIED;
            error = cap_create(&t->object, e.rights, &cap);
        } else {
            error = fd_transfer(sys_files(c), e.source, e.rights, &cap);
        }
        if (!error)
            error = fd_install(&t->files, e.dest, &cap, 0);
        if (error && cap.object)
            sys_drop(c->runtime, &cap);
    }
    return error;
}

static int clone(struct sys_context *c, struct sys_node *n, struct factory *owner)
{
    struct task *src = c->thread->task;
    struct frame *frame;
    int error = sys_storage(sys_ram(c), src->files.count, &frame);
    if (error)
        return error;
    error = task_clone(&n->task, src, owner, n->storage,
                       (struct fd_entry *)frame_data(sys_ram(c), frame), src->files.count);
    if (error)
        buddy_return(sys_ram(c), frame, frame->order);
    else
        n->task.files.backing = frame;
    return error;
}

/* Taskが保持するCPU別のTLB記録は、最後の離脱後にsys_freeで表と一緒に返す。 */
int sys_space_init(struct sys_runtime *rt, struct sys_node *n, struct factory *owner)
{
    void *records;
    uint32_t count = rt->scheduler->count;
    int error = kernel_alloc(rt->vm->ram, owner, sizeof(struct address_space) + sizeof(struct tlb_cpu) * count, &records);
    if (error)
        return error;
    /* exec後は空間の所属Taskが変わる。CPU記録も同じ割当で移し、
     * 元のTaskノードが消えてもVMの一覧から辿れるようにする。 */
    n->storage = records;
    return space_create(n->storage, rt->vm, owner, (struct tlb_cpu *)(n->storage + 1), count, NULL);
}

static int64_t new_task(struct sys_context *c, bool copy)
{
    if (copy && c->target != &c->thread->task->object)
        return DENIED;
    struct job *job = c->thread->task->job;
    if (!job || job->info.state != PACHA_JOB_ACTIVE)
        return CLOSED;
    if (!copy) {
        int error = job_select(c, &job);
        if (error)
            return error;
    }
    struct pacha_create a = c->in.create;
    struct factory *owner;
    int error = sys_factory(c, &a, OBJ_TASK, &owner);
    if (error)
        return error;
    uint32_t fd;
    error = fd_find(sys_files(c), 0, &fd);
    if (error)
        return error;
    struct sys_node *n = sys_new(c->runtime, OBJ_TASK);
    if (!n)
        return NO_MEMORY;
    error = sys_space_init(c->runtime, n, owner);
    if (!error)
        error = copy ? clone(c, n, owner) : task_create(&n->task, owner);
    if (error) {
        if (n->storage && n->storage->root)
            space_destroy(n->storage);
        sys_free(c->runtime, n);
        return error;
    }
    struct task *t = &n->task;
    t->object.flags = SYS_MANAGED;
    /* 所属の取得に失敗しても通常の終了処理が空間を回収できるようにする。
     * cloneでは既に空間を接続済み。初期FDを公開する前に所属を確定する。 */
    if (!copy) {
        error = task_attach_space(t, n->storage);
        if (error)
            space_destroy(n->storage);
    }
    if (!error)
        error = job_join(job, t);
    if (!error && !copy)
        error = initial_files(c, t);
    struct capability cap;
    if (!error)
        error = cap_create(&t->object, a.rights, &cap);
    if (error) {
        task_exit(t, CANCELLED);
        c->runtime->collect = true;
        return error;
    }
    if (fd_install(sys_files(c), fd, &cap, 0))
        __builtin_trap();
    return fd;
}

static int64_t task_op(struct sys_context *c)
{
    struct task *t = (struct task *)c->target;
    struct pacha_control action = c->in.control;
    switch (c->regs.rdi) {
    case PACHA_TASK_CREATE: return new_task(c, false);
    case PACHA_TASK_CLONE: return new_task(c, true);
    case PACHA_TASK_REPLACE: {
        if (t != c->thread->task)
            return DENIED;
        if (c->in.replace.reserved || !valid_context(&c->in.replace.context))
            return INVALID;
        const struct capability *cap = sys_cap(c, c->in.replace.image);
        if (!cap || cap->object->type != OBJ_TASK)
            return BAD_FD;
        if ((cap->rights & (R_MAP | R_CONTROL)) != (R_MAP | R_CONTROL))
            return DENIED;
        /* 空間交換は旧スタックを離れる処理と一緒に実行環境が確定する。 */
        return sys_machine(c);
    }
    case PACHA_TASK_BARRIER: {
        struct pacha_range r = c->in.range;
        if (!user_address(r.address) || !r.bytes || r.bytes > USER_END - r.address)
            return INVALID;
        if (t->state != LIVE || !t->space || t->replacing)
            return BUSY;
        return sys_machine(c);
    }
    case PACHA_TASK_CONTROL:
        if (action.action == PACHA_TERMINATE) {
            c->runtime->collect = true;
            int error = task_exit(t, action.reason);
            return !error && t == c->thread->task ? SYS_EXITED : error;
        }
        if (action.action == PACHA_STOP || action.action == PACHA_RESUME) {
            int error = task_stop(t, action.action == PACHA_STOP);
            if (!error && !t->stopped)
                for (struct thread *p = t->threads; p; p = p->next_member)
                    if (p->state == BLOCKED && !thread_waiting(p) && !thread_paused(p))
                        sched_wake(sched_target(c->runtime->scheduler, p), p);
            return error;
        }
        return INVALID;
    case PACHA_TASK_EXIT: {
        if (c->in.reason.reserved)
            return INVALID;
        int error = task_exit(c->thread->task, c->in.reason.reason);
        return error ? error : SYS_EXITED;
    }
    case PACHA_TASK_INSPECT: {
        struct pacha_task_info *v = &c->out.task_info;
        v->state = t->state;
        v->result = t->state == EXITED ? t->result : 0;
        v->user_ns = t->user_ns;
        v->kernel_ns = t->kernel_ns;
        for (struct thread *p = t->threads; p; p = p->next_member) {
            if (p->user_ns > UINT64_MAX - v->user_ns || p->kernel_ns > UINT64_MAX - v->kernel_ns)
                return LIMIT;
            v->user_ns += p->user_ns;
            v->kernel_ns += p->kernel_ns;
        }
        return OK;
    }
    default: return sys_machine(c);
    }
}

static int affinity(struct sys_context *c, struct pacha_list list, const uint64_t *ceiling,
                    uint32_t words, uint64_t *dest)
{
    if (words > PACHA_BATCH || list.count != words)
        return INVALID;
    int error = sys_list(c, list, dest, sizeof *dest);
    if (error)
        return error;
    struct scheduler *s = c->runtime->scheduler;
    bool any = false;
    for (uint32_t i = 0; i < words; ++i) {
        dest[i] &= ceiling[i];
        for (unsigned j = 0; j < 64; ++j) {
            unsigned cpu = i * 64 + j;
            if (cpu >= s->count || !s->cpus[cpu].online)
                dest[i] &= ~(UINT64_C(1) << j);
        }
        any |= dest[i] != 0;
    }
    return any ? OK : INVALID;
}

/* CPU固有領域まで確保してからTaskに所属させる。失敗時は未公開の
 * ノードを呼出側がsys_freeし、実行用の課金も同時に戻す。 */
int sys_thread_init(struct sys_runtime *rt, struct sys_node *n, struct task *task,
                    struct factory *f, uint32_t words, uint64_t entry, uint64_t stack,
                    uint32_t limit)
{
    if (!words || words > PACHA_BATCH || !limit)
        return INVALID;
    if (rt->execution_bytes) {
        void *state;
        if (rt->execution_bytes < sizeof(struct sys_context))
            return INVALID;
        int error = kernel_alloc(rt->vm->ram, f, rt->execution_bytes, &state);
        if (error)
            return error;
        n->execution = state;
    }
    int error = thread_create(&n->thread, task, f, (struct affinity){n->active, words});
    if (error)
        return error;
    page_copy(n->ceiling, n->active, sizeof n->active);
    n->context = (struct pacha_context){ .rip = entry, .rsp = stack, .rflags = 0x202 };
    n->max_weight = limit;
    if (n->thread.weight > limit)
        sched_weight(&n->thread, limit, 0, true);
    n->thread.object.flags = SYS_MANAGED;
    n->thread.notify = rt->notify;
    return OK;
}

static int64_t new_thread(struct sys_context *c)
{
    struct pacha_new_thread a = c->in.new_thread;
    if (!user_address(a.entry) || !user_address(a.stack))
        return INVALID;
    struct factory *f;
    int error = sys_factory(c, &a.create, OBJ_THREAD, &f);
    if (error)
        return error;
    if (!(a.create.rights & R_START))
        return DENIED;
    uint32_t fd;
    error = fd_find(sys_files(c), 0, &fd);
    if (error)
        return error;
    struct sys_node *n = sys_new(c->runtime, OBJ_THREAD);
    if (!n)
        return NO_MEMORY;
    struct affinity allowed = c->thread->allowed;
    error = affinity(c, a.affinity, allowed.words, allowed.count, n->active);
    if (!error)
        error = sys_thread_init(c->runtime, n, (struct task *)c->target, f, allowed.count,
                                a.entry, a.stack, c->weight_limit ? c->weight_limit : c->thread->base_weight);
    if (error) {
        sys_free(c->runtime, n);
        return error;
    }
    struct capability cap;
    if (cap_create(&n->thread.object, a.create.rights, &cap) ||
        fd_install(sys_files(c), fd, &cap, 0))
        __builtin_trap();
    return fd;
}

static int64_t configure(struct sys_context *c, struct thread *th, struct sys_node *n)
{
    struct pacha_sched_set a = c->in.sched_set;
    if (!a.fields || (a.fields & ~(PACHA_WEIGHT | PACHA_AFFINITY)) ||
        (!!(a.fields & PACHA_WEIGHT) != !!a.weight) ||
        (!(a.fields & PACHA_AFFINITY) && (a.affinity.address || a.affinity.count)))
        return INVALID;
    if (th->state == SAVING || th->state == DEAD)
        return BUSY;
    if (a.weight > n->max_weight)
        return DENIED;
    uint64_t next[PACHA_BATCH];
    if (a.fields & PACHA_AFFINITY) {
        int error = affinity(c, a.affinity, n->ceiling, th->allowed.count, next);
        if (error)
            return error;
        struct affinity old = th->allowed;
        th->allowed.words = next;
        if ((th->state == RUNNING || th->state == READY) && !cpu_allowed(th, th->cpu)) {
            if (th->state == RUNNING)
                error = BUSY;
            else
                error = sched_migrate(th, sched_target(c->runtime->scheduler, th));
        }
        th->allowed = old;
        if (error)
            return error;
    }
    if (a.fields & PACHA_WEIGHT) {
        /* 遠隔CPUが実行中なら、そのCPUが最後に公開した計上区間を旧重みで閉じる。 */
        bool kernel = th->state != RUNNING || !th->cpu->in_user;
        int error = sched_weight(th, a.weight, c->now, kernel);
        if (error)
            return error;
    }
    if (a.fields & PACHA_AFFINITY)
        page_copy(n->active, next, th->allowed.count * sizeof *next);
    return OK;
}

int64_t sys_execution(struct sys_context *c)
{
    if (c->regs.rax == PACHA_SYS_TASK)
        return task_op(c);
    if (c->regs.rdi == PACHA_THREAD_CREATE)
        return new_thread(c);
    struct thread *th = (struct thread *)c->target;
    struct sys_node *n = th && (th->object.flags & SYS_MANAGED) ?
        (struct sys_node *)((unsigned char *)th - offsetof(struct sys_node, thread)) : NULL;
    switch (c->regs.rdi) {
    case PACHA_THREAD_START: return thread_start(sched_target(c->runtime->scheduler, th), th);
    case PACHA_THREAD_CONTEXT:
        if (c->in.context_io.write > 1 || c->in.context_io.reserved)
            return INVALID;
        if (!thread_context_access(th))
            return BUSY;
        if (c->in.context_io.write && !valid_context(&c->in.context_io.context))
            return INVALID;
        if (!n)
            return sys_machine(c);
        if (c->in.context_io.write)
            n->context = c->in.context_io.context;
        c->out.context = n->context;
        return OK;
    case PACHA_THREAD_SIGNAL_DEFER:
        if (c->in.value.value & ~(uint64_t)(PACHA_DEFER_IPC | PACHA_DEFER_WAIT))
            return INVALID;
        return sys_machine(c);
    case PACHA_THREAD_SIGNAL_STATE:
        if ((c->in.signal_state.handler && !user_address(c->in.signal_state.handler)) ||
            (c->in.signal_state.restore && !user_address(c->in.signal_state.restore)))
            return INVALID;
        return sys_machine(c);
    case PACHA_THREAD_ENTER:
        if (!c->in.domain.handler || !user_address(c->in.domain.handler) ||
            !valid_context(&c->in.domain.context))
            return INVALID;
        return sys_machine(c);
    case PACHA_THREAD_TLS:
        if (c->in.tls.fs >= USER_END || c->in.tls.gs >= USER_END)
            return INVALID;
        return sys_machine(c);
    case PACHA_THREAD_KILL: case PACHA_THREAD_EXIT: {
        if (c->in.reason.reserved)
            return INVALID;
        if (!th)
            th = c->thread;
        c->runtime->collect = true;
        int error = thread_exit(th, c->in.reason.reason);
        return !error && th == c->thread ? SYS_EXITED : error;
    }
    case PACHA_THREAD_RESULT:
        if (th->state != DEAD)
            return AGAIN;
        c->out.reason.reason = th->result;
        return OK;
    case PACHA_THREAD_SELF:
        c->out.ids = (struct pacha_ids){c->task_id, c->thread_id};
        return OK;
    case PACHA_THREAD_SCHED_GET:
        c->out.sched_info = (struct pacha_sched_info){th->base_weight, th->weight, th->allowed.count};
        page_copy((unsigned char *)&c->out + sizeof c->out.sched_info,
                  th->allowed.words, th->allowed.count * sizeof(uint64_t));
        return OK;
    case PACHA_THREAD_SCHED_SET: return n ? configure(c, th, n) : sys_machine(c);
    default: return sys_machine(c);
    }
}
