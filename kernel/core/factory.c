#include "factory.h"

bool budget_fits(uint64_t limit, uint64_t used, uint64_t pending,
                 uint64_t delegated, uint64_t amount)
{
    return used <= limit && pending <= limit - used &&
           delegated <= limit - used - pending &&
           amount <= limit - used - pending - delegated;
}

static bool fits(const struct factory *f, struct budget add)
{
    return budget_fits(f->limit.bytes, f->used.bytes, f->pending.bytes,
                       f->delegated.bytes, add.bytes) &&
           budget_fits(f->limit.pages, f->used.pages, f->pending.pages,
                       f->delegated.pages, add.pages);
}

/*@ requires \valid(total);
    requires total->bytes + amount.bytes <= UINT64_MAX;
    requires total->pages + amount.pages <= UINT64_MAX;
    assigns *total;
    ensures total->bytes == \old(total->bytes) + amount.bytes;
    ensures total->pages == \old(total->pages) + amount.pages;
*/
static void add(struct budget *total, struct budget amount)
{
    total->bytes += amount.bytes;
    total->pages += amount.pages;
}

/*@ requires \valid(total);
    requires amount.bytes <= total->bytes && amount.pages <= total->pages;
    assigns *total;
    ensures total->bytes == \old(total->bytes) - amount.bytes;
    ensures total->pages == \old(total->pages) - amount.pages;
*/
static void subtract(struct budget *total, struct budget amount)
{
    total->bytes -= amount.bytes;
    total->pages -= amount.pages;
}

static void update_drain(struct factory *f)
{
    if (f->state == CLOSING && !f->first_child &&
        !f->used.bytes && !f->used.pages && !f->pending.bytes && !f->pending.pages)
        f->state = DRAINED;
}

void factory_root(struct factory *f, struct budget limit)
{
    *f = (struct factory){ .limit = limit, .users = 1 };
    object_init(&f->object, OBJ_FACTORY, NULL);
}

int factory_derive(struct factory *parent, struct budget limit, struct factory *child)
{
    if (parent == child)
        return INVALID;
    if (parent->state != ACTIVE)
        return CLOSED;
    if (limit.bytes > UINT64_MAX - sizeof *child ||
        !fits(parent, (struct budget){limit.bytes + sizeof *child, limit.pages}))
        return QUOTA;
    int error = object_get(&parent->object);
    if (error)
        return error;

    /* 子の予算がゼロでも、子の管理領域は親が負担する。 */
    parent->used.bytes += sizeof *child;
    add(&parent->delegated, limit);
    *child = (struct factory){ .limit = limit, .users = 1,
                              .sibling = parent->first_child };
    object_init(&child->object, OBJ_FACTORY, parent);
    parent->first_child = child;
    return OK;
}

void factory_revoke(struct factory *root)
{
    /* 委譲の深さは呼出元が決める。カーネルスタックを使い切らないよう親リンクで戻る。 */
    struct factory *f = root;
    for (;;) {
        if (f->state == ACTIVE)
            f->state = CLOSING;
        if (f->first_child) {
            f = f->first_child;
            continue;
        }
        update_drain(f);
        while (f != root && !f->sibling)
            f = f->object.owner;
        if (f == root)
            return;
        f = f->sibling;
    }
}

int factory_use(struct factory *f)
{
    if (f->state != ACTIVE)
        return CLOSED;
    if (f->users == UINT32_MAX)
        return LIMIT;
    ++f->users;
    return OK;
}

void factory_unuse(struct factory *f)
{
    if (f->users && --f->users == 0 && f->object.owner)
        factory_revoke(f);
}

