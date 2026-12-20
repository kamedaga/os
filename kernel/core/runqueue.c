#include "internal.h"

#ifdef __FRAMAC__
/* 負荷の観測には原子操作を使う。WPでは候補の正確さを仮定しない。 */
extern uint64_t load_hint_atomic(const uint64_t *, int);
extern void store_hint_atomic(uint64_t *, uint64_t, int);
#define __atomic_load_n load_hint_atomic
#define __atomic_store_n store_hint_atomic
#endif

static bool contains(struct affinity set, uint32_t id)
{
    uint32_t index = id / 64;
    return index < set.count && (set.words[index] & (UINT64_C(1) << (id % 64)));
}

bool cpu_allowed(const struct thread *th, const struct cpu *cpu)
{
    return cpu->online && contains(th->allowed, cpu->id);
}

void queue_publish_load(struct cpu *cpu)
{
    /* 古い値でも配置の候補が変わるだけで、実行権は移らない。 */
    uint64_t load = (uint64_t)cpu->queued + (cpu->current != NULL);
    __atomic_store_n(&cpu->load_hint, load, __ATOMIC_RELAXED);
}

static uint64_t load(const struct cpu *cpu)
{
    return __atomic_load_n(&cpu->load_hint, __ATOMIC_RELAXED);
}

struct cpu *sched_target(struct scheduler *s, const struct thread *th)
{
    struct cpu *best = NULL;
    uint64_t minimum = UINT64_MAX;
    for (uint32_t i = 0; i < s->count; ++i) {
        struct cpu *candidate = &s->cpus[i];
        uint64_t n = load(candidate);
        if (n < minimum && cpu_allowed(th, candidate)) {
            best = candidate;
            minimum = n;
        }
    }
    /* 他のCPUを遊ばせずに済むときだけ、前回のCPUを優先する。 */
    struct cpu *prev = th->cpu;
    if (best && prev && cpu_allowed(th, prev) && load(prev) <= minimum + (minimum != 0))
        return prev;
    return best;
}

/*@ requires \valid(cpu);
    requires cpu->current != \null ==> \valid_read(cpu->current);
    requires cpu->head != \null ==> \valid_read(cpu->head);
    assigns cpu->baseline;
    ensures cpu->baseline >= \old(cpu->baseline);
    ensures cpu->current != \null || cpu->head != \null ==>
        (cpu->current != \null && cpu->baseline >= cpu->current->vruntime) ||
        (cpu->head != \null && cpu->baseline >= cpu->head->vruntime);
    ensures cpu->current == \null && cpu->head == \null ==>
        cpu->baseline == \old(cpu->baseline);
    ensures cpu->baseline > \old(cpu->baseline) ==>
        (cpu->current == \null || cpu->baseline <= cpu->current->vruntime) &&
        (cpu->head == \null || cpu->baseline <= cpu->head->vruntime);
    ensures cpu->baseline > \old(cpu->baseline) ==>
        (cpu->current != \null && cpu->baseline == cpu->current->vruntime) ||
        (cpu->head != \null && cpu->baseline == cpu->head->vruntime);
*/
void queue_advance(struct cpu *cpu)
{
    struct thread *least = cpu->head;
    if (cpu->current && (!least || cpu->current->vruntime < least->vruntime))
        least = cpu->current;
    if (least && least->vruntime > cpu->baseline)
        cpu->baseline = least->vruntime;
}

void queue_insert(struct cpu *cpu, struct thread *th)
{
    struct thread *prev = NULL;
    struct thread *next = cpu->head;
    /* 同じ仮想時刻の末尾に置く。先頭に戻すと同値の他のThreadが実行できなくなる。 */
    while (next && next->vruntime <= th->vruntime) {
        prev = next;
        next = next->next_ready;
    }
    th->prev_ready = prev;
    th->next_ready = next;
    if (prev)
        prev->next_ready = th;
    else
        cpu->head = th;
    if (next)
        next->prev_ready = th;
    ++cpu->queued;
    th->cpu = cpu;
    th->state = READY;
    queue_publish_load(cpu);
    if (cpu->kick)
        cpu->kick(cpu);
}

void queue_remove(struct thread *th)
{
    struct cpu *cpu = th->cpu;
    th->lag = th->vruntime - cpu->baseline;
    if (th->prev_ready)
        th->prev_ready->next_ready = th->next_ready;
    else
        cpu->head = th->next_ready;
    if (th->next_ready)
        th->next_ready->prev_ready = th->prev_ready;
    if (cpu->yielded == th)
        cpu->yielded = NULL;
    --cpu->queued;
    th->prev_ready = th->next_ready = NULL;
    th->state = BLOCKED;
    queue_publish_load(cpu);
}

/*@ requires \valid_read(cpu);
    requires cpu->head != \null ==> \valid_read(cpu->head);
    assigns \result \from cpu->head, cpu->yielded,
            cpu->head[0 .. (cpu->head == \null ? -1 : 0)].next_ready;
    ensures (\result == \null) <==> (cpu->head == \null);
    ensures cpu->head != cpu->yielded ==> \result == cpu->head;
    ensures cpu->head != \null && cpu->head->next_ready == \null ==> \result == cpu->head;
    ensures cpu->head != \null && cpu->head == cpu->yielded &&
            cpu->head->next_ready != \null ==> \result == cpu->head->next_ready;
*/
struct thread *queue_next(const struct cpu *cpu)
{
    /* 候補の仮選択と確定で同じ規則を使う。yieldは次の一本に一度だけ譲る。 */
    struct thread *th = cpu->head;
    return th && th == cpu->yielded && th->next_ready ? th->next_ready : th;
}

/*@ requires \valid(value);
    assigns *value;
    ensures \result == OK <==> lag <= UINT64_MAX - baseline;
    ensures \result == OK ==> *value >= baseline && *value - baseline == lag;
    ensures \result != OK ==> *value == \old(*value);
*/
int queue_rebase(uint64_t baseline, uint64_t lag, uint64_t *value)
{
    if (lag > UINT64_MAX - baseline)
        return LIMIT;
    *value = baseline + lag;
    return OK;
}

int sched_migrate(struct thread *th, struct cpu *dest)
{
    if (th->state != READY)
        return BUSY;
    struct cpu *src = th->cpu;
    if (src == dest || !cpu_allowed(th, dest))
        return INVALID;
    uint64_t lag = th->vruntime - src->baseline;
    uint64_t value;
    if (dest->queued == UINT32_MAX || queue_rebase(dest->baseline, lag, &value))
        return LIMIT;
    queue_remove(th);
    queue_advance(src);
    th->vruntime = value;
    queue_insert(dest, th);
    return OK;
}

struct cpu *sched_donor(struct scheduler *s, const struct cpu *idle, struct affinity tried)
{
    struct cpu *best = NULL;
    uint64_t maximum = 0;
    for (uint32_t i = 0; i < s->count; ++i) {
        struct cpu *src = &s->cpus[i];
        uint64_t n = load(src);
        if (src != idle && src->online && !contains(tried, i) && n > maximum) {
            best = src;
            maximum = n;
        }
    }
    return best;
}

struct thread *sched_candidate(struct cpu *source, const struct cpu *idle)
{
    for (struct thread *th = source->head; th; th = th->next_ready)
        if (cpu_allowed(th, idle))
            return th;
    return NULL;
}

int sched_steal(struct cpu *source, struct cpu *idle, struct thread *candidate)
{
    if (!candidate || candidate->cpu != source || candidate->state != READY ||
        idle->head || idle->current)
        return AGAIN;
    return sched_migrate(candidate, idle);
}
