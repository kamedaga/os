#include "vm_internal.h"

/* 更新先の空間だけを止める。確認中は新しい写像を公開せず、再試行時には
 * 対象の一覧を取り直す。走査の深さはページ表の4段が上限。 */
struct change {
    struct shared_memory *memory;
    uint64_t start, end;
    enum alias_op op;
    struct frame *copies;
};

static bool affected(const struct change *c, const struct vm_entry *e)
{
    if (!e->page)
        return false;
    /* 元ページや兄弟の共有先に書込み可能な別名を残すと、書戻し後の更新が
     * faultを経由せず、次のdirty収集から漏れる。 */
    if (c->op == WRITEBACK && !(e->value & DETACHED)) {
        for (struct memory_record *r = e->page->shares; r; r = r->next_share) {
            if ((r->destination == c->memory && c->start <= r->offset && r->offset < c->end) ||
                (r->origin == c->memory && c->start <= r->origin_offset && r->origin_offset < c->end))
                return true;
        }
    }
    if (e->map->memory != c->memory)
        return false;
    if (c->op != TRUNCATE && (e->value & DETACHED))
        return false;
    return vm_offset(e) >= page_base(c->start) && vm_offset(e) < c->end;
}

static bool has_alias(const struct change *c, struct vm_table *t, unsigned level)
{
    unsigned count = level == 3 ? 256 : 512;
    for (unsigned i = 0; i < count; ++i) {
        struct vm_entry *e = vm_at(t, i);
        if (e->value & BRANCH) {
            if (has_alias(c, e->child, level - 1))
                return true;
        } else if (affected(c, e)) {
            return true;
        }
    }
    return false;
}

bool space_aliases(struct address_space *s, struct shared_memory *m)
{
    /* 長さ変更では私有化済みの末尾も対象。ページのない予約だけなら
     * CPUに保持された旧変換はない。 */
    const struct change all = {.memory = m, .end = USER_END, .op = TRUNCATE};
    return has_alias(&all, s->root, 3);
}

static int prepare_leaf(struct change *c, struct address_space *s, struct vm_entry *e)
{
    if (c->op == WRITEBACK)
        return e->page->writers ? BUSY : OK;
    if (page_pinned(e->page))
        return BUSY;
    if (vm_offset(e) >= c->start || !(e->value & DETACHED) || e->page->refs == 1)
        return OK;

    /* fork後の私有末尾をその場で消すと、他の所有者の内容まで変わる。
     * 全空間の確保が成功して初めてコピーへ切り替える。 */
    struct frame *copy;
    int error = page_new(s->pool->ram, s->owner, &copy);
    if (error)
        return error;
    page_copy(frame_data(s->pool->ram, copy), frame_data(s->pool->ram, e->page),
              c->start - vm_offset(e));
    copy->target = e;
    copy->staged = c->copies;
    c->copies = copy;
    return OK;
}

static int visit(struct change *c, struct address_space *s, struct vm_table *t,
                 unsigned level, bool commit)
{
    unsigned count = level == 3 ? 256 : 512;
    for (unsigned i = 0; i < count; ++i) {
        struct vm_entry *e = vm_at(t, i);
        if (e->value & BRANCH) {
            int error = visit(c, s, e->child, level - 1, commit);
            if (error)
                return error;
            continue;
        }
        if (!affected(c, e))
            continue;
        if (!commit) {
            int error = prepare_leaf(c, s, e);
            if (error)
                return error;
            continue;
        }
        if (c->op == WRITEBACK) {
            e->value &= ~(uint64_t)WRITABLE;
        } else if (vm_offset(e) < c->start) {
            if (e->value & DETACHED) {
                size_t keep = c->start - vm_offset(e);
                unsigned char *data = frame_data(s->pool->ram, e->page);
                page_zero(data + keep, PAGE_SIZE - keep);
            }
        } else {
            page_drop(s->pool->ram, e->page);
            e->page = NULL;
            e->value &= OFFSET_MASK | ACCESS_BITS;
        }
    }
    return OK;
}

static void finish_copies(struct change *c, bool commit)
{
    struct buddy *ram = c->memory->pool->ram;
    while (c->copies) {
        struct frame *copy = c->copies;
        struct vm_entry *e = copy->target;
        c->copies = copy->staged;
        copy->target = NULL;
        copy->staged = NULL;
        if (commit) {
            page_drop(ram, e->page);
            e->page = copy;
        } else {
            page_drop(ram, copy);
        }
    }
}

int vm_aliases(struct shared_memory *m, uint64_t start, uint64_t end, enum alias_op op)
{
    struct change c = { m, start, end, op, NULL };
    struct address_space *spaces = m->pool->spaces;
    int error = OK;
    for (struct address_space *s = spaces; s; s = s->next) {
        if (!has_alias(&c, s->root, 3))
            continue;
        int status = vm_freeze(s);
        if (status && (status != AGAIN || !error))
            error = status;
    }
    if (error)
        return error;

    for (struct address_space *s = spaces; s && !error; s = s->next)
        if (s->frozen)
            error = visit(&c, s, s->root, 3, false);
    finish_copies(&c, !error);
    if (!error && op == TRUNCATE && start % PAGE_SIZE) {
        struct memory_record *tail = memory_find(m, page_base(start));
        if (tail) {
            unsigned char *data = frame_data(m->pool->ram, tail->page);
            page_zero(data + start % PAGE_SIZE, PAGE_SIZE - start % PAGE_SIZE);
        }
    }
    for (struct address_space *s = spaces; s; s = s->next) {
        if (s->frozen && has_alias(&c, s->root, 3)) {
            if (!error)
                visit(&c, s, s->root, 3, true);
            vm_finish_edit(s);
        }
    }
    return error;
}
