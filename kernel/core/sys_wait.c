#include "entry_internal.h"
#include "channel_internal.h"

int64_t sys_delay(struct sys_context *c, uint64_t deadline)
{
    if (!deadline)
        return AGAIN;
    if (deadline != UINT64_MAX && deadline <= c->now)
        return TIMEOUT;
    uint64_t token;
    int error = wait_begin(c->thread, deadline, &token);
    if (!error)
        error = wait_arm(c->thread, token, false, c->now);
    return error ? error : sys_pending(c);
}

static bool ready(struct object *o, uint32_t events)
{
    if (o->type == OBJ_JOB)
        return (events & PACHA_EXITED) && ((struct job *)o)->info.state == PACHA_JOB_TERMINATED;
    if (o->type == OBJ_TASK)
        return (events & PACHA_EXITED) && ((struct task *)o)->state == EXITED;
    if (o->type == OBJ_THREAD)
        return (events & PACHA_EXITED) && ((struct thread *)o)->state == DEAD;
    struct source_guard guard;
    bool result = false;
    if (o->type == OBJ_ENDPOINT) {
        struct endpoint *e = (struct endpoint *)o;
        source_lock(&e->source, &guard);
        result = (ipc_conditions(e) & events & (PACHA_READABLE | PACHA_PEER_CLOSED)) != 0;
        source_unlock(&guard);
        if (!result && (events & PACHA_WRITABLE)) {
            source_lock(&e->peer->source, &guard);
            result = (ipc_conditions(e->peer) & PACHA_WRITABLE) != 0;
            source_unlock(&guard);
        }
    } else if (o->type >= OBJ_PIPE_READ && o->type <= OBJ_TIMER) {
        struct io_port *port = (struct io_port *)o;
        source_lock(&port->stream->source, &guard);
        result = (io_conditions(port) & events) != 0;
        source_unlock(&guard);
    }
    return result;
}

static int scan(struct sys_context *c)
{
    int count = 0;
    for (uint32_t i = 0; i < c->in.once.watches.count; ++i) {
        struct fd_key k = c->keys[i];
        if (!fd_current(sys_files(c), k))
            return CANCELLED;
        struct object *o = sys_files(c)->slots[k.number].cap.object;
        count += ready(o, c->watches[i].conditions);
    }
    return count;
}

int64_t sys_recheck(struct sys_context *c)
{
    if (c->regs.rax == PACHA_SYS_PAGER) {
        int result = sys_page_request(c);
        return result == AGAIN ? AGAIN : wait_complete(c->thread, c->token, result);
    }
    if (c->regs.rdi != PACHA_WAIT_ONCE)
        return AGAIN;
    int result = scan(c);
    return result ? wait_complete(c->thread, c->token, result) : AGAIN;
}

static int64_t prepare_watches(struct sys_context *c)
{
    struct pacha_list list = c->in.once.watches;
    if (!list.count)
        return INVALID;
    /* 入れ子の配列もTaskの排他だけで固定できることをコピー前に確認する。 */
    if (c->local) {
        if (list.count != 1 || !space_local(sys_space(c), list.address, sizeof *c->watches, false))
            return SYS_RELOCK;
    }
    int error = sys_list(c, list, c->watches, sizeof *c->watches);
    if (error)
        return error;
    for (unsigned i = 0; i < list.count; ++i) {
        struct pacha_watch w = c->watches[i];
        const struct capability *cap = sys_cap(c, w.fd);
        if (!cap)
            return BAD_FD;
        if (watch_validate(cap->object->type, w.conditions))
            return INVALID;
    }
    for (unsigned i = 0; i < list.count; ++i) {
        error = fd_watch(sys_files(c), c->watches[i].fd, &c->keys[i]);
        if (error)
            return error;
    }
    return OK;
}

int watch_validate(uint16_t type, uint32_t conditions)
{
    uint32_t mask;
    switch (type) {
    case OBJ_JOB: case OBJ_TASK: case OBJ_THREAD: mask = PACHA_EXITED; break;
    case OBJ_PIPE_READ: mask = PACHA_READABLE | PACHA_PEER_CLOSED; break;
    case OBJ_PIPE_WRITE: mask = PACHA_WRITABLE | PACHA_PEER_CLOSED; break;
    case OBJ_ENDPOINT: mask = PACHA_READABLE | PACHA_WRITABLE | PACHA_PEER_CLOSED; break;
    case OBJ_TIMER: mask = PACHA_READABLE; break;
    case OBJ_EVENT: mask = PACHA_READABLE | PACHA_WRITABLE; break;
    default: return INVALID;
    }
    if (!conditions || (conditions & ~mask))
        return INVALID;
    return OK;
}

/* 単一端点の読取りと切断は一つのロックで確定でき、成立件数も必ず1。
 * 書込み条件は相手側のキューに属するので通常の複数条件待ちに任せる。 */
static int64_t poll_endpoint(struct sys_context *c)
{
    struct fd_table *t = sys_files(c);
    struct pacha_watch w = c->watches[0];
    struct object *o = t->slots[w.fd].cap.object;
    if (o->type != OBJ_ENDPOINT || (w.conditions & PACHA_WRITABLE))
        return SYS_RELOCK;
    struct endpoint *e = (struct endpoint *)o;
    struct source_guard guard;
    source_lock(&e->source, &guard);
    uint64_t deadline = c->in.once.deadline;
    int64_t result;
    if (ipc_conditions(e) & w.conditions)
        result = 1;
    else if (!deadline)
        result = AGAIN;
    else if (deadline != UINT64_MAX && deadline <= c->now)
        result = TIMEOUT;
    else if (t->watch_count == UINT32_MAX)
        result = LIMIT;
    else {
        result = source_begin(&e->source, &e->pollers, c->thread, w.conditions, deadline, c->now);
        if (!result) {
            /* 表の排他を解く前にcloseを編集側へ戻す。端点の寿命は
             * source_finishまでsource.attachedが保証する。 */
            c->thread->wait.watched_fd = w.fd;
            ++t->watch_count;
            c->poll_table = t;
            result = sys_pending(c);
        }
    }
    source_unlock(&guard);
    return result;
}

int64_t sys_watch(struct sys_context *c)
{
    if (c->regs.rdi == PACHA_WAIT_SLEEP) {
        uint64_t deadline = c->in.value.value;
        return deadline != UINT64_MAX && deadline <= c->now ? OK : sys_delay(c, deadline);
    }
    if (c->regs.rdi != PACHA_WAIT_ONCE)
        return subscription_call(c);

    int64_t error = prepare_watches(c);
    if (error)
        return error;
    if (c->local)
        return poll_endpoint(c);
    int result = scan(c);
    if (result)
        return result;
    uint64_t deadline = c->in.once.deadline;
    if (!deadline)
        return AGAIN;
    if (deadline != UINT64_MAX && deadline <= c->now)
        return TIMEOUT;
    if (c->in.once.watches.count > UINT32_MAX - sys_files(c)->watch_count)
        return LIMIT;

    uint64_t token;
    error = wait_begin(c->thread, deadline, &token);
    if (error)
        return error;
    /* 編集区間では最初の検査から登録完了までFDの置換も通信も進まない。 */
    watch_once_attach(c);
    wait_arm(c->thread, token, false, c->now);
    return sys_pending(c);
}
