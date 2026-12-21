#include "fd.h"
#include "pages.h"
#include "channel_internal.h"

_Static_assert(sizeof(struct fd_entry) == 32, "struct fd_entry must be 32 bytes");

#define RESERVED (UINT32_C(1) << 31)

uint64_t fd_allowed(uint16_t type)
{
    const uint64_t common = R_DUP | R_TRANSFER | R_FLAGS | R_INSPECT | R_WAIT;
    switch (type) {
    case OBJ_FACTORY: return common | R_USE | R_DELEGATE | R_REVOKE;
    case OBJ_JOB:     return common | R_USE | R_DELEGATE | R_CONTROL;
    case OBJ_TASK:    return common | R_CONTROL | R_SPAWN | R_MAP | R_EXEC | R_SIGNAL;
    case OBJ_THREAD:  return common | R_CONTROL | R_CONTEXT | R_SCHEDULE | R_START | R_SIGNAL;
    case OBJ_MEMORY:  return common | R_READ | R_WRITE | R_MAP_EXEC | R_PAGER | R_SHARE | R_RESIZE | R_DISCARD | R_DMA;
    case OBJ_PAGER:   return common | R_BIND | R_RECV | R_SUPPLY | R_WRITEBACK;
    case OBJ_ENDPOINT: return common | R_SEND | R_RECV | R_CALL;
    case OBJ_PIPE_READ: return common | R_READ;
    case OBJ_PIPE_WRITE: return common | R_WRITE;
    case OBJ_EVENT: return common | R_READ | R_WRITE;
    case OBJ_TIMER: return common | R_READ | R_CONFIG;
    case OBJ_SUBSCRIPTION: return R_CONTROL | R_WAIT | R_CANCEL | R_INSPECT | R_FLAGS | R_DUP;
    case OBJ_DEVICE: return common | R_CONFIG | R_CLAIM | R_DMA | R_MAP | R_IRQ | R_READ | R_WRITE;
    case OBJ_LOG: return common | R_READ | R_WRITE;
    case OBJ_POWER: return common | R_CONTROL;
    default:          return 0;
    }
}

/*@ assigns \nothing;
    ensures \result != 0 <==> (requested & held) == requested;
*/
static bool subset(uint64_t held, uint64_t requested)
{
    return (requested & held) == requested;
}

int cap_create(struct object *o, uint64_t rights, struct capability *out)
{
    if (o->type == OBJ_REPLY || !subset(fd_allowed(o->type), rights))
        return DENIED;
    int error = object_get(o);
    if (error)
        return error;
    if (o->type == OBJ_FACTORY && (rights & (R_USE | R_DELEGATE)))
        error = factory_use((struct factory *)o);
    if (rights & R_START)
        error = thread_add_start((struct thread *)o);
    if (error) {
        object_put(o);
        return error;
    }
    /* 各ハンドルには取得済みの参照があるため、ハンドル数が先にあふれることはない。 */
    if (o->type == OBJ_TASK)
        ++((struct task *)o)->handles;
    if (o->type == OBJ_SUBSCRIPTION)
        subscription_handle(o, true);
    *out = (struct capability){ o, rights };
    return OK;
}

struct object *cap_drop(struct capability *cap)
{
    struct object *o = cap->object;
    if (!o)
        return NULL;
    /* 利用権の集計中に対象を回収させないため、保持参照は最後に返す。 */
    if (o->type == OBJ_REPLY) {
        /* 最終put直後から端点が同じ枠を再利用できる。回収用ポインタを外へ渡さない。 */
        ipc_abandon(o);
        *cap = (struct capability){0};
        object_put(o);
        return NULL;
    }
    if (o->type == OBJ_SUBSCRIPTION)
        subscription_handle(o, false);
    if (o->type == OBJ_FACTORY && (cap->rights & (R_USE | R_DELEGATE)))
        factory_unuse((struct factory *)o);
    if (cap->rights & R_START)
        thread_drop_start((struct thread *)o);
    if (o->type == OBJ_TASK) {
        struct task *task = (struct task *)o;
        /* ThreadのないTaskは自己FDだけでは起動できない。
         * 終了後のFD表の片付けには、生成時の参照を使う。 */
        --task->handles;
        if (task->state == LIVE && !task->count && !task->replacing &&
            task->handles == task->files.self_count)
            task_exit(task, CANCELLED);
    }
    *cap = (struct capability){0};
    return object_put(o) ? o : NULL;
}

