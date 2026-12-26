#include "vm_internal.h"
#include "device.h"

struct vm_entry *vm_at(struct vm_table *table, unsigned i)
{
    unsigned block = i / VM_PER_PAGE;
    unsigned slot = i % VM_PER_PAGE;
    return block == VM_BLOCKS ? &table->tail[slot] : &table->blocks[block][slot];
}

unsigned vm_slots(unsigned level)
{
    return level == 3 ? 256 : 512;
}

/*@ logic integer vm_width(integer level) =
        level == 0 ? 4096 : level == 1 ? 2097152 :
        level == 2 ? 1073741824 : 549755813888;
*/
/*@ requires level <= 3;
    assigns \nothing;
    ensures level == 0 ==> \result == vm_width(0);
    ensures level == 1 ==> \result == vm_width(1);
    ensures level == 2 ==> \result == vm_width(2);
    ensures level == 3 ==> \result == vm_width(3);
*/
static uint64_t width(unsigned level)
{
    return UINT64_C(4096) << (9 * level);
}

/*@ requires level <= 3;
    assigns \nothing;
    ensures \result < 512;
    ensures \result == ((va / vm_width(level)) & 511);
    ensures va < USER_END && level == 3 ==> \result < 256;
*/
unsigned vm_index_at(uint64_t va, unsigned level)
{
    return (unsigned)((va / width(level)) & 511);
}

/*@ assigns \nothing;
    ensures \result != 0 <==>
        (va < USER_END && bytes > 0 && va + bytes <= USER_END &&
         va % 4096 == 0 && bytes % 4096 == 0);
*/
static bool valid_range(uint64_t va, uint64_t bytes)
{
    return va < USER_END && bytes && bytes <= USER_END - va &&
           va % PAGE_SIZE == 0 && bytes % PAGE_SIZE == 0;
}

static bool valid_protection(unsigned prot)
{
    return !prot || ((prot & VM_READ) && !(prot & ~ACCESS_BITS));
}

static uint64_t physical(const struct address_space *s, const void *p)
{
    struct buddy *ram = s->pool->ram;
    return frame_phys(ram, frame_at(ram, p));
}

uint64_t space_root(const struct address_space *s)
{
    return physical(s, s->root->hardware);
}

int space_enter(struct address_space *s, uint32_t cpu)
{
    if (cpu >= s->cpu_count)
        return INVALID;
    if (s->frozen)
        return AGAIN;
    return x86_activate(&s->cpus[cpu], space_root(s), s->epoch);
}

int space_leave(struct address_space *s, uint32_t cpu, uint64_t replacement)
{
    if (cpu >= s->cpu_count || replacement == space_root(s))
        return INVALID;
    return x86_deactivate(&s->cpus[cpu], replacement);
}

int space_ack(struct address_space *s, uint32_t cpu, uint64_t epoch)
{
    if (cpu >= s->cpu_count || !s->frozen)
        return CANCELLED;
    return x86_ack(&s->cpus[cpu], space_root(s), s->epoch, epoch);
}

/* 最上位の枝だけが CPU から下位表への入口になる。退避中も論理表と
 * 索引を残し、同期完了後は編集で増減した枝を含めて復元する。 */
static void set_user_root(struct address_space *s, bool present)
{
    struct vm_table *root = s->root;
    for (unsigned word = 0; word < 256 / 64; ++word) {
        uint64_t bits = root->mapped[word];
        while (bits) {
            unsigned i = word * 64 + (unsigned)__builtin_ctzll(bits);
            uint64_t pte = present ? x86_pte(physical(s, vm_at(root, i)->child->hardware), 0, true) : 0;
            x86_store(&root->hardware[i], pte);
            bits &= bits - 1;
        }
    }
}

int vm_freeze(struct address_space *s)
{
    if (!s->frozen) {
        int error = generation_next(&s->epoch);
        if (error)
            return error;
        /* 下位表はまだ保持する。全CPUの確認前に下位表を返すと古い変換から
         * 再割当済みの物理ページへアクセスできてしまう。 */
        set_user_root(s, false);
        s->frozen = true;
    }
    return x86_synced(s->cpus, s->cpu_count, s->epoch) ? OK : AGAIN;
}

