#ifndef PACHA_FACTORY_H
#define PACHA_FACTORY_H
#include "object.h"

struct budget {
    uint64_t bytes, pages;
};

enum charge_state { EMPTY, PENDING, CHARGED, HELD };
struct charge {
    struct factory *owner;
    struct budget amount;
    enum charge_state state;
    const struct charge *identity; /* 複製した記録による二重返却を拒む。 */
};

enum factory_state { ACTIVE, CLOSING, DRAINED };
struct factory {
    struct object object;
    struct budget limit, pending, used, delegated;
    struct factory *first_child, *sibling;
    uint32_t users;
    enum factory_state state;
};

/* Rootは停止まで保持する。子の作成時に利用権と保持参照を一つずつ渡す。
 * 親子関係の変更と失効は親から子の順で排他する。利用権を失っても課金が残る間は回収しない。 */
void factory_root(struct factory *, struct budget);
int factory_derive(struct factory *parent, struct budget, struct factory *child);
void factory_revoke(struct factory *);
int factory_use(struct factory *);
void factory_unuse(struct factory *);
/* 参照が尽きた子を外す。親も回収可能になった場合はlastに返す。 */
int factory_reap(struct factory *child, struct factory **last);

/* 予約記録はゼロ初期化し、返却まで同じ場所に置く。課金先を保持し、その排他下で更新する。
 * 確定時のCLOSEDでは予約を残す。確保物を片付けてから明示的に返却する。
 * 返却でFactoryの最後の参照が消えた場合はlastを回収側に渡す。 */
int charge_reserve(struct factory *, struct budget, struct charge *);
int charge_commit(struct charge *);
/* 物理確保前に予約した分を、確保後の安定した格納場所に一度だけ移す。 */
int charge_publish(struct charge *pending, struct charge *destination);
/* 同じ課金先の確定済み記録を統合する。成功時はextraを消費する。 */
int charge_merge(struct charge *base, struct charge *extra);
int charge_hold(struct charge *);
int charge_release(struct charge *, bool completed, struct factory **last);

/*@ assigns \nothing;
    ensures \result != 0 <==> used + pending + delegated + amount <= limit;
*/
bool budget_fits(uint64_t limit, uint64_t used, uint64_t pending,
                 uint64_t delegated, uint64_t amount);
#endif
