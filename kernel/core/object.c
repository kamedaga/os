#include "object.h"

#ifdef __FRAMAC__
/* WPで世代更新を検証するための宣言。原子操作は逐次モデルの外に置き、事後条件を仮定しない。 */
extern uint32_t __atomic_load_n(const uint32_t *, int);
extern bool __atomic_compare_exchange_n(uint32_t *, uint32_t *, uint32_t, bool, int, int);
#endif

_Static_assert(sizeof(struct object) == 16, "struct object must be 16 bytes");

int generation_next(uint64_t *counter)
{
    /* 世代を巻き戻すと、古い完了通知が再利用後のスロットに一致してしまう。 */
    if (*counter == UINT64_MAX)
        return LIMIT;
    ++*counter;
    return OK;
}

void object_init(struct object *o, enum object_type type, struct factory *owner)
{
    *o = (struct object){ .refs = 1, .type = type, .owner = owner };
}

bool object_dead(const struct object *o)
{
    return __atomic_load_n(&o->refs, __ATOMIC_ACQUIRE) == 0;
}

int object_get(struct object *o)
{
    /* 呼出側の保持参照で本体の公開は同期済み。ここでは参照数だけが競合する。 */
    uint32_t n = __atomic_load_n(&o->refs, __ATOMIC_RELAXED);
    for (;;) {
        if (!n)
            return CLOSED;
        if (n == UINT32_MAX)
            return LIMIT;
        if (__atomic_compare_exchange_n(&o->refs, &n, n + 1, true,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return OK;
    }
}

bool object_put(struct object *o)
{
    uint32_t n = __atomic_load_n(&o->refs, __ATOMIC_RELAXED);
    while (n) {
        /* 最後の返却者が、それ以前の返却に先行する書込みを観測できるようにする。 */
        if (__atomic_compare_exchange_n(&o->refs, &n, n - 1, true,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            return n == 1;
    }
    return false;
}

int object_publish(struct object_slot *slots, uint32_t count, uint32_t index,
                   struct object *o, struct object_id *id)
{
    if (index >= count || !o || object_dead(o))
        return INVALID;
    struct object_slot *slot = &slots[index];
    if (slot->object)
        return BUSY;
    int error = generation_next(&slot->generation);
    if (error)
        return error;
    slot->object = o;
    *id = (struct object_id){ index, slot->generation };
    return OK;
}

static bool matches(struct object_slot *slots, uint32_t count, struct object_id id)
{
    return id.index < count && slots[id.index].object &&
           slots[id.index].generation == id.generation;
}

int object_lookup(struct object_slot *slots, uint32_t count, struct object_id id,
                  enum object_type type, struct object **out)
{
    if (!matches(slots, count, id))
        return CLOSED;
    struct object *o = slots[id.index].object;
    if (o->type != type)
        return INVALID;
    int error = object_get(o);
    if (!error)
        *out = o;
    return error;
}

int object_unpublish(struct object_slot *slots, uint32_t count, struct object_id id)
{
    if (!matches(slots, count, id))
        return CLOSED;
    slots[id.index].object = NULL;
    return OK;
}