/*@ assigns \nothing;
    ensures (\result & ~7) == 0;
    ensures (value & COW) != 0 ==> (\result & VM_WRITE) == 0;
    ensures (value & WRITABLE) == 0 ==> (\result & VM_WRITE) == 0;
    ensures (\result & (VM_READ | VM_EXEC)) == (value & (VM_READ | VM_EXEC));
    ensures (\result & VM_WRITE) != 0 ==> (value & VM_WRITE) != 0;
*/
static unsigned hardware_access(uint64_t value)
{
    unsigned prot = value & ACCESS_BITS;
    if (!(value & WRITABLE) || (value & COW))
        prot &= ~VM_WRITE;
    return prot;
}

void vm_publish(struct address_space *s, struct vm_table *table, unsigned i)
{
    struct vm_entry *e = vm_at(table, i);
    uint64_t pte = 0;
    if (e->value & BRANCH) {
        pte = x86_pte(physical(s, e->child->hardware), 0, true);
    } else if (e->value & MMIO_LEAF) {
        /* BARをBuddyのframeに見立てない。下位表の葉まで展開した範囲だけを公開する。 */
        pte = x86_mmio_pte(e->map->mmio->range.address + vm_offset(e), e->value & ACCESS_BITS);
    } else if (e->page) {
        unsigned prot = hardware_access(e->value);
        pte = x86_pte(frame_phys(s->pool->ram, e->page), prot, false);
    }
    /* 鍵は物理ページではなく個々の葉に属する。COW後も同じ鍵を再公開する。 */
    if (pte && !(e->value & BRANCH))
        pte |= ((e->value & KEY_BITS) >> KEY_SHIFT) << 59;
    if (table == s->root) {
        /* fault による展開、複製、範囲編集のすべてで公開と索引を揃える。 */
        uint64_t bit = UINT64_C(1) << (i % 64);
        if (e->value & BRANCH)
            table->mapped[i / 64] |= bit;
        else
            table->mapped[i / 64] &= ~bit;
    }
    x86_store(&table->hardware[i], pte);
}

int space_resume(struct address_space *s)
{
    if (!s->frozen)
        return OK;
    if (!x86_synced(s->cpus, s->cpu_count, s->epoch))
        return AGAIN;
    set_user_root(s, true);
    s->frozen = false;
    return OK;
}

int space_translate(const struct address_space *s, uint64_t va, unsigned access, uint64_t *pa)
{
    struct buddy *b = s->pool->ram;
    return x86_translate(s->root->hardware, b, va, access, pa);
}

static void free_table(struct address_space *s, struct vm_table *t)
{
    for (unsigned i = 0; i < VM_BLOCKS; ++i)
        if (t->blocks[i])
            kernel_free(s->pool->ram, t->blocks[i]);
    if (t->hardware)
        kernel_free(s->pool->ram, t->hardware);
    vm_unslot(&s->pool->tables, t);
}

int vm_table_new(struct address_space *s, struct vm_table **out)
{
    void *slot;
    int error = vm_slot(&s->pool->tables, s->owner, &slot);
    if (error)
        return error;
    /* 管理部はSlabがゼロ化済み。途中で失敗しても確保済みの部分だけを
     * 返せる。上位の表への公開は全ページを確保してから行う。 */
    struct vm_table *t = slot;
    void *page;
    error = kernel_alloc(s->pool->ram, s->owner, PAGE_SIZE, &page);
    if (!error)
        t->hardware = page;
    for (unsigned i = 0; i < VM_BLOCKS && !error; ++i) {
        error = kernel_alloc(s->pool->ram, s->owner, PAGE_SIZE, &page);
        if (!error)
            t->blocks[i] = page;
    }
    if (error)
        free_table(s, t);
    else
        *out = t;
    return error;
}

