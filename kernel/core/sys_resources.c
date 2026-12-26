#include "entry_internal.h"
#include "parallel.h"

int sys_init(struct sys_runtime *rt, struct vm_pool *vm, struct scheduler *s)
{
    if (!vm || !vm->ram || !s || !s->cpus || !s->count)
        return INVALID;
    *rt = (struct sys_runtime){ .vm = vm, .scheduler = s };
    int error = slab_init(&rt->nodes, vm->ram, sizeof(struct sys_node));
    return error ? error : watch_pool_init(rt);
}

struct sys_node *sys_new(struct sys_runtime *rt, uint16_t type)
{
    void *p;
    if (rt->next_id == UINT64_MAX || slab_take(&rt->nodes, &p))
        return NULL;
    struct sys_node *n = p;
    n->type = type;
    n->id = ++rt->next_id;
    n->next = rt->live;
    n->previous = &rt->live;
    if (n->next)
        n->next->previous = &n->next;
    rt->live = n;
    return n;
}

void sys_free(struct sys_runtime *rt, struct sys_node *n)
{
    if (n->queued || *n->previous != n)
        __builtin_trap();
    *n->previous = n->next;
    if (n->next)
        n->next->previous = n->previous;
    if (n->type == OBJ_TASK && n->storage)
        kernel_free(rt->vm->ram, n->storage);
    if (n->type == OBJ_THREAD && n->execution)
        kernel_free(rt->vm->ram, n->execution);
    if (slab_return(&rt->nodes, n))
        __builtin_trap();
}

static void retired(struct sys_runtime *rt, struct object *o)
{
    rt->collect = true;
    if (o && !(o->flags & SYS_MANAGED) && o->type != OBJ_REPLY && rt->retire)
        rt->retire(o);
}

void sys_drop(struct sys_runtime *rt, struct capability *cap)
{
    /* Memory、端点、購読は最後の参照でのみ回収対象になる。端点の番号に
     * 結び付いた監視は FD 表から外す時に無効化済みで、監視の課金元は
     * 購読本体も保持する。入口が保持中なら release の sys_put が拾う。
     * Task の終了や返信の放棄は最終参照でなくても他の資源に作用する。 */
    bool last_only = cap->object &&
                     (cap->object->type == OBJ_MEMORY || cap->object->type == OBJ_ENDPOINT ||
                      cap->object->type == OBJ_SUBSCRIPTION);
    struct object *last = cap_drop(cap);
    if (last || !last_only)
        retired(rt, last);
}

static void refund_subscription(struct sys_subscription *s)
{
    if (s->handles || s->members || s->source.attached)
        __builtin_trap();
    memory_refund(&s->body);
}

void sys_put(struct sys_runtime *rt, struct object *o)
{
    /* 返信枠は端点に埋め込まれ、開いている間はその場で再利用される。
     * 最後の put の後に枠を読まず、閉鎖済みの端点だけ回収を再試行する。 */
    if (o->type == OBJ_REPLY && !((struct reply_slot *)o)->endpoint->closed) {
        object_put(o);
        return;
    }
    if (!object_put(o))
        return;
    /* 最終 FD の閉鎖で監視は撤去済み。待機中の NEXT も参照を保持するため、
     * 編集区間で最後の参照を返した時点でこの購読だけを回収できる。
     * Factory の利用権は参照を伴う。利用権が尽きた場合は課金の返却で
     * 親まで回収され得るので、live 走査中と同様に通常の回収に任せる。 */
    if (o->type == OBJ_SUBSCRIPTION && (o->flags & SYS_MANAGED) &&
        !rt->collecting && o->owner->users) {
        struct sys_node *n =
            (struct sys_node *)((unsigned char *)o - offsetof(struct sys_node, subscription));
        refund_subscription(&n->subscription);
        sys_free(rt, n);
        return;
    }
    retired(rt, o);
}

void sys_defer(struct sys_context *c, struct object *o)
{
    /* 並行区間が保持するのはノードの寿命。返信枠自体は最後のput直後から
     * 再利用できるので、閉鎖済みなら先に端点のノードへ辿っておく。 */
    struct sys_node *node = NULL;
    if (o->type == OBJ_REPLY) {
        struct endpoint *e = ((struct reply_slot *)o)->endpoint;
        if (!e->closed) {
            object_put(o);
            return;
        }
        node = e->node;
    } else if ((o->flags & SYS_MANAGED) && o->type == OBJ_ENDPOINT) {
        node = ((struct endpoint *)o)->node;
    } else if ((o->flags & SYS_MANAGED) && o->type >= OBJ_PIPE_READ && o->type <= OBJ_TIMER) {
        node = ((struct io_port *)o)->stream->node;
    }
    /* 委譲先の最終課金を返すと親Factoryも回収可能になる。 */
    bool nested = o->owner && o->owner->object.owner;
    if (!object_put(o))
        return;
    struct sys_runtime *rt = c->runtime;
    struct lock_guard guard;
    guard_take(&guard, &rt->retirement, LOCK_RESOURCE, (uintptr_t)rt);
    if (!node || nested) {
        rt->collect = true;
    } else if (!node->queued) {
        node->queued = true;
        node->candidate = rt->candidates;
        rt->candidates = node;
    }
    guard_drop(&guard);
    c->reap = true;
}

