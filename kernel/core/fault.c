#include "vm_internal.h"

/* 親の CPU が退去し、VM の編集権を保持している間だけ呼ぶ。
 * futex などが書込み用に固定した私有ページは親の物理番地を変えられない。
 * 子にだけ独立した実体を用意し、失敗時の解放は通常の表の巻戻しに任せる。 */
static int clone_leaf(struct address_space *child, struct vm_entry *to,
                      const struct vm_entry *from)
{
    if (from->map->mmio)
        return DENIED;

    struct vm_entry entry = *from;
    if (entry.page && entry.map->private && entry.page->writers) {
        /* 共有 Memory に属する実体は別空間や装置から変更され得る。 */
        if (!(entry.value & DETACHED))
            return BUSY;
        struct buddy *ram = child->pool->ram;
        int error = page_new(ram, child->owner, &entry.page);
        if (error)
            return error;
        page_copy(frame_data(ram, entry.page), frame_data(ram, from->page), PAGE_SIZE);
    } else if (entry.page) {
        int error = page_ref(entry.page);
        if (error)
            return error;
    }

    ++entry.map->refs;
    *to = entry;
    return OK;
}

static int clone_table(struct address_space *child, struct vm_table *dest,
                       struct vm_table *src, unsigned level)
{
    unsigned slots = vm_slots(level);
    for (unsigned i = 0; i < slots; ++i) {
        const struct vm_entry *from = vm_at(src, i);
        if (!(from->value & BRANCH) && !from->map)
            continue;
        struct vm_entry *to = vm_at(dest, i);
        if (from->value & BRANCH) {
            int error = vm_table_new(child, &to->child);
            if (error)
                return error;
            to->value = BRANCH;
            error = clone_table(child, to->child, from->child, level - 1);
            if (error)
                return error;
        } else {
            int error = clone_leaf(child, to, from);
            if (!error && (to->value & (WRITABLE | DETACHED)) == WRITABLE) {
                /* 失敗時の撤去が親の登録を外さないよう、子の登録後にだけ許可する。 */
                to->value &= ~(uint64_t)WRITABLE;
                error = vm_allow_write(child, dest, i);
            }
            if (error)
                return error;
        }
    }
    return OK;
}

/* 全予約が成功してから親子の保護を一緒に確定する。親は退避済みで子は
 * 未実行。両者の論理配置は同一なので、未実体化の予約もそのまま引き継ぐ。 */
static void publish_clone(struct address_space *parent, struct address_space *child,
                          struct vm_table *src, struct vm_table *dest, unsigned level)
{
    if (!level)
        page_copy(dest->mapped, src->mapped, sizeof dest->mapped);
    unsigned slots = vm_slots(level);
    for (unsigned i = 0; i < slots; ++i) {
        struct vm_entry *from = vm_at(src, i);
        if (from->value & BRANCH) {
            publish_clone(parent, child, from->child, vm_at(dest, i)->child, level - 1);
        } else if (from->page) {
            /* 書込み固定中のページは子に独立した実体を確保済み。 */
            if (from->map->private && !from->page->writers && !(from->value & COW)) {
                from->value |= COW;
                vm_at(dest, i)->value |= COW;
                vm_publish(parent, src, i);
            }
        } else {
            continue;
        }
        vm_publish(child, dest, i);
    }
}

int space_clone(struct address_space *parent, struct address_space *child)
{
    if (parent == child || child->task || child->pool != parent->pool || child->frozen)
        return INVALID;
    for (uint32_t i = 0; i < child->cpu_count; ++i)
        if (child->cpus[i].active)
            return BUSY;
    for (unsigned i = 0; i < 256; ++i)
        if (vm_at(child->root, i)->value || vm_at(child->root, i)->map)
            return BUSY;
    int error = vm_freeze(parent);
    if (error)
        return error;
    error = clone_table(child, child->root, parent->root, 3);
    if (error) {
        for (unsigned i = 0; i < 256; ++i)
            vm_clear_entry(child, vm_at(child->root, i));
    } else {
        publish_clone(parent, child, parent->root, child->root, 3);
    }
    /* 子の割当て失敗時も、退避で外した親の最上位だけを復元する。 */
    if (space_resume(parent))
        __builtin_trap();
    return error;
}