int space_create(struct address_space *s, struct vm_pool *pool, struct factory *owner,
                 struct tlb_cpu *cpus, uint32_t count, const uint64_t *kernel_root)
{
    if (count && !cpus)
        return INVALID;
    *s = (struct address_space){ .pool = pool, .owner = owner, .cpus = cpus, .cpu_count = count };
    int error = vm_table_new(s, &s->root);
    if (error)
        return error;
    /* syscallから作る空間も同じ上位写像を継承する。切替直後の命令と
     * カーネルスタックを維持し、破棄時には共有中の上位表を返さない。 */
    if (!kernel_root)
        kernel_root = pool->kernel_root;
    if (kernel_root)
        page_copy(s->root->hardware + 256, kernel_root + 256, PAGE_SIZE / 2);
    for (uint32_t i = 0; i < count; ++i)
        cpus[i] = (struct tlb_cpu){0};
    s->next = pool->spaces;
    pool->spaces = s;
    return OK;
}

static bool shared_writable(const struct vm_mapping *m)
{
    return !m->private && (m->ceiling & VM_WRITE);
}

static bool map_put(struct address_space *s, struct vm_mapping *m)
{
    bool collect = false;
    if (m && !--m->refs) {
        if (m->memory) {
            /* 分割・複製した葉が一つでも残れば再び書き込める。最後の
             * map_put まで予約時の件数を維持し、失敗時も同じ経路で戻す。 */
            if (shared_writable(m))
                --m->memory->write_mappings;
            --m->memory->mappings;
            collect = memory_put(m->memory);
        }
        if (m->mmio) {
            device_unmap(m->mmio);
            collect = true;
        }
        /* 複製元の Factory はこの写像の課金だけで生きている場合がある。 */
        if (m->charge.owner != s->owner)
            collect = true;
        vm_unslot(&s->pool->mappings, m);
    }
    return collect;
}

static bool clear_leaf(struct address_space *s, struct vm_entry *e)
{
    /* 空間自身の Factory は根の表が保持する。別の Factory から継承した
     * ページは最後の参照を返すとその Factory まで回収可能になり得る。 */
    bool foreign = e->page && e->page->refs == 1 && e->page->charge.owner != s->owner;
    vm_forget_write(e);
    if (e->page)
        page_drop(s->pool->ram, e->page);
    bool collect = map_put(s, e->map);
    *e = (struct vm_entry){0};
    return foreign || collect;
}

void vm_clear_entry(struct address_space *s, struct vm_entry *e)
{
    if (e->value & BRANCH) {
        for (unsigned i = 0; i < 512; ++i)
            vm_clear_entry(s, vm_at(e->child, i));
        free_table(s, e->child);
        *e = (struct vm_entry){0};
    } else
        clear_leaf(s, e);
}

int space_destroy(struct address_space *s)
{
    /* 遠隔CPUの退去待ちは編集区間を離れる。復帰してdrainingを戻すまで表を保持する。 */
    if (s->task || s->draining)
        return BUSY;
    for (uint32_t i = 0; i < s->cpu_count; ++i)
        if (s->cpus[i].active)
            return BUSY;
    struct address_space **link = &s->pool->spaces;
    while (*link && *link != s)
        link = &(*link)->next;
    if (!*link)
        return INVALID;
    *link = s->next;
    for (unsigned i = 0; i < 256; ++i)
        vm_clear_entry(s, vm_at(s->root, i));
    free_table(s, s->root);
    *s = (struct address_space){0};
    return OK;
}

/* 未実体化の均一区間だけを展開する。親の一参照を先頭の子に引き継ぐ。 */
int vm_split(struct address_space *s, struct vm_entry *e, unsigned level)
{
    struct vm_table *child;
    int error = vm_table_new(s, &child);
    if (error)
        return error;
    if (e->map) {
        /* fault による展開では rebuild を通らない。公開前に予約も引き継ぐ。 */
        if (level == 1)
            for (unsigned i = 0; i < VM_SLOTS / 64; ++i)
                child->mapped[i] = UINT64_MAX;
        e->map->refs += 511;
        for (unsigned i = 0; i < 512; ++i) {
            struct vm_entry *entry = vm_at(child, i);
            *entry = *e;
            entry->value += i * width(level - 1);
        }
    }
    *e = (struct vm_entry){ .child = child, .value = BRANCH };
    return OK;
}

