#include "entry_internal.h"

#ifdef __FRAMAC__
extern uint64_t irq_load(const uint64_t *, int);
extern bool irq_cas(uint64_t *, uint64_t *, uint64_t, bool, int, int);
extern void irq_store(uint64_t *, uint64_t, int);
extern void irq_mark(bool *, bool, int);
extern bool irq_take(bool *, bool, int);
#define __atomic_load_n irq_load
#define __atomic_compare_exchange_n irq_cas
#define __atomic_store_n irq_store
#define __atomic_exchange_n irq_take
#define mark irq_mark
#else
#define mark __atomic_store_n
#endif

/* 下位32ビットだけが件数。世代と一語で比較し、停止をまたいだ加算を拒否する。
 * 0は停止中。飽和後は通常のackで件数を戻さず、経路の再開を要求する。 */
#define OVERFLOW (UINT64_C(1) << 63)

/*@ requires 0 < old < 9223372036854775808;
    assigns \nothing;
    ensures (uint32_t)old < UINT32_MAX ==> \result == old + 1;
    ensures (uint32_t)old == UINT32_MAX ==> \result == old + 9223372036854775808;
*/
static uint64_t irq_increment(uint64_t old)
{
    return (uint32_t)old == UINT32_MAX ? old + OVERFLOW : old + 1;
}

/*@ assigns \nothing;
    ensures \result == INVALID <==> amount > count;
    ensures amount <= count ==> \result == count - amount;
*/
static int64_t irq_remaining(uint32_t count, uint64_t amount)
{
    return amount > count ? (int64_t)INVALID : (int64_t)(count - amount);
}

void device_raise(struct device_bus *bus, unsigned index)
{
    if (index >= bus->count)
        return;
    struct device_slot *s = bus->slots[index];
    uint64_t old = __atomic_load_n(&s->count, __ATOMIC_ACQUIRE);
    uint64_t generation = old >> 32;
    while (old && !(old & OVERFLOW) && (old >> 32) == generation) {
        uint64_t next = irq_increment(old);
        if (__atomic_compare_exchange_n(&s->count, &old, next, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            mark(&s->dirty, true, __ATOMIC_RELEASE);
            mark(&bus->pending, true, __ATOMIC_RELEASE);
            return;
        }
    }
}

int device_route(struct device_bus *bus, struct device *d, struct endpoint *e, uint64_t mask)
{
    struct device_slot *s = d->slot;
    if (d->endpoint)
        return BUSY;
    if (e->closed)
        return CLOSED;
    if (!bus->ops->drained(s))
        return AGAIN;
    if (s->generation == INT32_MAX || e->observers == UINT64_MAX)
        return LIMIT;
    /* 経路は監視として保持する。端点にIRQのFD自身が入っても強参照の環を作らない。
     * 古い割込みが残っている間は下位層が新しい経路を公開しない。 */
    ++e->observers;
    d->endpoint = e;
    d->mask = mask;
    __atomic_store_n(&s->count, (uint64_t)++s->generation << 32, __ATOMIC_RELEASE);
    int error = bus->ops->route(s, d->line);
    if (error) {
        __atomic_store_n(&s->count, 0, __ATOMIC_RELEASE);
        --e->observers;
        d->endpoint = NULL;
    }
    return error;
}

int64_t device_ack(struct device_bus *bus, struct device *d, uint64_t amount)
{
    struct device_slot *s = d->slot;
    uint64_t old = __atomic_load_n(&s->count, __ATOMIC_ACQUIRE);
    for (;;) {
        if (!old)
            return CLOSED;
        if (old & OVERFLOW)
            return LIMIT;
        int64_t left = irq_remaining((uint32_t)old, amount);
        if (left < 0 || !amount)
            return left;
        if (__atomic_compare_exchange_n(&s->count, &old, old - amount, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            /* レベル割込みはドライバが原因を除去するまで再配送させない。 */
            if (!left && d->line == PACHA_INTX && bus->ops->resume(s)) {
                mark(&s->held, true, __ATOMIC_RELEASE);
                return IO;
            }
            return left;
        }
    }
}

int device_pause(struct device_bus *bus, struct device *d)
{
    if (!d->endpoint)
        return OK;
    int error = bus->ops->mask(d->slot, d->line);
    __atomic_store_n(&d->slot->count, 0, __ATOMIC_RELEASE);
    if (error)
        d->slot->held = true;
    --d->endpoint->observers;
    d->endpoint = NULL;
    return error;
}

void device_disconnect(struct device_bus *bus, struct endpoint *e)
{
    if (!bus || (!e->observers && !e->peer->observers))
        return;
    for (unsigned i = 0; i < bus->count; ++i) {
        struct device *d = bus->slots[i]->irq;
        if (d && (d->endpoint == e || d->endpoint == e->peer))
            device_pause(bus, d);
    }
}

void device_deliver(struct device_bus *bus)
{
    if (!__atomic_exchange_n(&bus->pending, false, __ATOMIC_ACQUIRE))
        return;
    for (unsigned i = 0; i < bus->count; ++i) {
        struct device_slot *s = bus->slots[i];
        if (!__atomic_exchange_n(&s->dirty, false, __ATOMIC_ACQUIRE))
            continue;
        struct device *d = s->irq;
        uint64_t count = __atomic_load_n(&s->count, __ATOMIC_ACQUIRE);
        if (!d || !d->endpoint || !(uint32_t)count)
            continue;
        if ((count & OVERFLOW) && bus->ops->mask(s, d->line))
            s->held = true;
        if (ipc_notify(d->endpoint, d->mask) == CLOSED)
            device_pause(bus, d);
    }
}
