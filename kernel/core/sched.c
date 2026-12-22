#include "internal.h"
#include "channel_internal.h"

void sched_init(struct scheduler *s, struct cpu *cpus, uint32_t count)
{
    *s = (struct scheduler){ cpus, count };
    for (uint32_t i = 0; i < count; ++i)
        cpus[i] = (struct cpu){ .id = i, .online = true, .deadlines.owner = &cpus[i] };
}

int sched_dispatch(struct cpu *cpu, uint64_t now)
{
    if (!cpu->online || cpu->current || cpu->irq_depth)
        return BUSY;
    struct thread *next = queue_next(cpu);
    if (!next)
        return AGAIN;
    if (now < cpu->since)
        return INVALID;
    cpu->idle_ns += now - cpu->since;
    cpu->yielded = NULL;
    queue_remove(next);
    next->state = RUNNING;
    cpu->current = next;
    queue_publish_load(cpu);
    cpu->since = cpu->slice_start = now;
    queue_advance(cpu);
    return OK;
}

/*@ requires \valid(th) && 0 < th->weight && th->remainder < th->weight;
    assigns th->vruntime, th->remainder;
    ensures \result == OK || \result == LIMIT;
    ensures \result != OK ==> th->vruntime == \old(th->vruntime) &&
                              th->remainder == \old(th->remainder);
    ensures \result == OK ==> th->remainder < th->weight &&
        th->vruntime == \old(th->vruntime) +
            (elapsed * 1024 + \old(th->remainder)) / th->weight &&
        th->remainder == (elapsed * 1024 + \old(th->remainder)) % th->weight;
    ensures \result == LIMIT ==> elapsed * 1024 + \old(th->remainder) > UINT64_MAX ||
        \old(th->vruntime) + (elapsed * 1024 + \old(th->remainder)) / th->weight > UINT64_MAX;
*/
static int advance_runtime(struct thread *th, uint64_t elapsed)
{
    /* 短い呼出しを繰り返しても実行時間が切り捨てられないよう、除算の余りを次回へ持ち越す。 */
    if (elapsed > (UINT64_MAX - th->remainder) / 1024)
        return LIMIT;
    uint64_t scaled = elapsed * 1024 + th->remainder;
    uint64_t delta = scaled / th->weight;
    if (delta > UINT64_MAX - th->vruntime)
        return LIMIT;
    th->vruntime += delta;
    th->remainder = scaled % th->weight;
    return OK;
}

int sched_account(struct cpu *cpu, uint64_t now, bool kernel)
{
    struct thread *th = cpu->current;
    if (!th || th->state != RUNNING || cpu->irq_depth)
        return BUSY;
    if (now < cpu->since)
        return INVALID;
    uint64_t elapsed = now - cpu->since;
    uint64_t *total = kernel ? &th->kernel_ns : &th->user_ns;
    if (elapsed > UINT64_MAX - *total || advance_runtime(th, elapsed))
        return LIMIT;
    *total += elapsed;
    /* Thread が移動・終了しても、実行した CPU に時間を残す。 */
    if (kernel) cpu->kernel_ns += elapsed;
    else cpu->user_ns += elapsed;
    cpu->since = now;
    queue_advance(cpu);
    return OK;
}

int sched_irq_enter(struct cpu *cpu, uint64_t now, bool kernel)
{
    if (cpu->irq_depth == UINT32_MAX)
        return LIMIT;
    if (cpu->irq_depth) {
        ++cpu->irq_depth;
        return OK;
    }
    /* 最外周で一度だけ実行区間を閉じる。退避中は既に計上を終えている。 */
    if (cpu->current && cpu->current->state == RUNNING) {
        int error = sched_account(cpu, now, kernel);
        if (error)
            return error;
    } else {
        if (now < cpu->since)
            return INVALID;
        cpu->idle_ns += now - cpu->since;
    }
    cpu->irq_start = now;
    cpu->irq_depth = 1;
    return OK;
}

int sched_irq_leave(struct cpu *cpu, uint64_t now)
{
    if (!cpu->irq_depth || now < cpu->irq_start)
        return INVALID;
    if (--cpu->irq_depth)
        return OK;
    uint64_t elapsed = now - cpu->irq_start;
    cpu->irq_ns += elapsed;
    cpu->since = now;
    /* IRQ時間で実行中のThreadの量子を消費しない。 */
    if (cpu->current && cpu->current->state == RUNNING)
        cpu->slice_start += elapsed;
    return OK;
}

int sched_weight(struct thread *th, uint32_t weight, uint64_t now, bool kernel)
{
    if (!weight)
        return INVALID;
    if (th->state == DEAD || th->state == SAVING)
        return BUSY;
    if (th->state == RUNNING) {
        int error = sched_account(th->cpu, now, kernel);
        if (error)
            return error;
    }
    futex_reweight(th, weight);
    return OK;
}