void vm_collapse(struct address_space *s, struct vm_entry *e, unsigned level)
{
    struct vm_entry *v = vm_at(e->child, 0);
    if (v->page || (v->value & (BRANCH | MMIO_LEAF)))
        return;
    for (unsigned i = 1; i < 512; ++i) {
        uint64_t expected = v->map ? v->value + i * width(level - 1) : 0;
        const struct vm_entry *next = vm_at(e->child, i);
        if (next->page || (next->value & (BRANCH | MMIO_LEAF)) ||
            next->map != v->map || next->value != expected)
            return;
    }
    struct vm_table *old = e->child;
    *e = *v;
    if (e->map)
        e->map->refs -= 511;
    free_table(s, old);
}

/* 編集中は上位表から全ユーザー写像を外している。変更した枝だけを
 * 下から組み直し、失敗時に展開した枝も同じ範囲で回収する。 */
static void rebuild(struct address_space *s, struct vm_table *table, unsigned level,
                    uint64_t va, uint64_t end)
{
    uint64_t span = width(level);
    while (va < end) {
        unsigned i = vm_index_at(va, level);
        uint64_t next = (va & ~(span - 1)) + span;
        struct vm_entry *e = vm_at(table, i);
        if (e->value & BRANCH) {
            rebuild(s, e->child, level - 1, va, next < end ? next : end);
            vm_collapse(s, e, level);
        } else if (!level) {
            /* バッチ確定後に論理表から作るので、失敗時も同じ経路で一致する。 */
            uint64_t bit = UINT64_C(1) << (i % 64);
            if (e->map)
                table->mapped[i / 64] |= bit;
            else
                table->mapped[i / 64] &= ~bit;
        }
        vm_publish(s, table, i);
        va = next;
    }
}

void vm_finish_edit(struct address_space *s)
{
    /* 共有元の変更では、離れた複数の枝も一度に更新する。 */
    rebuild(s, s->root, 3, 0, USER_END);
    s->frozen = false;
}

struct vm_entry *vm_lookup(const struct address_space *s, uint64_t va, uint64_t *span)
{
    struct vm_table *table = s->root;
    for (unsigned level = 3;; --level) {
        struct vm_entry *e = vm_at(table, vm_index_at(va, level));
        if (!(e->value & BRANCH)) {
            *span = width(level);
            return e;
        }
        table = e->child;
    }
}

int space_query(const struct address_space *s, uint64_t va, struct vm_info *out)
{
    if (va >= USER_END)
        return INVALID;
    uint64_t span;
    struct vm_entry *e = vm_lookup(s, va, &span);
    uint64_t start = va & ~(span - 1);
    *out = (struct vm_info){ .start = start, .end = start + span };
    if (e->map) {
        out->id = e->map->id;
        out->offset = vm_offset(e);
        out->protection = e->value & ACCESS_BITS;
        out->key = (e->value & KEY_BITS) >> KEY_SHIFT;
        out->ceiling = e->map->ceiling;
        out->private = e->map->private;
        out->resident = e->page != NULL || (e->value & MMIO_LEAF);
        out->detached = (e->value & DETACHED) != 0;
    }
    return OK;
}

/* 自動配置には写像の同一性は不要。実体化で細分化された範囲も、
 * 空きと予約の境界までまとめて飛ばす。 */
static bool mapped_run(const struct address_space *s, uint64_t va, uint64_t *end)
{
    struct vm_table *table = s->root;
    for (unsigned level = 3; level; --level) {
        struct vm_entry *e = vm_at(table, vm_index_at(va, level));
        if (!(e->value & BRANCH)) {
            *end = (va & ~(width(level) - 1)) + width(level);
            return e->map != NULL;
        }
        table = e->child;
    }
    unsigned i = vm_index_at(va, 0);
    uint64_t word = table->mapped[i / 64] >> (i % 64);
    bool mapped = word & 1;
    uint64_t change = mapped ? ~word : word;
    unsigned pages = change ? (unsigned)__builtin_ctzll(change) : 64 - i % 64;
    *end = va + pages * PAGE_SIZE;
    return mapped;
}

