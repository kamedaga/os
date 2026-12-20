#include "channel_internal.h"

int wait_begin(struct thread *th, uint64_t deadline, uint64_t *token)
{
    struct wait *w = &th->wait;
    if (th->state != RUNNING || th->exiting || w->state != IDLE)
        return BUSY;
    int error = generation_next(&w->token);
    if (error)
        return error;
    w->deadline = deadline;
    w->state = ARMING;
    w->edge = false;
    *token = w->token;
    return OK;
}

int wait_abort(struct thread *th, uint64_t token)
{
    struct wait *w = &th->wait;
    if (w->state != ARMING || w->token != token)
        return CLOSED;
    w->state = IDLE;
    return OK;
}

/*@ requires \valid(w);
    assigns w->state, w->result;
    ensures \result == OK <==> (\old(w->state) == ARMED && token == w->token);
    ensures \result == OK ==> w->state == DONE && w->result == result;
    ensures \result != OK ==> w->state == \old(w->state) &&
                              w->result == \old(w->result);
*/
static int claim(struct wait *w, uint64_t token, int result)
{
    if (w->state != ARMED || w->token != token)
        return CLOSED;
    w->result = result;
    w->state = DONE;
    return OK;
}

int wait_claim(struct thread *th, uint64_t token, int result)
{
    return claim(&th->wait, token, result);
}

static int complete_external(struct thread *th, uint64_t token, int result)
{
    if (!th->link.source) {
        /* FD監視と単独の期限待ちは呼出側が所属関係を保護している。 */
        int error = wait_claim(th, token, result);
        if (!error && th->notify && th->state == BLOCKED && !th->exiting)
            th->notify(th);
        return error;
    }
    struct source_guard g;
    source_lock(th->link.source, &g);
    int error = source_complete(th, token, result);
    source_unlock(&g);
    return error;
}

int wait_complete(struct thread *th, uint64_t token, int result)
{
    struct wait *w = &th->wait;
    /* 登録中にも通知は届く。最初の通知を保存し、すべての監視先に登録できるまでは取消可能にする。 */
    if (!th->link.source && w->state == ARMING && token == w->token && !w->edge) {
        w->edge = true;
        w->result = result;
        return OK;
    }
    return complete_external(th, token, result);
}

int wait_arm(struct thread *th, uint64_t token, bool level, uint64_t now)
{
    struct wait *w = &th->wait;
    if (w->state != ARMING || w->token != token)
        return CLOSED;
    w->state = ARMED;
    if (w->edge || level)
        return claim(w, token, w->edge ? w->result : OK);
    if (w->deadline != UINT64_MAX && now >= w->deadline)
        return claim(w, token, TIMEOUT);
    return OK;
}

int wait_expire(struct thread *th, uint64_t token, uint64_t now)
{
    struct wait *w = &th->wait;
    if ((!th->link.source && w->state != ARMED) || w->token != token)
        return CLOSED;
    if (w->deadline == UINT64_MAX || now < w->deadline)
        return AGAIN;
    return complete_external(th, token, TIMEOUT);
}

int wait_event(struct thread *th, uint64_t token, struct fd_key key, bool signalled)
{
    /* 世代照合から完了権の取得まで、呼出側がFD表、Threadの順で排他している。 */
    if (!fd_current(key.table, key))
        return wait_complete(th, token, CANCELLED);
    return signalled ? wait_complete(th, token, OK) : AGAIN;
}

int wait_take(struct thread *th, uint64_t token, int *result)
{
    struct wait *w = &th->wait;
    if (th->state != RUNNING || w->token != token || w->state != DONE)
        return AGAIN;
    source_finish(th);
    *result = w->result;
    w->state = IDLE;
    return OK;
}

int wait_bind(struct subscription *sub, struct fd_table *table, const uint32_t *numbers,
              struct fd_key *keys, uint32_t count)
{
    if (!count || !keys || !numbers)
        return INVALID;
    if (sub->table)
        return BUSY;
    for (uint32_t i = 0; i < count; ++i) {
        int error = fd_watch(table, numbers[i], &keys[i]);
        if (error)
            return error;
    }
    *sub = (struct subscription){ .table = table, .keys = keys, .count = count,
                                  .next = table->subscriptions };
    table->subscriptions = sub;
    return OK;
}

int wait_next(struct subscription *sub, struct thread *th, uint64_t deadline,
              uint64_t *token)
{
    if (!sub->table)
        return CLOSED;
    if (sub->waiter)
        return BUSY;
    for (uint32_t i = 0; i < sub->count; ++i)
        if (!fd_current(sub->table, sub->keys[i]))
            return CANCELLED;
    int error = wait_begin(th, deadline, token);
    if (error)
        return error;
    sub->token = *token;
    sub->waiter = th;
    return OK;
}

int wait_cancel(struct subscription *sub)
{
    if (!sub->waiter)
        return AGAIN;
    return wait_complete(sub->waiter, sub->token, CANCELLED);
}

int wait_finish(struct subscription *sub, struct thread *th, uint64_t token)
{
    if (sub->waiter != th || sub->token != token)
        return CLOSED;
    if (th->wait.token == token && (th->wait.state == ARMING || th->wait.state == ARMED))
        return BUSY;
    sub->waiter = NULL;
    return OK;
}

int wait_unbind(struct subscription *sub)
{
    if (!sub->table)
        return CLOSED;
    if (sub->waiter)
        wait_cancel(sub);
    struct subscription **link = &sub->table->subscriptions;
    while (*link && *link != sub)
        link = &(*link)->next;
    if (!*link)
        return INVALID;
    *link = sub->next;
    *sub = (struct subscription){0};
    return OK;
}
