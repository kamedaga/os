#ifndef PACHA_CHANNEL_INTERNAL_H
#define PACHA_CHANNEL_INTERNAL_H
#include "execution.h"

/* 端点・バッファごとに独立した排他を使う。元のFDと転送先表は呼出側で
 * 先に保護しておく。割込みからは直接呼ばず、保留を処理する側で取得する。 */
void watch_publish(struct object *);
struct source_guard {
    struct object *publisher;
    struct lock_context *context;
    struct lock_guard guard;
};
void source_lock(struct wait_source *, struct source_guard *);
void source_unlock(struct source_guard *);
int source_begin(struct wait_source *, struct wait_queue *, struct thread *,
                 uint64_t mask, uint64_t deadline, uint64_t now);
int source_complete(struct thread *, uint64_t token, int result);
void source_notify(struct wait_queue *, uint64_t mask, int result, bool all);
void source_finish(struct thread *);
void source_move(struct thread *, struct wait_queue *);
int wait_claim(struct thread *, uint64_t token, int result);
void ipc_cancel_locked(struct thread *);
void ipc_abandon(struct object *);
void futex_depart(struct thread *);
void futex_owner_exit(struct thread *);
void futex_reweight(struct thread *, uint32_t weight);
void sched_set_effective(struct thread *, uint32_t weight);
#endif
