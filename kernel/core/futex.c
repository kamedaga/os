#include "futex.h"
#include "channel_internal.h"

#ifdef __FRAMAC__
extern uint32_t __atomic_load_n(const uint32_t *, int);
extern bool __atomic_compare_exchange_n(uint32_t *, uint32_t *, uint32_t, bool, int, int);
#endif

int futex_bind(struct futex_domain *d, struct futex *f, struct address_space *s, uint64_t address)
{
    if (address % sizeof(uint32_t))
        return INVALID;
    if (f->domain)
        return BUSY;
    int error = space_pin(s, address, true, &f->pin);
    if (error)
        return error;
    struct buddy *ram = s->pool->ram;
    unsigned char *base = frame_data(ram, f->pin.frame);
    uint32_t *word = (uint32_t *)(base + address % PAGE_SIZE);
    for (struct futex *key = d->keys; key; key = key->next) {
        if (key->word == word) {
            page_unpin(ram, &f->pin);
            return BUSY;
        }
    }
    f->word = word;
    f->ram = ram;
    f->domain = d;
    f->next = d->keys;
    d->keys = f;
    return OK;
}

int futex_unbind(struct futex *f)
{
    if (!f->domain)
        return CLOSED;
    if (f->waiters.first || f->owner)
        return BUSY;
    struct futex **link = &f->domain->keys;
    while (*link != f)
        link = &(*link)->next;
    int error = page_unpin(f->ram, &f->pin);
    if (!error) {
        *link = f->next;
        *f = (struct futex){0};
    }
    return error;
}

bool futex_matches(const uint32_t *word, uint32_t expected)
{
    return __atomic_load_n(word, __ATOMIC_ACQUIRE) == expected;
}

