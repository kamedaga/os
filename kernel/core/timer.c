#include "io.h"

int timer_arm(struct timer_queue *q, struct alarm *a, struct thread *th)
{
    const struct wait *w = &th->wait;
    if (a->waiter || w->state != ARMED)
        return BUSY;
    if (w->deadline == UINT64_MAX)
        return INVALID;
    struct alarm **link = &q->head;
    while (*link && (*link)->deadline <= w->deadline)
        link = &(*link)->next;
    *a = (struct alarm){ th, w->token, w->deadline, *link };
    *link = a;
    return OK;
}

int timer_disarm(struct timer_queue *q, struct alarm *a)
{
    struct alarm **link = &q->head;
    while (*link && *link != a)
        link = &(*link)->next;
    if (!*link)
        return CLOSED;
    *link = a->next;
    *a = (struct alarm){0};
    return OK;
}

struct alarm *timer_pop(struct timer_queue *q, uint64_t now)
{
    struct alarm *a = q->head;
    if (!a || a->deadline > now)
        return NULL;
    /* 保持参照ごと記録を渡す。キューの排他外で完了するため、同じThreadの次の待機と競合し得る。 */
    q->head = a->next;
    a->next = NULL;
    return a;
}

/*@ requires \valid_read(cpu) && \valid_read(q);
    requires q->head != \null ==> \valid_read(q->head);
    requires q->timers != \null ==> \valid_read(&q->timers->setting.first);
    assigns \nothing;
    ensures q->timers != \null ==> \result <= q->timers->setting.first;
    ensures q->head != \null ==> \result <= q->head->deadline;
    ensures cpu->current != \null && cpu->head != \null ==>
            \result <= cpu->slice_start + QUANTUM_NS;
    ensures \result == UINT64_MAX ||
            (q->timers != \null && \result == q->timers->setting.first) ||
            (q->head != \null && \result == q->head->deadline) ||
            (cpu->current != \null && cpu->head != \null &&
             \result == cpu->slice_start + QUANTUM_NS);
    ensures (cpu->current == \null || cpu->head == \null) &&
            q->head == \null && q->timers == \null ==> \result == UINT64_MAX;
*/
uint64_t sched_deadline(const struct cpu *cpu, const struct timer_queue *q)
{
    uint64_t deadline = q->head ? q->head->deadline : UINT64_MAX;
    if (q->timers && q->timers->setting.first < deadline)
        deadline = q->timers->setting.first;
    if (cpu->current && cpu->head && cpu->slice_start <= UINT64_MAX - QUANTUM_NS) {
        uint64_t slice = cpu->slice_start + QUANTUM_NS;
        if (slice < deadline)
            return slice;
    }
    return deadline;
}