static bool collect_endpoint(struct sys_runtime *rt, struct endpoint *e)
{
    if (!object_dead(&e->object) && !object_dead(&e->peer->object))
        return false;
    ipc_shutdown(e);
    device_disconnect(rt->devices, e);
    struct capability cap;
    while (ipc_drain(e, &cap) || ipc_drain(e->peer, &cap))
        sys_drop(rt, &cap);
    return ipc_reap(rt->vm->ram, e) == OK;
}

static bool collect_task(struct sys_runtime *rt, struct sys_node *n)
{
    struct task *t = &n->task;
    if (t->state != EXITED)
        return false;
    struct factory *last = NULL;
    if (!n->retired) {
        job_leave(t);
        uint32_t cursor = 0;
        struct capability cap;
        while (task_drain(t, &cursor, &cap) == OK)
            sys_drop(rt, &cap);
        if (t->files.count && fd_destroy(&t->files, &last))
            return false;
        n->retired = true;
        object_put(&t->object);
    }
    return task_reap(t, &last) == OK;
}

static bool collect_one(struct sys_runtime *rt, struct sys_node *n)
{
    struct factory *last = NULL;
    switch (n->type) {
    case OBJ_JOB: return job_reap(&n->job);
    case OBJ_FACTORY:
        return !n->factory.object.owner || factory_reap(&n->factory, &last) == OK;
    case OBJ_MEMORY:
        return n->memory.body.state == EMPTY || memory_reap(&n->memory) == OK;
    case OBJ_DEVICE:
        return device_reap(rt->devices, &n->device);
    case OBJ_PAGER:
        return pager_reap(&n->pager) == OK;
    case OBJ_TASK:
        return collect_task(rt, n);
    case OBJ_THREAD:
        if (n->thread.state != DEAD)
            return false;
        if (!n->retired) {
            n->retired = true;
            object_put(&n->thread.object);
        }
        return thread_reap(&n->thread, &last) == OK;
    case OBJ_SUBSCRIPTION:
        if (!object_dead(&n->subscription.object))
            return false;
        refund_subscription(&n->subscription);
        return true;
    case OBJ_ENDPOINT:
        return collect_endpoint(rt, n->endpoint);
    case OBJ_PIPE_READ: case OBJ_EVENT: case OBJ_TIMER: {
        struct io_stream *s = n->stream;
        if (!s->read_closed && object_dead(&s->read.object))
            io_close(&s->read);
        if (s->capacity && !s->write_closed && object_dead(&s->write.object))
            io_close(&s->write);
        return io_reap(rt->vm->ram, s) == OK;
    }
    default:
        return futex_unbind(&n->futex) == OK;
    }
}

static struct sys_node *pop_candidate(struct sys_runtime *rt)
{
    struct sys_node *n = rt->candidates;
    if (n) {
        rt->candidates = n->candidate;
        n->candidate = NULL;
        n->queued = false;
    }
    return n;
}

void sys_collect_deferred(struct sys_runtime *rt)
{
    /* 編集側でだけ取り出す。反対側が開いている対は、次の最終putで再登録する。
     * キューに残る転送権の破棄などで別の資源も変わったときは連鎖を回収する。 */
    struct sys_node *n;
    while (!rt->collect && (n = pop_candidate(rt))) {
        if (collect_one(rt, n))
            sys_free(rt, n);
    }
    if (rt->collect)
        sys_collect(rt);
}

void sys_collect(struct sys_runtime *rt)
{
    if (rt->collecting)
        return;
    rt->collecting = true;
    while (pop_candidate(rt)) {}
    /* 他Threadによる終了でも、待機時に固定した出力と参照をTask回収前に外す。
     * sys_abort内のreleaseから再帰して走査中のノードを解放させない。 */
    for (struct sys_node *n = rt->live; n; n = n->next)
        if (n->type == OBJ_THREAD && n->thread.state == DEAD && n->execution)
            sys_abort(n->execution);
    /* 終了結果のためにTask本体が残る場合でも、空間を外すとMMIOの最後の参照が
     * 消え得る。ノードの返却と、走査中に発生した回収要求の両方を確認する。 */
    bool changed;
    do {
        rt->collect = false;
        changed = false;
        for (struct sys_node *n = rt->live, *next; n; n = next) {
            next = n->next;
            if (collect_one(rt, n)) {
                sys_free(rt, n);
                changed = true;
            }
        }
    } while (changed || rt->collect);
    rt->collecting = rt->collect = false;
}

