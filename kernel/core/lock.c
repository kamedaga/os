#include "lock.h"

#ifdef __FRAMAC__
extern uint32_t lock_load(uint32_t *, int);
#define __atomic_load_n lock_load
extern bool lock_exchange(uint32_t *, uint32_t *, uint32_t, bool, int, int);
extern void lock_store(uint32_t *, uint32_t, int);
#define __atomic_compare_exchange_n lock_exchange
#define __atomic_store_n lock_store
#endif

static struct lock_context *(*current_context)(void);

int lock_init(struct lock_context *(*current)(void))
{
    if (!current)
        return INVALID;
    if (current_context)
        return BUSY;
    current_context = current;
    return OK;
}

struct lock_context *lock_current(void)
{
    if (!current_context)
        __builtin_trap();
    return current_context();
}

/*@ assigns \nothing;
    ensures \result != 0 <==>
        (outer < inner || (outer == inner && first < second));
    ensures outer == inner && first == second ==> \result == 0;
*/
bool lock_order(unsigned outer, uint64_t first, unsigned inner, uint64_t second)
{
    return outer < inner || (outer == inner && first < second);
}

int lock_enter(struct lock_context *ctx, struct lock_guard *guard, struct klock *lock,
               enum lock_rank rank, uint64_t id)
{
    struct lock_guard *outer = ctx->top;
    if (rank < LOCK_FACTORY || rank > LOCK_CPU)
        return INVALID;
    if (outer && !lock_order(outer->rank, outer->id, rank, id))
        return DENIED;
    for (struct lock_guard *p = outer; p; p = p->parent)
        if (p == guard || p->lock == lock)
            return DENIED;

    /* IRQが中断元のロックを待つと中断元は解放できない。IRQは一度だけ試す。 */
    for (;;) {
        uint32_t free = 0;
        if (__atomic_compare_exchange_n(&lock->held, &free, 1, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            break;
        if (ctx->interrupt)
            return AGAIN;
        /* 保持中のCPUが解放するまで読取りだけで待つ。失敗する比較交換を
         * 繰り返すと、解放側と同じキャッシュ行を待機者同士で奪い合う。 */
        while (__atomic_load_n(&lock->held, __ATOMIC_RELAXED)) {
#if defined(__x86_64__) && !defined(__FRAMAC__)
            __asm__ volatile("pause");
#endif
        }
    }
    *guard = (struct lock_guard){ lock, outer, rank, id };
    ctx->top = guard;
    return OK;
}

int lock_leave(struct lock_context *ctx, struct lock_guard *guard)
{
    if (!guard || ctx->top != guard)
        return DENIED;
    struct klock *lock = guard->lock;
    ctx->top = guard->parent;
    *guard = (struct lock_guard){0};
    __atomic_store_n(&lock->held, 0, __ATOMIC_RELEASE);
    return OK;
}