int factory_reap(struct factory *child, struct factory **last)
{
    struct factory *parent = child->object.owner;
    if (!parent)
        return INVALID;
    if (child->state != DRAINED || child->users || !object_dead(&child->object))
        return BUSY;
    struct factory **link = &parent->first_child;
    while (*link && *link != child)
        link = &(*link)->sibling;
    if (!*link)
        return INVALID;
    *link = child->sibling;
    child->object.owner = NULL;
    parent->used.bytes -= sizeof *child;
    subtract(&parent->delegated, child->limit);
    update_drain(parent);
    *last = object_put(&parent->object) ? parent : NULL;
    return OK;
}

int charge_reserve(struct factory *f, struct budget amount, struct charge *c)
{
    if (c->state != EMPTY || (!amount.bytes && !amount.pages))
        return INVALID;
    if (f->state != ACTIVE)
        return CLOSED;
    if (!fits(f, amount))
        return QUOTA;
    int error = object_get(&f->object);
    if (error)
        return error;
    add(&f->pending, amount);
    *c = (struct charge){ f, amount, PENDING, c };
    return OK;
}

/*@ requires \valid(c);
    requires c->identity == c && c->state == PENDING;
    requires \valid(c->owner) && \separated(c, c->owner);
    requires c->amount.bytes <= c->owner->pending.bytes;
    requires c->amount.pages <= c->owner->pending.pages;
    requires c->owner->pending.bytes + c->owner->used.bytes <= UINT64_MAX;
    requires c->owner->pending.pages + c->owner->used.pages <= UINT64_MAX;
    assigns c->state, c->owner->pending, c->owner->used;
    ensures \result == OK <==> c->owner->state == ACTIVE;
    ensures \result == OK ==> c->state == CHARGED;
    ensures \result == OK ==> c->owner->used.bytes == \old(c->owner->used.bytes) + c->amount.bytes;
    ensures \result == OK ==> c->owner->used.pages == \old(c->owner->used.pages) + c->amount.pages;
    ensures \result != OK ==> c->state == PENDING && c->owner->used.bytes == \old(c->owner->used.bytes)
                                             && c->owner->used.pages == \old(c->owner->used.pages);
    ensures c->owner->pending.bytes + c->owner->used.bytes ==
            \old(c->owner->pending.bytes) + \old(c->owner->used.bytes);
    ensures c->owner->pending.pages + c->owner->used.pages ==
            \old(c->owner->pending.pages) + \old(c->owner->used.pages);
*/
int charge_commit(struct charge *c)
{
    if (c->identity != c || c->state != PENDING)
        return INVALID;
    struct factory *f = c->owner;
    if (f->state != ACTIVE)
        return CLOSED;
    subtract(&f->pending, c->amount);
    add(&f->used, c->amount);
    c->state = CHARGED;
    return OK;
}

int charge_publish(struct charge *pending, struct charge *destination)
{
    if (destination->state != EMPTY)
        return BUSY;
    int error = charge_commit(pending);
    if (error)
        return error;
    *destination = *pending;
    destination->identity = destination;
    *pending = (struct charge){0};
    return OK;
}

int charge_merge(struct charge *base, struct charge *extra)
{
    if (base == extra || base->identity != base || extra->identity != extra ||
        base->state != CHARGED || extra->state != CHARGED || base->owner != extra->owner)
        return INVALID;

    /* 両方ともusedに含まれているため合計は上限内。課金額を変えずに保持参照を一本にする。 */
    add(&base->amount, extra->amount);
    *extra = (struct charge){0};
    object_put(&base->owner->object);
    return OK;
}

int charge_hold(struct charge *c)
{
    if (c->identity != c || c->state != CHARGED)
        return INVALID;
    c->state = HELD;
    return OK;
}

int charge_release(struct charge *c, bool completed, struct factory **last)
{
    if (c->identity != c || c->state == EMPTY)
        return INVALID;
    if (c->state == HELD && !completed)
        return BUSY;
    struct factory *f = c->owner;
    subtract(c->state == PENDING ? &f->pending : &f->used, c->amount);
    *c = (struct charge){0};
    update_drain(f);
    *last = object_put(&f->object) ? f : NULL;
    return OK;
}