static int gap(const struct address_space *s, uint64_t first, uint64_t limit,
               uint64_t bytes, const struct vm_mapping *pending, uint64_t *address)
{
    /* 候補の末尾を越えるまで均一な空きを連結する。巨大な予約も一項目で飛ばせる。 */
    uint64_t cursor = first;
    while (first < limit && bytes <= USER_END - first) {
        uint64_t end;
        if (mapped_run(s, cursor, &end)) {
            first = cursor = end;
            continue;
        }
        uint64_t previous = first;
        for (const struct vm_mapping *m = pending; m; m = m->next)
            if (first < m->address + m->length && m->address < first + bytes) {
                first = cursor = m->address + m->length;
                break;
            }
        if (first != previous)
            continue;
        if (first + bytes <= end) {
            *address = first;
            return OK;
        }
        cursor = end;
    }
    return NO_MEMORY;
}

enum edit_kind { INSERT, REPLACE, REMOVE, PROTECT, REKEY, REGENERATE };
struct edit {
    enum edit_kind kind;
    uint64_t start, end, offset;
    unsigned prot;
    struct vm_mapping *map;
    bool *collect;
};

/* 第1巡で必要な枝と権限を全て確認する。第2巡には失敗し得る処理を残さない。 */
static int edit_range(struct address_space *s, struct vm_table *table, unsigned level,
                      const struct edit *op, uint64_t va, uint64_t end, bool commit)
{
    uint64_t span = width(level);
    while (va < end) {
        struct vm_entry *e = vm_at(table, vm_index_at(va, level));
        uint64_t base = va & ~(span - 1);
        uint64_t next = base + span < end ? base + span : end;
        /* 空き範囲の撤去は何も消費しない。OOM時でも、未配置の穴を含む
         * 範囲から隣接する実ページを回収できるようにする。 */
        if (op->kind == REMOVE && !e->map && !(e->value & BRANCH)) {
            va = next;
            continue;
        }
        if (!(e->value & BRANCH) && (base != va || next != base + span)) {
            int error = vm_split(s, e, level);
            if (error)
                return error;
        }
        if (e->value & BRANCH) {
            int error = edit_range(s, e->child, level - 1, op, va, next, commit);
            if (error)
                return error;
        } else if (!commit) {
            if (op->kind == INSERT && e->map)
                return BUSY;
            if (op->kind == REGENERATE && (!e->map || !e->map->private))
                return INVALID;
            if ((op->kind == PROTECT || op->kind == REKEY) && !e->map)
                return FAULT;
            if (op->kind == PROTECT && (op->prot & ~e->map->ceiling))
                return DENIED;
            /* DMAは共有元と物理ページを保持しており、CPUの番地を外しても転送できる。
             * user copyとfutexは番地を使用中なので、同時に固定されていれば撤去しない。 */
            if (op->kind != PROTECT && op->kind != REKEY && page_cpu_pinned(e->page))
                return BUSY;
        } else if (op->kind == REGENERATE) {
            vm_forget_write(e);
            if (e->page)
                page_drop(s->pool->ram, e->page);
            e->page = NULL;
            e->value &= OFFSET_MASK | ACCESS_BITS | KEY_BITS;
        } else if (op->kind == REKEY) {
            e->value = (e->value & ~(uint64_t)KEY_BITS) | op->prot;
        } else if (op->kind == PROTECT) {
            e->value = (e->value & ~(uint64_t)ACCESS_BITS) | op->prot;
        } else {
            if (clear_leaf(s, e) && op->collect)
                *op->collect = true;
            if (op->map) {
                ++op->map->refs;
                e->map = op->map;
                e->value = (op->offset + (va - op->start)) | op->prot;
            }
        }
        va = next;
    }
    return OK;
}

static int edit_one(struct address_space *s, const struct edit *op)
{
    int error = vm_freeze(s);
    if (error)
        return error;
    error = edit_range(s, s->root, 3, op, op->start, op->end, false);
    if (!error)
        edit_range(s, s->root, 3, op, op->start, op->end, true);
    rebuild(s, s->root, 3, op->start, op->end);
    if (space_resume(s))
        __builtin_trap();
    return error;
}

int space_regenerate(struct address_space *s, uint64_t va, uint64_t bytes)
{
    if (!valid_range(va, bytes))
        return INVALID;
    return edit_one(s, &(struct edit){ .kind = REGENERATE, .start = va, .end = va + bytes });
}

