#include "local.h"

/* FD・ページ要求の監視だけが再検査を必要とする。通常のIPC待機は端点から
 * 直接通知するため、有限の期限をCPUに登録する場合もこの一覧には入れない。 */
static struct execution *observers;

void observe(struct execution *state)
{
    struct sys_context *c = &state->call;
    if (!state->fault_access && c->regs.rax != PACHA_SYS_PAGER &&
        (c->regs.rax != PACHA_SYS_WAIT || c->regs.rdi == PACHA_WAIT_SLEEP))
        return;
    if (c->thread->wait.state != ARMED)
        return;
    if (state->previous)
        user_stop(BUSY);
    state->watch = observers;
    state->previous = &observers;
    if (observers)
        observers->previous = &state->watch;
    observers = state;
}

static void forget(struct execution *state)
{
    if (!state->previous)
        return;
    *state->previous = state->watch;
    if (state->watch)
        state->watch->previous = state->previous;
    state->watch = NULL;
    state->previous = NULL;
}

void check_observers(void)
{
    for (struct execution *p = observers, *next; p; p = next) {
        next = p->watch;
        if (p->call.thread->wait.state == ARMED) {
            if (p->fault_access) {
                if (!fault_current(&p->fault, p->address, p->fault_access)) {
                    struct thread *th = p->fault.thread;
                    uint64_t token = p->fault.token;
                    check(pager_unwait(&p->fault));
                    check(wait_complete(th, token, OK));
                }
            } else {
                p->call.now = now();
                sys_recheck(&p->call);
            }
        }
        /* 退避完了前の通知では起床処理を通らない。完了済みのページ要求を
         * 再び取り出したり、同じ記録を二重に登録したりしない。 */
        if (p->call.thread->wait.state != ARMED)
            forget(p);
    }
}

void notify_thread(struct thread *th)
{
    struct execution *state = (struct execution *)node_of(th)->execution;
    struct cpu *old = th->cpu;
    struct lock_guard queue;
    /* 完了者はThreadを保護している。登録時のCPUから期限を外してから
     * 移動先を選び、同じ記録を新しい待機で使える状態にする。 */
    if (state->alarm.waiter) {
        guard_take(&queue, &old->queue_lock, LOCK_CPU, old->id);
        check(timer_disarm(&old->deadlines, &state->alarm));
        guard_drop(&queue);
    }
    forget(state);
    if (th->exiting) {
        /* 要求は別Threadも共有する。終了する側の登録だけを回収前に外す。 */
        if (state->fault.request)
            check(pager_unwait(&state->fault));
        if (th->state == RUNNING)
            kick(old);
        return;
    }
    if (thread_paused(th))
        return;
    struct cpu *dest = sched_target(boot_runtime()->scheduler, th);
    if (!dest)
        user_stop(INVALID);
    guard_take(&queue, &dest->queue_lock, LOCK_CPU, dest->id);
    check(sched_wake(dest, th));
    if (here()->cpu != dest)
        here()->events |= REMOTE_WAKE;
    if (old != dest)
        here()->events |= MIGRATED;
    guard_drop(&queue);
}

/* 単独のsleepには端点もFD購読もない。実行キューの排他を取り直した時点で
 * 同じ登録が先頭に残っている場合だけ外し、起床先の選択前に元の列を離す。 */
static bool expire_sleep(struct cpu *cpu, struct thread *th, uint64_t token, uint64_t time)
{
    struct lock_guard thread, queue;
    guard_take(&thread, &th->run_lock, LOCK_THREAD, (uintptr_t)th);
    guard_take(&queue, &cpu->queue_lock, LOCK_CPU, cpu->id);
    struct alarm *first = cpu->deadlines.head;
    bool changed = !first || first->waiter != th || first->token != token;
    const struct sys_context *call = node_of(th)->execution;
    bool sleep = !changed && th->state == BLOCKED && th->wait.state == ARMED &&
                 th->wait.token == token && call->regs.rax == PACHA_SYS_WAIT &&
                 call->regs.rdi == PACHA_WAIT_SLEEP;
    if (sleep)
        *timer_pop(&cpu->deadlines, time) = (struct alarm){0};
    guard_drop(&queue);
    if (sleep)
        check(wait_expire(th, token, time));
    guard_drop(&thread);
    return changed || sleep;
}

/* 期限が来た時だけ待機を調べる。FDの取消や端点の完了と競合するものだけを
 * 編集区間で確定し、同じThreadの後続の待機へ期限を持ち越さない。 */
void expire_deadlines(void)
{
    struct cpu *cpu = here()->cpu;
    struct lock_guard queue;
    enter();
    struct timer_queue *q = &cpu->deadlines;
    bool due;
    uint64_t time;
    for (;;) {
        guard_take(&queue, &cpu->queue_lock, LOCK_CPU, cpu->id);
        time = now();
        due = q->timers && q->timers->setting.first <= time;
        if (due || !q->head || q->head->deadline > time) {
            guard_drop(&queue);
            break;
        }
        struct alarm first = *q->head;
        guard_drop(&queue);
        if (!expire_sleep(cpu, first.waiter, first.token, time)) {
            due = true;
            break;
        }
    }
    leave();
    flush_kicks();
    if (!due)
        return;
    edit_begin(&graph);
    time = now();
    while (io_expire(q, time))
        here()->events |= TIMER_FIRED;
    struct alarm *a;
    while ((a = timer_pop(q, time))) {
        struct alarm old = *a;
        *a = (struct alarm){0};
        wait_expire(old.waiter, old.token, time);
    }
    check_observers();
    edit_end(&graph);
    flush_kicks();
}