int sys_storage(struct buddy *ram, uint32_t count, struct frame **frame)
{
    unsigned order = 0;
    while (((uint64_t)PAGE_SIZE << order) < count * sizeof(struct fd_entry))
        ++order;
    return buddy_take(ram, order, false, frame);
}

int sys_grow(struct sys_context *c, struct fd_table *t, uint32_t count)
{
    if (count <= t->count)
        return OK;
    if (count > INT32_MAX)
        return LIMIT;
    /* fd_grow自身が差分を課金する。ここで同じ領域を二重に課金しない。 */
    struct frame *fresh;
    struct buddy *ram = sys_ram(c);
    int error = sys_storage(ram, count, &fresh);
    if (error)
        return error;
    struct frame *old = t->backing;
    error = fd_grow(t, t->self->owner, (struct fd_entry *)frame_data(ram, fresh), count);
    if (error)
        buddy_return(ram, fresh, fresh->order);
    else {
        t->backing = fresh;
        if (old)
            buddy_return(ram, old, old->order);
    }
    return error;
}

static struct pacha_budget budget(struct budget b)
{
    return (struct pacha_budget){b.bytes, b.pages};
}

static int64_t factory_op(struct sys_context *c)
{
    struct factory *f = (struct factory *)c->target;
    if (c->regs.rdi == PACHA_FACTORY_QUERY) {
        c->out.budget_info = (struct pacha_budget_info){
            budget(f->limit), budget(f->used), budget(f->pending), budget(f->delegated) };
        return OK;
    }
    if (c->regs.rdi == PACHA_FACTORY_REVOKE) {
        factory_revoke(f);
        return OK;
    }
    struct pacha_derive a = c->in.derive;
    if (a.rights & ~fd_allowed(OBJ_FACTORY))
        return DENIED;
    uint32_t fd;
    int error = fd_find(sys_files(c), 0, &fd);
    if (error)
        return error;
    struct sys_node *n = sys_new(c->runtime, OBJ_FACTORY);
    if (!n)
        return NO_MEMORY;
    error = factory_derive(f, (struct budget){a.limit.bytes, a.limit.pages}, &n->factory);
    if (error) {
        sys_free(c->runtime, n);
        return error;
    }
    if (!(a.rights & (R_USE | R_DELEGATE)))
        factory_unuse(&n->factory);
    n->factory.object.flags = SYS_MANAGED;
    struct capability cap = { &n->factory.object, a.rights };
    if (fd_install(sys_files(c), fd, &cap, 0))
        __builtin_trap();
    return fd;
}

int64_t sys_resources(struct sys_context *c)
{
    if (c->regs.rax == PACHA_SYS_FACTORY)
        return factory_op(c);
    struct fd_table *t = sys_files(c);
    uint32_t number = c->regs.rsi, dest;
    struct pacha_dup a = c->in.dup;
    struct capability old = {0};
    int error;
    switch (c->regs.rdi) {
    case PACHA_FD_TABLE:
        if (c->in.value.value > INT32_MAX)
            return LIMIT;
        error = sys_grow(c, t, c->in.value.value);
        if (error)
            return error;
        c->out.table_info.capacity = t->count;
        for (uint32_t i = 0; fd_find(t, i, &dest) == OK; i = dest + 1)
            ++c->out.table_info.free;
        return OK;
    case PACHA_FD_INSPECT:
        c->out.fd_info = (struct pacha_fd_info){c->target->type,
                            t->slots[number].flags, t->slots[number].cap.rights};
        return OK;
    case PACHA_FD_DUP:
        if (a.number > INT32_MAX)
            return INVALID;
        error = fd_dup(t, number, a.number, a.rights, a.flags, &dest);
        return error ? (int64_t)error : dest;
    case PACHA_FD_FLAGS:
        return fd_flags(t, number, c->in.flag_change.mask, c->in.flag_change.value);
    case PACHA_FD_REPLACE:
        error = fd_replace(t, number, a.number, a.rights, a.flags, &old);
        break;
    case PACHA_FD_CLOSE:
        error = fd_close(t, number, &old);
        break;
    default: return INVALID;
    }
    if (!error && old.object) {
        /* 並行経路のCLOSEは入口で同じ対象を保持中。最後の解放はreleaseに集約する。 */
        if (!c->local)
            sys_drop(c->runtime, &old);
        else if (cap_drop(&old))
            __builtin_trap();
    }
    return error;
}