static int fault_page(struct address_space *s, struct vm_table *table, unsigned index,
                      unsigned access, uint64_t *request)
{
    struct vm_entry *e = vm_at(table, index);
    if (e->map->mmio) {
        /* pageはNULLのままにし、user copy・pin・COWで装置を読み書きさせない。 */
        e->value |= MMIO_LEAF;
        return OK;
    }
    struct shared_memory *m = e->map->memory;
    uint64_t offset = vm_offset(e);
    bool write = (access & VM_WRITE) != 0;
    bool private = e->map->private;
    if (m && offset >= m->size)
        return FAULT;

    struct memory_record *record = NULL;
    if (m && !(e->value & DETACHED)) {
        int error = memory_fault(m, offset, &record, request);
        if (error)
            return error;
    }

    if (private && (!m || write)) {
        /* 共有元の最後の参照であっても元ページへ直接書き込んではならない。 */
        if (e->page && (e->value & DETACHED) && e->page->refs == 1) {
            e->value = (e->value & ~(uint64_t)COW) | WRITABLE;
            return OK;
        }
        struct frame *source = e->page ? e->page : (record ? record->page : NULL);
        if (source && source->writers)
            return BUSY;
        struct frame *copy;
        struct buddy *ram = s->pool->ram;
        int error = page_new(ram, s->owner, &copy);
        if (error)
            return error;
        if (source)
            page_copy(frame_data(ram, copy), frame_data(ram, source), PAGE_SIZE);
        if (e->page)
            page_drop(ram, e->page);
        e->page = copy;
        e->value = (e->value & ~(uint64_t)COW) | DETACHED | WRITABLE;
    } else if (record) {
        bool added = !e->page;
        if (added) {
            int error = page_ref(record->page);
            if (error)
                return error;
            e->page = record->page;
        }
        if (write) {
            int error = vm_allow_write(s, table, index);
            if (error) {
                if (added) {
                    page_drop(s->pool->ram, e->page);
                    e->page = NULL;
                }
                return error;
            }
            /* 書込み可能な変換を渡す前に、同じ実体を読む全Pagerに記録する。 */
            record->dirty = true;
            for (struct memory_record *r = record->page->shares; r; r = r->next_share)
                r->dirty = true;
        }
    }
    return OK;
}

static int fault_path(struct address_space *s, struct vm_table *table, unsigned level,
                      uint64_t va, unsigned access, uint64_t *request)
{
    unsigned i = vm_index_at(va, level);
    struct vm_entry *e = vm_at(table, i);
    int error;
    if (!level) {
        error = fault_page(s, table, i, access, request);
    } else {
        bool expanded = !(e->value & BRANCH);
        if (expanded) {
            error = vm_split(s, e, level);
            if (error)
                return error;
        }
        error = fault_path(s, e->child, level - 1, va, access, request);
        if (error && expanded)
            vm_collapse(s, e, level);
    }
    if (!error)
        vm_publish(s, table, i);
    return error;
}

int space_fault(struct address_space *s, uint64_t va, unsigned access, uint64_t *request)
{
    *request = 0;
    if (va >= USER_END || !access || (access & ~ACCESS_BITS))
        return INVALID;
    uint64_t span;
    struct vm_entry *e = vm_lookup(s, va, &span);
    if (!e->map)
        return FAULT;
    if ((e->value & access) != access)
        return DENIED;
    if (s->frozen && !x86_synced(s->cpus, s->cpu_count, s->epoch))
        return AGAIN;
    if (e->page && (!(access & VM_WRITE) || ((e->value & WRITABLE) && !(e->value & COW))))
        return space_resume(s);

    /* 欠落ページの初回設置には旧変換がない。既存の読取ページを差し替えるときだけ
     * 退避を要求する。再試行時はVAから引き直し、古い葉のポインタを使わない。 */
    if (e->page) {
        int error = vm_freeze(s);
        if (error)
            return error;
    }
    int error = fault_path(s, s->root, 3, va, access, request);
    if (s->frozen)
        space_resume(s);
    return error;
}

int space_pin(struct address_space *s, uint64_t va, bool write, struct page_pin *pin)
{
    if (s->frozen || pin->identity)
        return BUSY;
    if (va >= USER_END)
        return INVALID;
    uint64_t span;
    struct vm_entry *e = vm_lookup(s, va, &span);
    if (!e->page || !(e->value & VM_READ))
        return FAULT;
    if (write && (!(e->value & VM_WRITE) || !(e->value & WRITABLE) || (e->value & COW)))
        return DENIED;
    return page_pin(e->page, write, pin);
}

/* Taskの排他内で、参照数の更新やページ表変更を他空間と調停せずに
 * 固定できる範囲か調べる。実際の入出力は通常のuser_pinで再検査する。 */
bool space_local(const struct address_space *s, uint64_t va, uint64_t bytes, bool write)
{
    if (!bytes)
        return true;
    if (s->frozen || va >= USER_END || bytes > USER_END - va || bytes > PACHA_IO_BYTES)
        return false;
    for (uint64_t at = page_base(va); at < va + bytes; at += PAGE_SIZE) {
        uint64_t span;
        const struct vm_entry *e = vm_lookup(s, at, &span);
        /* 私有写像でも共有元を参照する間は編集側へ戻す。書込みで切り離した
         * 後は匿名ページと同様、複製先との共有がないことも確認する。 */
        if (!e->page || !e->map || (e->map->memory && !(e->value & DETACHED)) ||
            e->page->refs != 1 ||
            (write && (!(e->value & WRITABLE) || (e->value & COW))))
            return false;
    }
    return true;
}

bool space_replaces(const struct address_space *s, uint64_t va, uint64_t bytes)
{
    if (!bytes || va >= USER_END || bytes > USER_END - va)
        return false;
    /* 出力容量は実際の書込みより大きく指定できる。入口の固定上限を越えて
     * ページ表を走査しない。未配置の葉には撤去する変換がない。 */
    if (bytes > PACHA_IO_BYTES)
        bytes = PACHA_IO_BYTES;
    for (uint64_t at = page_base(va); at < va + bytes; at += PAGE_SIZE) {
        uint64_t span;
        const struct vm_entry *e = vm_lookup(s, at, &span);
        if (e->page && (e->value & VM_WRITE) && (!(e->value & WRITABLE) || (e->value & COW)))
            return true;
    }
    return false;
}
