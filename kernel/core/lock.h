#ifndef PACHA_LOCK_H
#define PACHA_LOCK_H
#include "object.h"

enum lock_rank {
    LOCK_FACTORY = 1, LOCK_FD, LOCK_RESOURCE, LOCK_SUBSCRIPTION, LOCK_THREAD, LOCK_CPU
};

struct klock {
    uint32_t held;
};

struct lock_guard {
    struct klock *lock;
    struct lock_guard *parent;
    enum lock_rank rank;
    uint64_t id;
};

/* 実行文脈ごとに先頭を一つ持つ。ガードは取得から解放まで移動しない。
 * 同種のIDは保護対象の生存中に固定する。割込み側では待たずに保留する。 */
struct lock_context {
    struct lock_guard *top;
    bool interrupt;
};
/* 起動時に一度だけCPU固有領域の取得関数を登録する。排他中のCPU移動は禁止。
 * IRQは中断元と別の文脈を使い、通常の資源操作は割込み後段に送る。 */
int lock_init(struct lock_context *(*current)(void));
struct lock_context *lock_current(void);
int lock_enter(struct lock_context *, struct lock_guard *, struct klock *,
               enum lock_rank, uint64_t id);
int lock_leave(struct lock_context *, struct lock_guard *);
bool lock_order(unsigned outer, uint64_t first, unsigned inner, uint64_t second);
#endif
