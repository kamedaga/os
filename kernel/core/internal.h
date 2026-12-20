#ifndef PACHA_INTERNAL_H
#define PACHA_INTERNAL_H
#include "execution.h"

/* 公開関数で必要な排他を確保した後の状態遷移だけに使う。 */
void task_detach(struct thread *);
void thread_finish(struct thread *);
/*@ requires \valid_read(th) && \valid_read(th->task);
    assigns \nothing;
    ensures (\result != 0) <==> (th->stopped || th->task->stopped ||
             (th->task->replacing && th->task->replacement_owner != th));
*/
bool thread_paused(const struct thread *th);
bool thread_waiting(const struct thread *);
void queue_publish_load(struct cpu *);
bool cpu_allowed(const struct thread *, const struct cpu *);
void queue_insert(struct cpu *, struct thread *);
void queue_remove(struct thread *);
void queue_advance(struct cpu *);
struct thread *queue_next(const struct cpu *);
int queue_rebase(uint64_t baseline, uint64_t lag, uint64_t *value);
#endif