int vm_unmap(struct address_space *s, uint64_t va, uint64_t bytes, bool *collect)
{
    if (!valid_range(va, bytes))
        return INVALID;
    return edit_one(s, &(struct edit){ .kind = REMOVE, .start = va, .end = va + bytes,
                                       .collect = collect });
}

int space_unmap(struct address_space *s, uint64_t va, uint64_t bytes)
{
    return vm_unmap(s, va, bytes, NULL);
}

int space_key(struct address_space *s, uint64_t va, uint64_t bytes, uint64_t key)
{
    if (!valid_range(va, bytes) || key > 15)
        return INVALID;
    return edit_one(s, &(struct edit){ .kind = REKEY, .start = va, .end = va + bytes,
                                       .prot = (unsigned)key << KEY_SHIFT });
}

int space_protect(struct address_space *s, uint64_t va, uint64_t bytes, unsigned prot)
{
    if (!valid_range(va, bytes) || !valid_protection(prot))
        return INVALID;
    return edit_one(s, &(struct edit){ .kind = PROTECT, .start = va, .end = va + bytes, .prot = prot });
}

static int validate_source(const struct address_space *s, const struct vm_region *r)
{
    if (!valid_range(0, r->length) || r->offset % PAGE_SIZE ||
        !valid_protection(r->protection) || !valid_protection(r->ceiling) ||
        r->placement < VM_FIXED || r->placement > VM_HINT)
        return INVALID;
    if (r->protection & ~r->ceiling)
        return DENIED;
    if (!r->source)
        return r->private && !r->offset ? OK : INVALID;
    struct object *o = r->source->object;
    if (o && o->type == OBJ_DEVICE)
        return device_mapping(r->source, r->offset, r->length, r->ceiling, r->private);
    if (!o || o->type != OBJ_MEMORY)
        return BAD_FD;
    struct shared_memory *m = (struct shared_memory *)o;
    if (m->pool != s->pool || r->offset >= m->size ||
        r->length > rounded_size(m->size) - r->offset)
        return INVALID;
    /* 上限を取得時に固定し、後のprotectで元FDの権限を超えられないようにする。 */
    uint64_t need = R_READ;
    if (!r->private && (r->ceiling & VM_WRITE))
        need |= R_WRITE;
    if (r->ceiling & VM_EXEC)
        need |= R_MAP_EXEC;
    return (r->source->rights & need) == need ? OK : DENIED;
}

static int reserve_map(struct address_space *s, const struct vm_region *r,
                       struct vm_mapping **pending)
{
    int error = validate_source(s, r);
    if (error)
        return error;
    uint64_t va = r->address;
    if (r->placement == VM_HINT) {
        /* 自動配置ではNULL参照を検出できるよう、先頭ページは明示指定に限る。 */
        uint64_t hint = va ? va : PAGE_SIZE;
        if (hint % PAGE_SIZE || hint >= USER_END)
            return INVALID;
        error = gap(s, hint, USER_END, r->length, *pending, &va);
        if (error)
            error = gap(s, PAGE_SIZE, hint, r->length, *pending, &va);
        if (error)
            return error;
    }
    if (!valid_range(va, r->length))
        return INVALID;
    for (struct vm_mapping *m = *pending; m; m = m->next)
        if (va < m->address + m->length && m->address < va + r->length)
            return INVALID;
    void *slot;
    error = vm_slot(&s->pool->mappings, s->owner, &slot);
    if (error)
        return error;
    struct vm_mapping *m = slot;
    m->next = *pending;
    *pending = m;
    m->refs = 1;
    m->address = va;
    m->length = r->length;
    m->private = r->private;
    m->ceiling = r->ceiling;
    if (r->source) {
        error = object_get(r->source->object);
        if (error)
            return error;
        if (r->source->object->type == OBJ_DEVICE)
            m->mmio = (struct device *)r->source->object;
        else {
            m->memory = (struct shared_memory *)r->source->object;
            /* 各写像は object_get 済みなので、件数は参照数の上限を超えない。
             * 予約の失敗も最後の解除も map_put で同じ参照を返す。 */
            ++m->memory->mappings;
            if (shared_writable(m))
                ++m->memory->write_mappings;
        }
    }
    return vm_issue_id(s->pool, &m->id);
}

