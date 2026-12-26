#ifndef PACHA_PARALLEL_H
#define PACHA_PARALLEL_H
#include "execution.h"

/* 通常の実行・通信は自CPUの参加記録で回収を防ぐ。所属変更や複数表への
 * 公開を行う編集側は全参加者の退出を待つ。参加中は移動・再入・昇格を禁止する。 */
struct participation {
    uint32_t active;
    unsigned char padding[64 - sizeof(uint32_t)]; /* 隣のCPUの在席更新と同じキャッシュ行を奪い合わない。 */
};
struct publication {
    uint32_t next, owner, editing;
    struct participation *members;
    uint32_t count;
};

bool parallel_try_enter(struct publication *, uint32_t cpu);
void parallel_enter(struct publication *, uint32_t cpu);
void parallel_leave(struct publication *, uint32_t cpu);
void edit_begin(struct publication *);
void edit_end(struct publication *);

/* 呼出中のThread・キューは参加区間により回収されない。
 * 通常の候補選択・移動・起床は別のCPUでも同時に実行できる。 */
void guard_take(struct lock_guard *, struct klock *, enum lock_rank, uint64_t id);
void guard_drop(struct lock_guard *);
int dispatch_ready(struct cpu *, uint64_t time);
int steal_ready(struct cpu *source, struct cpu *idle);
#endif
