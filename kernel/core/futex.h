#ifndef PACHA_FUTEX_H
#define PACHA_FUTEX_H
#include "execution.h"
#include "memory.h"

/* 同じ共有ページの別名は同じ領域で解決する。通常のキーは独立に分割できる。
 * requeueの両端、PIの依存グラフはそれぞれ同一領域に置く。 */
struct futex_domain {
    struct wait_source source;
    struct futex *keys;
};

struct futex {
    struct futex_domain *domain;
    struct futex *next, *next_owned;
    struct page_pin pin;
    struct buddy *ram;
    uint32_t *word;
    struct wait_queue waiters;
    struct thread *owner;
};

/* ゼロ初期化したキー記録を渡す。固定中は物理ページが再利用されないので、
 * 語のカーネルアドレスで同一性を判定できる。解除まで記録と領域を保持する。
 * 登録と撤去には呼出側で空間とキー記録の寿命を排他する。 */
int futex_bind(struct futex_domain *, struct futex *, struct address_space *, uint64_t address);
int futex_unbind(struct futex *);
/* 呼出側がページの生存を保証する。実際の待機登録ではキューの排他内で再照合する。 */
bool futex_matches(const uint32_t *word, uint32_t expected);
int futex_wait(struct futex *, struct thread *, uint32_t expected, uint64_t deadline, uint64_t now);
int futex_wake(struct futex *, uint32_t limit, uint32_t *woken);
int futex_exchange(struct futex *wake, struct futex *wait, uint32_t limit, uint32_t *woken,
                   struct thread *, uint32_t expected, uint64_t deadline, uint64_t now);
int futex_requeue(struct futex *from, struct futex *to, uint32_t expected,
                  uint32_t wake, uint32_t move, uint32_t *processed);
int futex_update(struct futex *, uint32_t expected, uint32_t value, uint32_t limit, uint32_t *woken);
/* idは入口が保持中のThreadに対応させた非0の番号。所有権はThread自体で確認する。
 * 関係する実行中のCPUは重み変更前に実行区間を精算し、ThreadとCPUを保護する。 */
int futex_pi_lock(struct futex *, struct thread *, uint32_t id, uint64_t deadline, uint64_t now);
int futex_pi_unlock(struct futex *, struct thread *);
#endif
