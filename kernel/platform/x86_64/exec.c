#include "local.h"

static bool siblings_running(struct task *t, struct thread *caller)
{
    bool waiting = false;
    for (struct thread *p = t->threads; p; p = p->next_member) {
        if (p == caller || (p->state != RUNNING && p->state != SAVING))
            continue;
        kick(p->cpu);
        waiting = true;
    }
    return waiting;
}

static void resume_siblings(struct sys_context *c)
{
    for (struct thread *p = c->thread->task->threads; p; p = p->next_member)
        if (p->state == BLOCKED && !thread_waiting(p) && !thread_paused(p))
            check(sched_wake(sched_target(c->runtime->scheduler, p), p));
}

int64_t replace_image(struct sys_context *c)
{
    struct task *t = c->thread->task;
    int fd = c->in.replace.image;
    struct object *held;
    int error = fd_acquire(&t->files, fd, OBJ_TASK, R_MAP | R_CONTROL, &held);
    if (error)
        return error;
    struct task *image = (struct task *)held;
    error = task_replace_begin(t, image, fd, c->thread);
    if (error)
        goto done;

    /* 退避を待つ間は編集権を返す。準備元FDのcloseと呼出者のkillが
     * 並行し得るので、保持参照とは別に確定時にFD世代と所有者を検査する。 */
    while (!c->thread->exiting && siblings_running(t, c->thread)) {
        edit_end(&graph);
        flush_kicks();
        pause_cpu();
        edit_begin(&graph);
    }
    if (c->thread->exiting) {
        /* thread_exitが交換を取り消した後に、停止済みの兄弟へ実行権を戻す。 */
        resume_siblings(c);
        error = CANCELLED;
        goto done;
    }
    if (t->space->draining || !image->space || image->space->draining)
        error = BUSY;
    else
        error = task_replace_finish(t, image, c->thread, true, c->runtime->retire);
    if (error) {
        check(task_replace_finish(t, image, c->thread, false, NULL));
        resume_siblings(c);
    } else {
        /* 入口の保持参照が準備元を保護しているうちに、空間の交換と
         * 同じ編集区間で管理領域の回収責任も移す。 */
        struct sys_node *owner = (void *)((char *)t - offsetof(struct sys_node, task));
        struct sys_node *old = (void *)((char *)image - offsetof(struct sys_node, task));
        owner->storage = t->space;
        old->storage = image->space;
        struct execution *state = (struct execution *)c;
        state->domain = (struct domain){0};
        state->signals = (struct signal_context){0};
        page_zero(state->xstate, sizeof state->xstate);
        state->initialized = false;
        current()->context = c->in.replace.context;
        c->runtime->collect = true;
    }
done:
    sys_put(c->runtime, held);
    /* 新しい文脈のRAXを旧syscallの戻り値で上書きしない。 */
    return error ? error : SYS_RESTORED;
}