int fd_grow(struct fd_table *t, struct factory *owner, struct fd_entry *slots,
            uint32_t count)
{
    if (!slots || slots == t->slots || count <= t->count || count > INT32_MAX ||
        (t->self && t->self->owner != owner) || (t->count && t->storage.owner != owner))
        return INVALID;

    struct charge extra = {0};
    struct charge *ticket = t->count ? &extra : &t->storage;
    struct budget delta = { .bytes = (uint64_t)(count - t->count) * sizeof *slots };
    int error = charge_reserve(owner, delta, ticket);
    if (error)
        return error;
    for (uint32_t i = 0; i < count; ++i)
        slots[i] = i < t->count ? t->slots[i] : (struct fd_entry){0};

    error = charge_commit(ticket);
    if (!error && ticket == &extra)
        error = charge_merge(&t->storage, ticket);
    if (error) {
        struct factory *last;
        charge_release(ticket, false, &last);
        return error;
    }
    t->slots = slots;
    t->count = count;
    return OK;
}

int fd_destroy(struct fd_table *t, struct factory **last)
{
    if (t->subscriptions || t->watch_count)
        return BUSY;
    for (uint32_t i = 0; i < t->count; ++i)
        if (t->slots[i].cap.object || t->slots[i].flags == RESERVED)
            return BUSY;
    if (!t->count)
        return INVALID;
    int error = charge_release(&t->storage, false, last);
    if (!error) {
        struct frame *f = t->backing;
        *t = (struct fd_table){0};
        if (f && buddy_return(f->pool, f, f->order))
            __builtin_trap();
    }
    return error;
}

static const struct fd_entry *entry(const struct fd_table *t, uint32_t n)
{
    return n < t->count && t->slots[n].cap.object ? &t->slots[n] : NULL;
}

int fd_find(const struct fd_table *t, uint32_t minimum, uint32_t *number)
{
    for (uint32_t i = minimum; i < t->count; ++i) {
        if (!entry(t, i) && t->slots[i].flags != RESERVED && t->slots[i].generation != UINT64_MAX) {
            *number = i;
            return OK;
        }
    }
    return LIMIT;
}

static void invalidate(struct fd_table *t, uint32_t n)
{
    /* 世代更新と取消を表の同じ排他区間で行い、古い通知が途中で完了権を取るのを防ぐ。 */
    if (t->watch_count)
        watch_invalidate(t, n);
    for (struct subscription *s = t->subscriptions; s; s = s->next) {
        if (!s->waiter)
            continue;
        for (uint32_t i = 0; i < s->count; ++i) {
            if (s->keys[i].number == n) {
                wait_cancel(s);
                break;
            }
        }
    }
}

static int bind(struct fd_table *t, uint32_t n, struct capability *cap,
                uint32_t flags, struct capability *old)
{
    if (n >= t->count || !cap->object || (flags & ~(CLOEXEC | NO_INHERIT)))
        return INVALID;
    struct fd_entry *dest = &t->slots[n];
    if (dest->flags == RESERVED || (!old && dest->cap.object))
        return BUSY;
    int error = generation_next(&dest->generation);
    if (error)
        return error;
    if (dest->cap.object)
        invalidate(t, n);
    if (old)
        *old = dest->cap;
    if (t->self && dest->cap.object == t->self)
        --t->self_count;
    if (cap->object == t->self)
        ++t->self_count;
    dest->cap = *cap;
    dest->flags = flags;
    *cap = (struct capability){0};
    return OK;
}

int fd_reserve(struct fd_table *t, uint32_t *numbers, uint32_t count)
{
    uint32_t minimum = 0;
    for (uint32_t i = 0; i < count; ++i) {
        int error = fd_find(t, minimum, &numbers[i]);
        if (error) {
            fd_unreserve(t, numbers, i);
            return error;
        }
        t->slots[numbers[i]].flags = RESERVED;
        minimum = numbers[i] + 1;
    }
    return OK;
}

void fd_unreserve(struct fd_table *t, const uint32_t *numbers, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t n = numbers[i];
        if (n >= t->count || t->slots[n].flags != RESERVED)
            __builtin_trap();
        t->slots[n].flags = 0;
    }
}

void fd_publish(struct fd_table *t, uint32_t n, struct capability *cap, uint32_t flags)
{
    /* 予約時点で世代と空きを検査済み。公開は表の同じ排他区間で全件を終える。 */
    fd_unreserve(t, &n, 1);
    if (bind(t, n, cap, flags, NULL) != OK)
        __builtin_trap();
}

int fd_install(struct fd_table *t, uint32_t n, struct capability *cap, uint32_t flags)
{
    return bind(t, n, cap, flags, NULL);
}