static bool replace(struct futex *f, uint32_t old, uint32_t value)
{
    return __atomic_compare_exchange_n(f->word, &old, value, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static int register_wait(struct futex *f, struct thread *th, uint64_t deadline, uint64_t now)
{
    int error = source_begin(&f->domain->source, &f->waiters, th, 1, deadline, now);
    if (!error)
        th->waiting_on = f;
    return error;
}

static uint32_t wake_locked(struct futex *f, uint32_t limit, int result)
{
    uint32_t n = 0;
    while (n < limit && f->waiters.first) {
        struct thread *th = f->waiters.first;
        if (source_complete(th, th->wait.token, result))
            __builtin_trap();
        ++n;
    }
    return n;
}

int futex_exchange(struct futex *wake, struct futex *wait, uint32_t limit, uint32_t *woken,
                   struct thread *th, uint32_t expected, uint64_t deadline, uint64_t now)
{
    *woken = 0;
    if (wake && (wake == wait || wake->domain != wait->domain))
        return INVALID;
    struct source_guard g;
    source_lock(&wait->domain->source, &g);
    int error = OK;
    if (wait->owner || (wake && wake->owner))
        error = BUSY;
    else if (!futex_matches(wait->word, expected))
        error = AGAIN;
    else {
        error = register_wait(wait, th, deadline, now);
        /* 期限を過ぎていても相手の起床は確定し、件数を返す。 */
        if (wake && (!error || error == TIMEOUT))
            *woken = wake_locked(wake, limit, OK);
    }
    source_unlock(&g);
    return error;
}

int futex_wait(struct futex *f, struct thread *th, uint32_t expected, uint64_t deadline, uint64_t now)
{
    uint32_t unused;
    return futex_exchange(NULL, f, 0, &unused, th, expected, deadline, now);
}

int futex_wake(struct futex *f, uint32_t limit, uint32_t *woken)
{
    struct source_guard g;
    source_lock(&f->domain->source, &g);
    int error = f->owner ? BUSY : OK;
    *woken = error ? 0 : wake_locked(f, limit, OK);
    source_unlock(&g);
    return error;
}

int futex_requeue(struct futex *from, struct futex *to, uint32_t expected,
                  uint32_t wake, uint32_t move, uint32_t *processed)
{
    *processed = 0;
    if (from == to || from->domain != to->domain)
        return INVALID;
    struct source_guard g;
    source_lock(&from->domain->source, &g);
    int error = OK;
    if (from->owner || to->owner)
        error = BUSY;
    else if (!futex_matches(from->word, expected))
        error = AGAIN;
    else {
        *processed = wake_locked(from, wake, OK);
        while (move && from->waiters.first) {
            struct thread *th = from->waiters.first;
            source_move(th, &to->waiters);
            th->waiting_on = to;
            ++*processed;
            --move;
        }
    }
    source_unlock(&g);
    return error;
}

int futex_update(struct futex *f, uint32_t expected, uint32_t value, uint32_t limit, uint32_t *woken)
{
    struct source_guard g;
    source_lock(&f->domain->source, &g);
    int error = f->owner ? BUSY : replace(f, expected, value) ? OK : AGAIN;
    *woken = error ? 0 : wake_locked(f, limit, OK);
    source_unlock(&g);
    return error;
}

/* 重みが変わらなければ、その先の所有者の候補も変わらない。
 * 撤去時も全所有キーを調べることで、別の待機者による継承を維持する。 */
static void propagate(struct thread *th)
{
    while (th) {
        uint32_t weight = th->base_weight;
        for (struct futex *f = th->owned; f; f = f->next_owned)
            for (struct thread *p = f->waiters.first; p; p = p->link.next)
                if (p->weight > weight)
                    weight = p->weight;
        if (th->weight == weight)
            break;
        sched_set_effective(th, weight);
        th = th->waiting_on ? th->waiting_on->owner : NULL;
    }
}

void futex_reweight(struct thread *th, uint32_t weight)
{
    struct futex *f = th->owned ? th->owned : th->waiting_on;
    struct source_guard g;
    if (f)
        source_lock(&f->domain->source, &g);
    th->base_weight = weight;
    propagate(th);
    if (f)
        source_unlock(&g);
}

void futex_depart(struct thread *th)
{
    struct futex *f = th->waiting_on;
    th->waiting_on = NULL;
    if (f->owner)
        propagate(f->owner);
}

/*@ assigns \nothing;
    ensures cycle ==> \result == BUSY;
    ensures !cycle && depth >= 32 ==> \result == LIMIT;
    ensures \result == OK <==> (!cycle && depth < 32);
*/
static int dependency_step(bool cycle, unsigned depth)
{
    if (cycle)
        return BUSY;
    return depth >= 32 ? LIMIT : OK;
}

static void attach(struct futex *f, struct thread *th)
{
    f->owner = th;
    f->next_owned = th->owned;
    th->owned = f;
}

static void detach(struct futex *f)
{
    struct futex **link = &f->owner->owned;
    while (*link != f)
        link = &(*link)->next_owned;
    *link = f->next_owned;
    f->owner = NULL;
    f->next_owned = NULL;
}

static int acquire(struct futex *f, struct thread *th, uint32_t id, uint64_t deadline, uint64_t now)
{
    if (!id || (th->pi_id && th->pi_id != id))
        return INVALID;
    if (th->state != RUNNING || th->exiting || th->wait.state != IDLE ||
        (th->owned && th->owned->domain != f->domain))
        return BUSY;
    if (!f->owner) {
        if (f->waiters.first || !replace(f, 0, id))
            return BUSY;
        th->pi_id = id;
        attach(f, th);
        return OK;
    }
    if (__atomic_load_n(f->word, __ATOMIC_ACQUIRE) != f->owner->pi_id)
        return AGAIN;
    unsigned depth = 0;
    for (struct thread *p = f->owner; p; p = p->waiting_on ? p->waiting_on->owner : NULL) {
        int error = dependency_step(p == th, depth++);
        if (error)
            return error;
    }
    int error = register_wait(f, th, deadline, now);
    if (!error) {
        th->pi_id = id;
        propagate(f->owner);
    }
    return error;
}

int futex_pi_lock(struct futex *f, struct thread *th, uint32_t id, uint64_t deadline, uint64_t now)
{
    struct source_guard g;
    source_lock(&f->domain->source, &g);
    int error = acquire(f, th, id, deadline, now);
    source_unlock(&g);
    return error;
}

int futex_pi_unlock(struct futex *f, struct thread *th)
{
    struct source_guard g;
    source_lock(&f->domain->source, &g);
    struct thread *best = f->waiters.first;
    for (struct thread *p = best; p; p = p->link.next)
        if (p->weight > best->weight)
            best = p;
    int error = OK;
    if (f->owner != th)
        error = DENIED;
    else if (!replace(f, th->pi_id, best ? best->pi_id : 0))
        error = AGAIN;
    else {
        /* 語の交換に成功してから旧所有者を外す。後続がいる間は0を公開しない。 */
        detach(f);
        propagate(th);
        if (best) {
            source_complete(best, best->wait.token, OK);
            attach(f, best);
            propagate(best);
        }
    }
    source_unlock(&g);
    return error;
}

void futex_owner_exit(struct thread *th)
{
    if (!th->owned)
        return;
    struct source_guard g;
    source_lock(&th->owned->domain->source, &g);
    while (th->owned) {
        struct futex *f = th->owned;
        /* 利用側が語を変更していても、終了Threadへの依存を残さない。 */
        replace(f, th->pi_id, 0);
        detach(f);
        wake_locked(f, UINT32_MAX, CLOSED);
    }
    propagate(th);
    source_unlock(&g);
}