/*@ requires \valid(th) && th->weight > 0 && th->remainder < th->weight;
    requires weight > 0;
    assigns th->weight, th->remainder;
    ensures th->weight == weight && th->remainder < weight;
    ensures th->remainder == \old(th->remainder) * weight / \old(th->weight);
*/
void sched_set_effective(struct thread *th, uint32_t weight)
{
    /* 仮想時間の整数部は変わらないため、実行列内の順序も変わらない。 */
    th->remainder = th->remainder * weight / th->weight;
    th->weight = weight;
}

/*@ requires \valid_read(cpu);
    requires cpu->current != \null ==> \valid_read(cpu->current) && \valid_read(cpu->current->task);
    assigns \nothing;
    ensures cpu->irq_depth != 0 || cpu->current == \null ==> \result == 0;
    ensures \result != 0 ==> cpu->current != \null && cpu->current->state == RUNNING;
    ensures cpu->current != \null && !cpu->current->exiting && !cpu->current->stopped &&
            !cpu->current->task->stopped && !cpu->current->task->replacing &&
            (cpu->head == \null || now < cpu->slice_start + QUANTUM_NS) ==> \result == 0;
    ensures cpu->irq_depth == 0 && cpu->current != \null && cpu->current->state == RUNNING &&
            cpu->head != \null && now >= cpu->slice_start + QUANTUM_NS ==> \result != 0;
*/
bool sched_due(const struct cpu *cpu, uint64_t now)
{
    const struct thread *th = cpu->current;
    return !cpu->irq_depth && th && th->state == RUNNING &&
           (th->exiting || thread_paused(th) ||
            (cpu->head && now >= cpu->slice_start && now - cpu->slice_start >= QUANTUM_NS));
}

int sched_save(struct cpu *cpu, enum save_reason reason, uint64_t now, bool kernel,
               uint64_t *id)
{
    struct thread *th = cpu->current;
    if (!th || th->state != RUNNING || cpu->irq_depth)
        return BUSY;
    if (reason < PREEMPT || reason > EXIT_THREAD)
        return INVALID;
    if (reason == PARK && th->wait.state != ARMED)
        return AGAIN; /* 休眠の確定より先に待機が完了した。 */
    if ((reason == STOP && !thread_paused(th)) || (reason == EXIT_THREAD && !th->exiting))
        return INVALID;
    if (cpu->save_id == UINT64_MAX)
        return LIMIT;
    int error = sched_account(cpu, now, kernel);
    if (error)
        return error;
    *id = ++cpu->save_id;
    th->reason = reason;
    th->parked = reason == PARK;
    th->lag = th->vruntime - cpu->baseline;
    th->state = SAVING;
    /* レジスタとカーネルスタックの退避が確認できるまで、元CPUに実行権を残す。 */
    return OK;
}

int sched_wake(struct cpu *dest, struct thread *th)
{
    if (th->state != BLOCKED || thread_paused(th) || thread_waiting(th))
        return BUSY;
    if (!dest || !cpu_allowed(th, dest))
        return AGAIN;
    if (dest->queued == UINT32_MAX)
        return LIMIT;
    if (dest != th->cpu) {
        if (queue_rebase(dest->baseline, th->lag, &th->vruntime))
            return LIMIT;
    } else if (th->vruntime < dest->baseline) {
        th->vruntime = dest->baseline;
    }
    th->parked = false;
    queue_insert(dest, th);
    return OK;
}

/*@ requires \valid(cpu);
    requires cpu->current != \null ==> \valid_read(cpu->current);
    assigns cpu->current, \result \from cpu->current, cpu->save_id, id,
            cpu->current[0 .. (cpu->current == \null ? -1 : 0)].state;
    ensures \result != \null <==>
            (\old(cpu->current) != \null && \old(cpu->current->state) == SAVING &&
             id == cpu->save_id);
    ensures \result != \null ==> \result == \old(cpu->current) && cpu->current == \null;
    ensures \result == \null ==> cpu->current == \old(cpu->current);
*/
static struct thread *release_cpu(struct cpu *cpu, uint64_t id)
{
    struct thread *th = cpu->current;
    if (!th || th->state != SAVING || id != cpu->save_id)
        return NULL;
    /* 退避完了の再送が同じ実行権を返せないよう、次の状態を選ぶ前に所有者を外す。 */
    cpu->current = NULL;
    return th;
}

int sched_saved(struct cpu *cpu, uint64_t id)
{
    if (cpu->irq_depth)
        return BUSY;
    struct thread *th = release_cpu(cpu, id);
    if (!th)
        return CLOSED;
    queue_publish_load(cpu);
    if (th->exiting) {
        thread_finish(th);
    } else if (thread_paused(th) || thread_waiting(th)) {
        th->state = BLOCKED;
    } else if (!cpu_allowed(th, cpu) || cpu->queued == UINT32_MAX) {
        th->state = BLOCKED;
        queue_advance(cpu);
        return AGAIN;
    } else {
        th->parked = false;
        if (th->reason == YIELD && cpu->head)
            cpu->yielded = th;
        queue_insert(cpu, th);
    }
    queue_advance(cpu);
    return OK;
}