int fd_acquire(const struct fd_table *t, uint32_t n, enum object_type type,
               uint64_t rights, struct object **borrow)
{
    const struct fd_entry *e = entry(t, n);
    if (!e || e->cap.object->type != type)
        return BAD_FD;
    if (!subset(e->cap.rights, rights))
        return DENIED;
    int error = object_get(e->cap.object);
    if (!error)
        *borrow = e->cap.object;
    return error;
}

static int copy_cap(const struct fd_table *t, uint32_t n, uint64_t required,
                    uint64_t rights, struct capability *out)
{
    const struct fd_entry *e = entry(t, n);
    if (!e)
        return BAD_FD;
    if (!subset(e->cap.rights, required | rights))
        return DENIED;
    return cap_create(e->cap.object, rights, out);
}

int fd_transfer(const struct fd_table *t, uint32_t n, uint64_t rights,
                struct capability *out)
{
    return copy_cap(t, n, R_TRANSFER, rights, out);
}

int fd_replace(struct fd_table *t, uint32_t src, uint32_t dest, uint64_t rights,
               uint32_t flags, struct capability *old)
{
    /* 自己置換でも先に参照を取得する。失敗時は世代と既存の購読を両方とも維持する。 */
    struct capability next;
    int error = copy_cap(t, src, R_DUP, rights, &next);
    if (error)
        return error;
    error = bind(t, dest, &next, flags, old);
    if (error)
        cap_drop(&next);
    return error;
}

int fd_dup(struct fd_table *t, uint32_t src, uint32_t minimum, uint64_t rights,
           uint32_t flags, uint32_t *number)
{
    uint32_t dest;
    int error = fd_find(t, minimum, &dest);
    if (error)
        return error;
    error = fd_replace(t, src, dest, rights, flags, NULL);
    if (!error)
        *number = dest;
    return error;
}

int fd_close(struct fd_table *t, uint32_t n, struct capability *old)
{
    if (!entry(t, n))
        return BAD_FD;
    invalidate(t, n);
    *old = t->slots[n].cap;
    if (old->object == t->self)
        --t->self_count;
    /* 空きスロットには通知できない。世代上限に達した番号は再利用しない。 */
    t->slots[n].cap = (struct capability){0};
    t->slots[n].flags = 0;
    return OK;
}

int fd_flags(struct fd_table *t, uint32_t n, uint32_t mask, uint32_t value)
{
    const struct fd_entry *e = entry(t, n);
    if (!e)
        return BAD_FD;
    if (!(e->cap.rights & R_FLAGS))
        return DENIED;
    if ((mask & ~(CLOEXEC | NO_INHERIT)) || (value & ~mask))
        return INVALID;
    t->slots[n].flags = (e->flags & ~mask) | value;
    return OK;
}

int fd_inherit(const struct fd_table *src, struct fd_table *dst,
               struct object *parent, struct object *child)
{
    if (src == dst || dst->count < src->count || src->self != parent || dst->self != child)
        return INVALID;
    for (uint32_t i = 0; i < dst->count; ++i)
        if (dst->slots[i].generation)
            return BUSY;
    for (uint32_t i = 0; i < src->count; ++i) {
        const struct fd_entry *e = entry(src, i);
        if (!e || (e->flags & NO_INHERIT) || e->cap.object->type == OBJ_REPLY || e->cap.object->type == OBJ_SUBSCRIPTION)
            continue;
        struct object *o = e->cap.object == parent ? child : e->cap.object;
        int error = cap_create(o, e->cap.rights, &dst->slots[i].cap);
        if (error) {
            /* 公開前の子には観測者がいない。複製元と生成者がそれぞれ元の対象と子を保持しているため、
             * 巻戻しで最後の参照を失うことはない。 */
            dst->self_count = 0;
            for (uint32_t j = 0; j < i; ++j) {
                cap_drop(&dst->slots[j].cap);
                dst->slots[j] = (struct fd_entry){0};
            }
            return error;
        }
        if (o == child)
            ++dst->self_count;
        dst->slots[i].flags = e->flags;
        dst->slots[i].generation = 1;
    }
    return OK;
}

int fd_watch(const struct fd_table *t, uint32_t n, struct fd_key *key)
{
    const struct fd_entry *e = entry(t, n);
    if (!e)
        return BAD_FD;
    if (!(e->cap.rights & R_WAIT))
        return DENIED;
    *key = (struct fd_key){ t, n, e->generation };
    return OK;
}

bool fd_current(const struct fd_table *t, struct fd_key key)
{
    const struct fd_entry *e = entry(t, key.number);
    return t == key.table && e && e->generation == key.generation;
}
