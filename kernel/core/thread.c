#include "internal.h"
#include "channel_internal.h"

int thread_create(struct thread *th, struct task *t, struct factory *f,
                  struct affinity allowed)
{
    if (t->state != LIVE)
        return CLOSED;
    if (t->replacing)
        return BUSY;
    if (t->count == UINT32_MAX)
        return LIMIT;
    if (!allowed.words || !allowed.count)
        return INVALID;
    uint32_t i = 0;
    while (i < allowed.count && !allowed.words[i])
        ++i;
    if (i == allowed.count)
        return INVALID;

    *th = (struct thread){ .task = t, .allowed = allowed, .weight = 1024, .base_weight = 1024 };
    int error = charge_reserve(f, (struct budget){ .bytes = sizeof *th }, &th->body);
    if (error)
        return error;
    error = charge_commit(&th->body);
    if (error) {
        struct factory *last;
        charge_release(&th->body, false, &last);
        return error;
    }
    object_init(&th->object, OBJ_THREAD, f);
    th->next_member = t->threads;
    t->threads = th;
    ++t->count;
    return OK;
}

bool thread_paused(const struct thread *th)
{
    return th->stopped || th->task->stopped ||
           (th->task->replacing && th->task->replacement_owner != th);
}

bool thread_waiting(const struct thread *th)
{
    /* 登録からPARKまでの間に割り込まれた場合、登録処理自体を再開する必要がある。
     * 休眠が確定して初めて、完了側が起床を担う。 */
    return th->parked && th->wait.state == ARMED;
}

int thread_add_start(struct thread *th)
{
    if (th->state == DEAD)
        return CLOSED;
    if (th->starts == UINT32_MAX)
        return LIMIT;
    ++th->starts;
    return OK;
}

void thread_drop_start(struct thread *th)
{
    if (th->starts && --th->starts == 0 && th->state == NEW)
        thread_exit(th, CANCELLED);
}

int thread_start(struct cpu *cpu, struct thread *th)
{
    if (th->state != NEW || thread_paused(th))
        return BUSY;
    if (!th->starts)
        return DENIED;
    if (!cpu || !cpu_allowed(th, cpu))
        return INVALID;
    if (cpu->queued == UINT32_MAX)
        return LIMIT;
    th->vruntime = cpu->baseline;
    queue_insert(cpu, th);
    return OK;
}

int thread_stop(struct thread *th, bool stop)
{
    if (th->state == DEAD || th->exiting)
        return CLOSED;
    th->stopped = stop;
    if (stop && th->state == READY)
        queue_remove(th);
    return OK;
}

void thread_finish(struct thread *th)
{
    /* 実行中と退避中のThreadは、CPUの実行権を返してからここに入る。 */
    if (th->state == READY)
        queue_remove(th);
    th->state = DEAD;
    watch_exit(&th->watches);
    th->cpu = NULL;
    th->wait.state = IDLE;
    task_detach(th);
}

int thread_exit(struct thread *th, int result)
{
    if (th->state == DEAD || th->exiting)
        return CLOSED;
    if (th->task->replacement_owner == th)
        task_replace_finish(th->task, th->task->image, th, false, NULL);
    th->exiting = true;
    if (th->notify)
        th->notify(th);
    source_finish(th);
    futex_owner_exit(th);
    th->result = result;
    if (th->state != RUNNING && th->state != SAVING)
        thread_finish(th);
    return OK;
}

bool thread_context_access(const struct thread *th)
{
    return th->state == NEW || (th->state == BLOCKED && thread_paused(th));
}

int thread_reap(struct thread *th, struct factory **last)
{
    if (th->state != DEAD || !object_dead(&th->object) || th->call.request.count)
        return BUSY;
    return charge_release(&th->body, false, last);
}
