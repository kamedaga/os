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
        result = e->closed || ((events & PACHA_READABLE) && (e->pending || e->head));
        source_unlock(&guard);
        if (!result && (events & PACHA_WRITABLE)) {
            source_lock(&e->peer->source, &guard);
            result = e->peer->closed || e->peer->free;
            source_unlock(&guard);
        }
    } else if (o->type >= OBJ_PIPE_READ && o->type <= OBJ_TIMER) {
        struct io_stream *s = ((struct io_port *)o)->stream;
        source_lock(&s->source, &guard);
        if (events & PACHA_READABLE)
            result = s->used || s->counter || s->write_closed;
        if (events & PACHA_WRITABLE)
            result |= s->read_closed || (s->capacity ? s->used < s->capacity :
                                                       s->counter < UINT64_MAX - 1);
        source_unlock(&guard);
    }
    return result;
}

static int scan(struct subscription *sub, struct pacha_watch *watches)
{
    int count = 0;
    for (uint32_t i = 0; i < sub->count; ++i) {
        struct fd_key k = sub->keys[i];
        if (!fd_current(sub->table, k))
            return CANCELLED;
        struct object *o = sub->table->slots[k.number].cap.object;
        count += ready(o, watches[i].conditions);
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
    int result = scan(&c->once, c->watches);
    return result ? wait_complete(c->thread, c->token, result) : AGAIN;
}

static int bind_list(struct sys_context *c, struct pacha_list list, struct subscription *sub,
                     struct fd_key *keys, struct pacha_watch *watches)
{
    int error = sys_list(c, list, watches, sizeof *watches);
    if (error)
        return error;
    uint32_t numbers[PACHA_BATCH];
    for (unsigned i = 0; i < list.count; ++i) {
        const struct capability *cap = sys_cap(c, watches[i].fd);
        if (!cap)
            return BAD_FD;
        if (watch_validate(cap->object->type, watches[i].conditions))
            return INVALID;
        numbers[i] = watches[i].fd;
    }
    return wait_bind(sub, sys_files(c), numbers, keys, list.count);
}

int watch_validate(uint16_t type, uint32_t conditions)
{
    uint32_t mask;
    switch (type) {
    case OBJ_JOB: case OBJ_TASK: case OBJ_THREAD: mask = PACHA_EXITED; break;
    case OBJ_PIPE_READ: case OBJ_TIMER: mask = PACHA_READABLE; break;
    case OBJ_PIPE_WRITE: mask = PACHA_WRITABLE; break;
    case OBJ_EVENT: case OBJ_ENDPOINT: mask = PACHA_READABLE | PACHA_WRITABLE; break;
    default: return INVALID;
    }
    if (!conditions || (conditions & ~mask))
        return INVALID;
    return OK;
}

int64_t sys_watch(struct sys_context *c)
{
    if (c->regs.rdi == PACHA_WAIT_SLEEP) {
        uint64_t deadline = c->in.value.value;
        return deadline != UINT64_MAX && deadline <= c->now ? OK : sys_delay(c, deadline);
    }
    if (c->regs.rdi != PACHA_WAIT_ONCE)
        return subscription_call(c);

    struct subscription *sub = &c->once;
    struct pacha_watch *watches = c->watches;
    int error = bind_list(c, c->in.once.watches, sub, c->keys, watches);
    if (error)
        return error;
    uint64_t deadline = c->in.once.deadline;
    int result = scan(sub, watches);
    if (!result && deadline && (deadline == UINT64_MAX || deadline > c->now)) {
        uint64_t token;
        result = wait_next(sub, c->thread, deadline, &token);
        if (!result) {
            /* 登録途中に成立した条件も拾う。以後は通知後段からsys_resumeで再検査する。 */
            result = scan(sub, watches);
            if (result)
                wait_complete(c->thread, token, result);
            wait_arm(c->thread, token, false, c->now);
            /* 登録と取消は編集区間内。監視した端点対とストリームだけが
             * 以後の通信時に編集側へ戻り、待機条件を再検査する。 */
            if (c->thread->wait.state == ARMED) {
                for (uint32_t i = 0; i < sub->count; ++i) {
                    struct object *o = sub->table->slots[sub->keys[i].number].cap.object;
                    uint64_t *count;
                    if (o->type == OBJ_ENDPOINT)
                        count = &((struct endpoint *)o)->observers;
                    else if (o->type >= OBJ_PIPE_READ && o->type <= OBJ_TIMER)
                        count = &((struct io_port *)o)->stream->observers;
                    else
                        continue;
                    ++*count;
                    c->observed[c->observed_count++] = count;
                }
            }
            return sys_pending(c);
        }
    }
    wait_unbind(sub);
    return result ? result : deadline ? TIMEOUT : AGAIN;
}
