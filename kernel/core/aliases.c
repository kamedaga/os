#include "vm_internal.h"

#ifdef __FRAMAC__
/* 逐次証明ではCPUの参加フラグを他の幅の原子読取りと区別する。 */
extern bool vm_active_load(const bool *, int);
#define __atomic_load_n vm_active_load
#endif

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
    return m->mappings && has_alias(&all, s->root, 3);
}

static int prepare_leaf(struct change *c, struct address_space *s, struct vm_entry *e)
{
    /* 元記録の固定は呼出元で検査済み。共有先のCPU写像を外しても
     * デバイスの物理アドレスは変わらない。私有化済みの葉は別物。 */
    if ((e->value & DETACHED) ? page_pinned(e->page) : page_cpu_pinned(e->page))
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
        if (vm_offset(e) < c->start) {
            if (e->value & DETACHED) {
                size_t keep = c->start - vm_offset(e);
                unsigned char *data = frame_data(s->pool->ram, e->page);
                page_zero(data + keep, PAGE_SIZE - keep);
            }
        } else {
            vm_forget_write(e);
            page_drop(s->pool->ram, e->page);
            e->page = NULL;
            e->value &= OFFSET_MASK | ACCESS_BITS | KEY_BITS;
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
    /* 私有化した葉も元の写像を保持する。写像がなければ退避対象もない。 */
    if (!m->mappings)
        return OK;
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

/* VM 編集権の下で、共有の WRITABLE と逆引きの寿命を一致させる。
 * mprotect で一時的に読取専用になっても、再許可で復活するので登録を残す。
 * 私有書込みは必ず DETACHED になり、共有元の再保護には関係しない。 */
int vm_allow_write(struct address_space *s, struct vm_table *table, unsigned index)
{
    struct vm_entry *e = vm_at(table, index);
    void *slot;
    int error = vm_slot(&s->pool->write_aliases, s->owner, &slot);
    if (error)
        return error;
    struct vm_write_alias *a = slot;
    a->space = s;
    a->table = table;
    a->index = index;
    a->next = e->page->writable;
    e->page->writable = a;
    e->value |= WRITABLE;
    return OK;
}

static struct vm_write_alias **find_write(struct vm_entry *e)
{
    if ((e->value & (WRITABLE | DETACHED)) != WRITABLE)
        return NULL;
    struct vm_write_alias **link = &e->page->writable;
    while (*link && vm_at((*link)->table, (*link)->index) != e)
        link = &(*link)->next;
    if (!*link)
        __builtin_trap();
    return link;
}

/* 葉の参照を落とす前に呼ぶ。最後の参照なら直後に表も実体も再利用され得る。 */
void vm_forget_write(struct vm_entry *e)
{
    struct vm_write_alias **link = find_write(e);
    if (!link)
        return;
    struct vm_write_alias *a = *link;
    *link = a->next;
    e->value &= ~(uint64_t)WRITABLE;
    vm_unslot(&a->space->pool->write_aliases, a);
}

void vm_move_write(struct vm_entry *from, struct vm_table *table, unsigned index)
{
    struct vm_write_alias **link = find_write(from);
    if (link) {
        (*link)->table = table;
        (*link)->index = index;
    }
}

/* 供給元と全共有先が同じ物理ページの一覧を使う。旧変換を保持する CPU が
 * あれば退避を先に完了させる。AGAIN では葉も一覧も変更せず、再試行で引き直す。 */
int vm_reprotect(struct frame *page)
{
    if (page->writers)
        return BUSY;
    for (struct vm_write_alias *a = page->writable; a; a = a->next) {
        struct address_space *s = a->space;
        bool synchronize = s->frozen;
        for (uint32_t i = 0; !synchronize && i < s->cpu_count; ++i)
            synchronize = __atomic_load_n(&s->cpus[i].active, __ATOMIC_ACQUIRE);
        if (synchronize) {
            int error = vm_freeze(s);
            if (error)
                return error;
        }
    }

    /* 編集権を離れるまで新規参加はない。対象の葉だけを公開し直す。 */
    while (page->writable) {
        struct vm_write_alias *a = page->writable;
        struct address_space *s = a->space;
        struct vm_table *table = a->table;
        unsigned index = a->index;
        vm_forget_write(vm_at(table, index));
        vm_publish(s, table, index);
        if (space_resume(s))
            __builtin_trap();
    }
    return OK;
}