static struct edit map_edit(const struct vm_region *r, struct vm_mapping *m)
{
    return (struct edit){ .kind = r->placement == VM_REPLACE ? REPLACE : INSERT,
                          .start = m->address, .end = m->address + m->length,
                          .offset = r->offset, .prot = r->protection, .map = m };
}

int vm_map(struct address_space *s, const struct vm_region *regions, uint32_t count,
           uint64_t *addresses, bool *collect)
{
    if (!regions || !addresses || !count)
        return INVALID;
    int error = vm_freeze(s);
    if (error)
        return error;
    struct vm_mapping *pending = NULL;
    for (uint32_t i = 0; i < count; ++i) {
        error = reserve_map(s, &regions[i], &pending);
        if (error)
            break;
        struct edit op = map_edit(&regions[i], pending);
        error = edit_range(s, s->root, 3, &op, op.start, op.end, false);
        if (error)
            break;
    }
    /* 全範囲を確定する前に枝を圧縮すると、隣の要求に確保済みの
     * 下位表を返してしまう。確定・再構築の順序を分け、再確保を防ぐ。 */
    if (!error)
        for (struct vm_mapping *m = pending; m; m = m->next) {
            struct edit op = map_edit(&regions[--count], m);
            /* 予約の巻き戻しでは元の FD が参照を保持する。確定時だけ
             * 置換先の最後の参照が消え得るので、撤去と同じ判定を使う。 */
            op.collect = collect;
            if (edit_range(s, s->root, 3, &op, op.start, op.end, true))
                __builtin_trap();
            addresses[count] = m->address;
        }
    while (pending) {
        struct vm_mapping *m = pending;
        pending = m->next;
        m->next = NULL;
        rebuild(s, s->root, 3, m->address, m->address + m->length);
        map_put(s, m);
    }
    if (space_resume(s))
        __builtin_trap();
    return error;
}

int space_map(struct address_space *s, const struct vm_region *regions, uint32_t count,
              uint64_t *addresses)
{
    return vm_map(s, regions, count, addresses, NULL);
}

static int move_chunks(struct address_space *s, uint64_t src, uint64_t dst,
                       uint64_t bytes, bool commit)
{
    while (bytes) {
        uint64_t span;
        struct vm_entry *from = vm_lookup(s, src, &span);
        if (!from->map)
            return FAULT;
        struct edit op = { .kind = INSERT, .start = dst, .end = dst + span,
                           .map = from->map, .offset = vm_offset(from),
                           .prot = from->value & (ACCESS_BITS | KEY_BITS) };
        int error = edit_range(s, s->root, 3, &op, dst, dst + span, commit);
        if (error)
            return error;
        if (commit && from->page) {
            /* 実ページの参照を移す。移動元を外すときに二重返却しない。 */
            struct vm_table *table = s->root;
            for (unsigned level = 3; level; --level)
                table = vm_at(table, vm_index_at(dst, level))->child;
            unsigned index = vm_index_at(dst, 0);
            struct vm_entry *to = vm_at(table, index);
            to->page = from->page;
            to->value = from->value;
            vm_move_write(from, table, index);
            from->page = NULL;
            from->value &= ~(uint64_t)WRITABLE;
        }
        src += span;
        dst += span;
        bytes -= span;
    }
    return OK;
}

int space_move(struct address_space *s, uint64_t src, uint64_t dst, uint64_t bytes)
{
    if (!valid_range(src, bytes) || !valid_range(dst, bytes) ||
        (src < dst + bytes && dst < src + bytes))
        return INVALID;
    int error = vm_freeze(s);
    if (error)
        return error;
    struct edit remove = { .kind = REMOVE, .start = src, .end = src + bytes };
    error = edit_range(s, s->root, 3, &remove, src, src + bytes, false);
    if (!error)
        error = move_chunks(s, src, dst, bytes, false);
    if (!error) {
        move_chunks(s, src, dst, bytes, true);
        edit_range(s, s->root, 3, &remove, src, src + bytes, true);
    }
    rebuild(s, s->root, 3, src, src + bytes);
    rebuild(s, s->root, 3, dst, dst + bytes);
    if (space_resume(s))
        __builtin_trap();
    return error;
}
