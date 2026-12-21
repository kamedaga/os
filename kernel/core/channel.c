#include "channel_internal.h"
#include "parallel.h"

void source_lock(struct wait_source *source, struct source_guard *g)
{
    g->publisher = source->publisher;
    g->context = lock_current();
    if (g->context->interrupt ||
        lock_enter(g->context, &g->guard, &source->lock, LOCK_RESOURCE, (uintptr_t)source))
        __builtin_trap();
}

void source_unlock(struct source_guard *g)
{
    /* 取消によるIPCキューからの撤去も含め、状態が確定してから通知する。 */
    if (g->publisher)
        watch_publish(g->publisher);
    if (lock_leave(g->context, &g->guard))
        __builtin_trap();
}

static void unlink_waiter(struct thread *th)
{
    struct wait_link *l = &th->link;
    if (!l->queue)
        return;
    if (l->prev)
        l->prev->link.next = l->next;
    else
        l->queue->first = l->next;
    if (l->next)
        l->next->link.prev = l->prev;
    else
        l->queue->last = l->prev;
    l->queue = NULL;
    l->prev = l->next = NULL;
}

void source_move(struct thread *th, struct wait_queue *q)
{
    unlink_waiter(th);
    th->link.queue = q;
    th->link.prev = q->last;
    if (q->last)
        q->last->link.next = th;
    else
        q->first = th;
    q->last = th;
}

int source_begin(struct wait_source *source, struct wait_queue *q, struct thread *th,
                 uint64_t mask, uint64_t deadline, uint64_t now)
{
    if (deadline != UINT64_MAX && deadline <= now)
        return TIMEOUT;
    if (source->attached == UINT32_MAX)
        return LIMIT;
    uint64_t token;
    int error = wait_begin(th, deadline, &token);
    if (error)
        return error;
    ++source->attached;
    th->link.source = source;
    th->link.mask = mask;
    if (q)
        source_move(th, q);
    return wait_arm(th, token, false, now);
}

int source_complete(struct thread *th, uint64_t token, int result)
{
    /* 端点の排他に加え、PARKを確定するCPUと同じ順序で実行状態を検査する。 */
    struct lock_guard run;
    guard_take(&run, &th->run_lock, LOCK_THREAD, (uintptr_t)th);
    int error = wait_claim(th, token, result);
    if (error) {
        guard_drop(&run);
        return error;
    }
    unlink_waiter(th);
    if (th->call.endpoint)
        ipc_cancel_locked(th);
    if (th->waiting_on)
        futex_depart(th);
    /* 退避が終わるまでは元CPUの実行権を優先する。 */
    if (th->state == BLOCKED && !th->exiting) {
        if (th->notify)
            th->notify(th);
        else
            source_move(th, &th->link.source->ready);
    }
    guard_drop(&run);
    return OK;
}

void source_notify(struct wait_queue *q, uint64_t mask, int result, bool all)
{
    for (struct thread *th = q->first, *next; th; th = next) {
        next = th->link.next;
        if (!(th->link.mask & mask))
            continue;
        if (source_complete(th, th->wait.token, result) == OK && !all)
            break;
    }
}

struct thread *source_ready(struct wait_source *source)
{
    struct source_guard g;
    source_lock(source, &g);
    struct thread *th = source->ready.first;
    if (th)
        unlink_waiter(th);
    source_unlock(&g);
    return th;
}

void source_finish(struct thread *th)
{
    struct wait_source *source = th->link.source;
    if (!source)
        return;
    struct source_guard g;
    source_lock(source, &g);
    if (th->wait.state == ARMED)
        source_complete(th, th->wait.token, CANCELLED);
    unlink_waiter(th);
    --source->attached;
    th->link = (struct wait_link){0};
    source_unlock(&g);
}
