#include "memory_test.h"
#include "vm_internal.h"

enum { FRAMES = 2048 };
static _Alignas(PAGE_SIZE) unsigned char arena[FRAMES * PAGE_SIZE];
static struct frame frames[FRAMES];
struct buddy ram;
struct vm_pool pool;
struct factory owner;

void vm_setup(void)
{
    assert(buddy_init(&ram, arena, 0x1000000, frames, FRAMES, 0) == OK);
    assert(vm_pool_init(&pool, &ram) == OK);
    factory_root(&owner, TEST_BUDGET);
}

void vm_teardown(void)
{
    check_empty(&owner);
    assert(!pool.spaces && !pool.tables.pages && !pool.records.pages && !pool.links.pages && !pool.mappings.pages);
    assert(!pool.write_aliases.pages);
    assert(ram.available[0] == FRAMES && ram.head[0][11] == 0);
}

/* データは論理表から引かず、Zigが実際に公開したPTEを辿って読み書きする。 */
unsigned char *access_page(struct address_space *s, uint64_t va, unsigned access)
{
    uint64_t request, pa;
    if (space_translate(s, va, access, &pa) != OK) {
        assert(space_fault(s, va, access, &request) == OK);
        assert(space_translate(s, va, access, &pa) == OK);
    }
    return arena + (pa - ram.physical);
}

static void separate_arenas(void)
{
    struct buddy other;
    struct frame *a, *b;
    assert(buddy_init(&ram, arena, 4 * P, frames, 4, 0) == OK);
    assert(buddy_append(&ram, &other, arena + 4 * P, 6 * P, frames + 4, 4) == INVALID);
    assert(buddy_append(&ram, &other, arena + 4 * P, 12 * P, frames + 4, 4) == OK);
    assert(buddy_pages(&ram) == 8 && !buddy_direct(&ram, 8 * P));
    assert(buddy_take(&ram, 2, false, &a) == OK && buddy_take(&ram, 2, false, &b) == OK);
    assert(frame_phys(&ram, b) == 12 * P && frame_at(&ram, arena + 5 * P) == b + 1);
    assert(buddy_direct(&ram, 12 * P) == frame_data(&ram, b));
    assert(buddy_return(&ram, b, 2) == OK && buddy_return(&ram, a, 2) == OK);
    assert(buddy_take(&ram, 3, false, &a) == NO_MEMORY);
}

static void allocator(void)
{
    separate_arenas();
    assert(buddy_init(&ram, arena, P, frames, 31, 3) == OK);
    struct frame *blocks[31];
    for (unsigned i = 0; i < 28; ++i) {
        assert(buddy_take(&ram, 0, false, &blocks[i]) == OK);
        assert(!blocks[i]->emergency);
        for (unsigned j = 0; j < i; ++j)
            assert(blocks[i] != blocks[j]);
    }
    assert(buddy_take(&ram, 0, false, &blocks[28]) == NO_MEMORY);
    factory_root(&owner, TEST_BUDGET);
    assert(page_new(&ram, &owner, &blocks[28]) == NO_MEMORY);
    check_empty(&owner);
    assert(buddy_take(&ram, 1, true, &blocks[28]) == OK);
    assert(blocks[28]->emergency && frame_phys(&ram, blocks[28]) % (2 * P) == 0);
    assert(buddy_return(&ram, blocks[28], 0) == INVALID);
    assert(buddy_return(&ram, blocks[28], 1) == OK);
    for (unsigned i = 0; i < 28; ++i) {
        unsigned n = (i * 9) % 28;
        assert(buddy_return(&ram, blocks[n], 0) == OK);
        assert(buddy_return(&ram, blocks[n], 0) == INVALID);
    }
    assert(ram.available[0] == 28 && ram.available[1] == 3);
    assert(buddy_take(&ram, 3, false, blocks) == OK);
    assert(frame_phys(&ram, blocks[0]) % (8 * P) == 0);
    assert(buddy_return(&ram, blocks[0], 3) == OK);

    vm_setup();
    struct slab a, b;
    assert(slab_init(&a, &ram, 65) == OK);
    assert(slab_init(&b, &ram, 128) == OK);
    void *slots[100];
    for (unsigned i = 0; i < 100; ++i) {
        assert(slab_take(&a, &slots[i]) == OK);
        assert((uintptr_t)slots[i] % 16 == 0);
    }
    assert(slab_return(&b, slots[0]) == INVALID);
    assert(slab_return(&a, (unsigned char *)slots[0] + 1) == INVALID);
    for (unsigned i = 0; i < 100; ++i) {
        assert(slab_return(&a, slots[i]) == OK);
        assert(slab_return(&a, slots[i]) == INVALID);
    }
    assert(!a.pages && !a.partial);

    /* 2 スロットずつ満杯にし、一覧の途中から空になったページを外す。 */
    assert(slab_init(&a, &ram, 2000) == OK);
    for (unsigned i = 0; i < 6; ++i)
        assert(slab_take(&a, &slots[i]) == OK);
    assert(a.pages == 3 && !a.partial);
    for (unsigned i = 0; i < 6; i += 2)
        assert(slab_return(&a, slots[i]) == OK);
    assert(slab_return(&a, slots[3]) == OK && a.pages == 2);
    void *again;
    assert(slab_take(&a, &again) == OK && again == slots[4]);
    assert(slab_take(&a, &again) == OK && again == slots[0]);
    assert(!a.partial && a.pages == 2);
    for (unsigned i = 0; i < 6; ++i)
        if (i != 2 && i != 3)
            assert(slab_return(&a, slots[i]) == OK);
    assert(!a.pages && !a.partial);
    assert(slab_init(&a, &ram, 3000) == OK);
    assert(slab_take(&a, &again) == OK && !a.partial);
    assert(slab_return(&a, again) == OK && !a.pages && !a.partial);

    struct page_pin pin = {0};
    struct frame *f;
    assert(page_new(&ram, &owner, &f) == OK);
    *(unsigned char *)frame_data(&ram, f) = 123;
    assert(page_pin(f, true, &pin) == OK);
    assert(page_drop(&ram, f) == OK && f->charge.state == HELD);
    assert(page_ref(f) == CLOSED && owner.used.pages == 1);
    struct page_pin duplicate = pin;
    assert(page_unpin(&ram, &duplicate) == INVALID);
    assert(page_unpin(&ram, &pin) == OK && owner.used.pages == 0);
    assert(page_unpin(&ram, &pin) == INVALID);
    assert(page_new(&ram, &owner, &f) == OK);
    assert(!*(unsigned char *)frame_data(&ram, f));
    /* 固定記録のコピーや二重解除で、別の利用者のDMA固定を減らせない。 */
    struct page_pin dma = {0};
    assert(page_pin_dma(f, true, &dma) == OK && f->dma_pins == 1);
    assert(!page_cpu_pinned(f) && page_pinned(f));
    assert(page_pin_dma(f, false, &dma) == BUSY && f->dma_pins == 1);
    duplicate = dma;
    assert(page_unpin(&ram, &duplicate) == INVALID && f->dma_pins == 1);
    assert(page_pin(f, false, &pin) == OK && page_cpu_pinned(f));
    assert(page_unpin(&ram, &pin) == OK && !page_cpu_pinned(f));
    assert(page_drop(&ram, f) == OK && f->charge.state == HELD);
    assert(page_unpin(&ram, &dma) == OK && owner.used.pages == 0);
    assert(page_unpin(&ram, &dma) == INVALID);
    vm_teardown();
}

static struct vm_region anonymous(uint64_t va, uint64_t size)
{
    return (struct vm_region){ .address = va, .length = size, .private = true,
                               .protection = RW, .ceiling = RW };
}

static void page_contents(void)
{
    /* バイトの符号で上位ビットを落とさず、端数だけを消しても隣の値を変えない。 */
    unsigned char src[PAGE_SIZE], dest[PAGE_SIZE];
    for (unsigned i = 0; i < PAGE_SIZE; ++i)
        src[i] = (unsigned char)i;
    page_copy(dest, src, sizeof src);
    for (unsigned i = 0; i < PAGE_SIZE; ++i)
        assert(dest[i] == (unsigned char)i);
    dest[0] = 123;
    page_zero(dest + 1, PAGE_SIZE - 2);
    page_zero(dest + PAGE_SIZE, 0);
    page_copy(dest, src, 0);
    for (unsigned i = 1; i < PAGE_SIZE - 1; ++i)
        assert(!dest[i]);
    assert(dest[0] == 123 && dest[PAGE_SIZE - 1] == 255);
}

static void sparse_records(void)
{
    vm_setup();
    struct shared_memory m;
    assert(memory_create(&m, &pool, &owner, USER_END) == OK);
    const uint64_t offsets[] = {65 * P, USER_END - P, 128 * P, 63 * P, 64 * P,
                                2 * P, 130 * P, 127 * P};
    struct memory_record *records[8];
    uint64_t id;
    for (unsigned i = 0; i < 8; ++i)
        assert(memory_fault(&m, offsets[i], &records[i], &id) == OK);
    for (unsigned i = 8; i > 0; --i)
        assert(memory_find(&m, offsets[i - 1]) == records[i - 1]);

    /* 最初の区間の先頭は残し、中間の区間は全削除、最後は先頭を交代する。 */
    assert(memory_discard(&m, 63 * P, 67 * P) == OK);
    assert(owner.used.pages == 3);
    assert(memory_find(&m, USER_END - P) == records[1]);
    assert(memory_find(&m, 2 * P) == records[5]);
    for (unsigned i = 63; i < 130; ++i)
        assert(!memory_find(&m, i * P));
    assert(memory_find(&m, 130 * P) == records[6]);
    assert(memory_fault(&m, 64 * P, &records[4], &id) == OK);
    assert(memory_resize(&m, 65 * P) == OK);
    assert(!memory_find(&m, 130 * P));
    assert(memory_find(&m, 64 * P) == records[4]);
    memory_put(&m);
    vm_teardown();
}

static void fragmented_tables(void)
{
    vm_setup();
    /* 物理的に隣り合う空きが1組もない状態を作る。割当を1枚ずつ
     * 解禁し、管理部・ハードウェア表・補助情報の全失敗位置を通す。 */
    struct frame *held[FRAMES];
    for (unsigned i = 0; i < FRAMES; ++i)
        assert(buddy_take(&ram, 0, false, &held[i]) == OK);
    struct address_space s;
    unsigned released = 0;
    for (;;) {
        int error = space_create(&s, &pool, &owner, NULL, 0, NULL);
        if (!error)
            break;
        assert(error == NO_MEMORY && !pool.spaces && !pool.tables.pages && !s.root);
        assert(ram.available[0] == released);
        check_empty(&owner);
        assert(released < 5 && buddy_return(&ram, held[2 * released], 0) == OK);
        ++released;
    }
    assert(released == 5 && !ram.available[0]);
    assert(space_unmap(&s, BASE, P) == OK);
    struct vm_region region = anonymous(BASE, BASE);
    uint64_t va = 0;
    uint64_t initial = owner.used.bytes;
    for (;;) {
        int error = space_map(&s, &region, 1, &va);
        if (!error)
            break;
        assert(error == NO_MEMORY && !va && !s.frozen && owner.used.bytes == initial && !owner.pending.bytes);
        assert(ram.available[0] == released - 5 && !pool.mappings.pages);
        assert(released < 16 && buddy_return(&ram, held[2 * released], 0) == OK);
        ++released;
    }
    uint64_t request;
    initial = owner.used.bytes;
    /* 実体化の途中で表を展開しても、葉の確保失敗で元の予約に戻す。 */
    for (unsigned i = 0; i < 5; ++i) {
        assert(space_fault(&s, va + 511 * P, VM_WRITE, &request) == NO_MEMORY);
        assert(!s.frozen && owner.used.bytes == initial && !owner.used.pages && ram.available[0] == i);
        assert(buddy_return(&ram, held[2 * released], 0) == OK);
        ++released;
    }
    struct frame *pair;
    assert(buddy_take(&ram, 1, false, &pair) == NO_MEMORY);
    *access_page(&s, va + 511 * P, VM_WRITE) = 89;
    assert(!ram.available[0] && *access_page(&s, va + 511 * P, VM_READ) == 89);
    assert(space_unmap(&s, va + 511 * P, 2 * P) == OK && !owner.used.pages);
    assert(space_destroy(&s) == OK);
    for (unsigned i = 0; i < FRAMES; ++i)
        if (i % 2 || i >= 2 * released)
            assert(buddy_return(&ram, held[i], 0) == OK);
    vm_teardown();
}

static void compression(void)
{
    vm_setup();
    struct address_space s;
    assert(space_create(&s, &pool, &owner, NULL, 0, NULL) == OK);
    const uint64_t huge = UINT64_C(1) << 39;
    struct vm_region region = anonymous(huge, huge);
    uint64_t result[3] = {0};
    assert(space_map(&s, &region, 1, result) == OK && result[0] == huge);
    uint64_t used = owner.used.bytes;
    struct vm_info info;
    assert(space_query(&s, huge + P, &info) == OK && info.end - info.start == huge);
    assert(!owner.used.pages);
    /* 故意に最後の1表だけ足りなくする。前の2表と保護属性の両方が戻ること。 */
    owner.limit.bytes = used + 2 * (4 * P + pool.tables.stride);
    assert(space_key(&s, huge + P, P, 1) == QUOTA);
    assert(space_query(&s, huge + P, &info) == OK && !info.key);
    assert(space_protect(&s, huge + P, P, VM_READ) == QUOTA);
    assert(owner.used.bytes == used);
    assert(space_query(&s, huge + P, &info) == OK && info.protection == RW);
    owner.limit = TEST_BUDGET;
    assert(space_protect(&s, huge + P, P, VM_READ) == OK);
    assert(space_query(&s, huge + P, &info) == OK && info.offset == P);
    assert(space_protect(&s, huge + P, P, VM_READ | VM_EXEC) == DENIED);
    assert(space_protect(&s, huge + P, P, RW) == OK && owner.used.bytes == used);
    assert(space_unmap(&s, USER_END - P, 2 * P) == INVALID);
    assert(space_protect(&s, huge, UINT64_MAX, RW) == INVALID);
    struct vm_region batch[] = {anonymous(P, P), anonymous(huge, P), anonymous(P, P)};
    assert(space_map(&s, batch, 2, result) == BUSY && result[0] == huge);
    assert(space_query(&s, P, &info) == OK && !info.id);
    batch[1].address = P;
    assert(space_map(&s, batch, 2, result) == INVALID);
    for (unsigned i = 0; i < 3; ++i)
        batch[i].placement = VM_HINT;
    assert(space_map(&s, batch, 3, result) == OK);
    assert(result[0] == P && result[1] == 2 * P && result[2] == 3 * P);
    assert(space_destroy(&s) == OK);
    vm_teardown();
}

static void placement(void)
{
    vm_setup();
    struct address_space s, child;
    assert(space_create(&s, &pool, &owner, NULL, 0, NULL) == OK);
    assert(space_create(&child, &pool, &owner, NULL, 0, NULL) == OK);
    struct vm_region whole = anonymous(BASE, BASE);
    uint64_t va;
    assert(space_map(&s, &whole, 1, &va) == OK);
    /* fault で展開した表でも、未実体化やアクセス禁止の予約を飛ばす。 */
    *access_page(&s, BASE, VM_WRITE) = 1;
    assert(space_protect(&s, BASE + P, P, 0) == OK);
    struct vm_region hint = anonymous(BASE, 2 * P);
    hint.placement = VM_HINT;
    assert(space_map(&s, &hint, 1, &va) == OK && va == 2 * BASE);
    uint64_t hole = BASE + 63 * P;
    assert(space_unmap(&s, hole, 2 * P) == OK);
    assert(space_clone(&s, &child) == OK);
    assert(space_map(&child, &hint, 1, &va) == OK && va == hole);
    struct vm_region batch[] = {hint, anonymous(BASE, P)};
    uint64_t result[2];
    assert(space_map(&s, batch, 2, result) == BUSY);
    assert(space_map(&s, &hint, 1, &va) == OK && va == hole);
    assert(space_destroy(&child) == OK);
    assert(space_destroy(&s) == OK);
    vm_teardown();
}

static void sparse_root(void)
{
    vm_setup();
    struct address_space parent, child;
    assert(space_create(&parent, &pool, &owner, NULL, 0, NULL) == OK);
    assert(space_create(&child, &pool, &owner, NULL, 0, NULL) == OK);
    const uint64_t span = UINT64_C(1) << 39;
    const uint64_t addresses[] = {P, 64 * span - P, 64 * span, USER_END - P};
    uint64_t va, pa;

    /* 最上位の予約を fault で展開し、索引の語境界と最後の枝をまたぐ。 */
    for (unsigned i = 0; i < 4; ++i) {
        va = addresses[i];
        struct vm_region r = anonymous(va & ~(span - 1), span);
        assert(space_map(&parent, &r, 1, &va) == OK);
        *access_page(&parent, addresses[i], VM_WRITE) = 1;
    }
    assert(space_clone(&parent, &child) == OK);
    assert(vm_freeze(&child) == OK);
    for (unsigned i = 0; i < 4; ++i)
        assert(space_translate(&child, addresses[i], VM_READ, &pa) == FAULT);
    assert(space_resume(&child) == OK);
    for (unsigned i = 0; i < 4; ++i) {
        va = addresses[i];
        assert(space_translate(&child, va, VM_READ, &pa) == OK);
        assert(space_unmap(&child, va & ~(span - 1), span) == OK);
        assert(space_translate(&child, va, VM_READ, &pa) == FAULT);
        assert(space_translate(&parent, va, VM_READ, &pa) == OK);
    }
    for (unsigned i = 0; i < 4; ++i)
        assert(!child.root->mapped[i]);
    assert(space_destroy(&child) == OK);
    assert(space_destroy(&parent) == OK);
    vm_teardown();
}

static void clone_rollback(void)
{
    vm_setup();
    struct factory quota;
    factory_root(&quota, TEST_BUDGET);
    struct address_space parent, child;
    assert(space_create(&parent, &pool, &owner, NULL, 0, NULL) == OK);
    assert(space_create(&child, &pool, &quota, NULL, 0, NULL) == OK);
    struct vm_region r = anonymous(BASE, 2 * P);
    uint64_t va, pa;
    assert(space_map(&parent, &r, 1, &va) == OK);
    *access_page(&parent, va, VM_WRITE) = 11;
    *access_page(&parent, va + P, VM_WRITE) = 22;

    /* 先頭の共有参照を取った後、次の固定ページの複製だけを失敗させる。 */
    struct page_pin pin = {0};
    assert(space_pin(&parent, va + P, true, &pin) == OK);
    quota.limit.pages = 0;
    assert(space_clone(&parent, &child) == QUOTA);
    assert(space_local(&parent, va, P, true));
    assert(space_translate(&parent, va, VM_WRITE, &pa) == OK);
    assert(space_translate(&child, va, VM_READ, &pa) == FAULT);
    assert(page_unpin(&ram, &pin) == OK);

    /* 同じ子へ再試行しても、親子とも最初の書込みまでは読取り専用。 */
    assert(space_clone(&parent, &child) == OK);
    assert(space_translate(&parent, va, VM_WRITE, &pa) == DENIED);
    assert(space_translate(&child, va, VM_WRITE, &pa) == DENIED);
    *access_page(&parent, va, VM_WRITE) = 33;
    assert(*access_page(&child, va, VM_READ) == 11);
    /* 親の書込みで元のページを保持するのは別の Factory に属する子だけ。 */
    bool collect = false;
    assert(vm_unmap(&child, va, P, &collect) == OK && collect);
    /* 同じ穴への再要求で先の回収要求を消してはならない。 */
    assert(vm_unmap(&child, va, P, &collect) == OK && collect);
    assert(space_destroy(&child) == OK);
    assert(space_destroy(&parent) == OK);
    check_empty(&quota);
    vm_teardown();
}

static void fork_and_tlb(void)
{
    vm_setup();
    struct factory child_owner;
    factory_root(&child_owner, TEST_BUDGET);
    struct address_space a, b;
    struct tlb_cpu cpus[2];
    assert(space_create(&a, &pool, &owner, cpus, 2, NULL) == OK);
    assert(space_create(&b, &pool, &child_owner, NULL, 0, NULL) == OK);
    struct vm_region r = anonymous(BASE, 2 * P);
    uint64_t va, pa, id;
    assert(space_map(&a, &r, 1, &va) == OK);
    struct vm_info info;
    assert(space_key(&a, va, P, 16) == INVALID);
    assert(space_key(&a, va, 3 * P, 1) == FAULT);
    assert(space_query(&a, va, &info) == OK && !info.key);
    assert(space_key(&a, va, P, 15) == OK);
    assert(space_key(&a, va + P, P, 2) == OK);
    assert(space_regenerate(&a, va + P, P) == OK);
    assert(!space_replaces(&a, va, 2 * P) && !space_local(&a, va, 1, false));
    *access_page(&a, va, VM_WRITE) = 41;
    assert(space_local(&a, va, P, true) && !space_replaces(&a, va, P));
    assert(space_translate(&a, va, VM_EXEC, &pa) == DENIED);
    struct page_pin pin = {0};
    assert(space_pin(&a, va, true, &pin) == OK);
    uint64_t before = child_owner.used.bytes;
    assert(before == 4 * P + pool.tables.stride);
    child_owner.limit.pages = 0;
    assert(space_clone(&a, &b) == QUOTA);
    assert(child_owner.used.bytes == before && child_owner.used.pages == 0);
    child_owner.limit = TEST_BUDGET;
    assert(space_clone(&a, &b) == OK);
    assert(space_translate(&a, va, VM_WRITE, &pa) == OK);
    *(unsigned char *)frame_data(&ram, pin.frame) = 42;
    assert(*access_page(&b, va, VM_READ) == 41);
    *access_page(&b, va, VM_WRITE) = 43;
    assert(*access_page(&a, va, VM_READ) == 42);
    assert(space_destroy(&b) == OK && !child_owner.used.pages);
    assert(space_create(&b, &pool, &child_owner, NULL, 0, NULL) == OK);
    *access_page(&a, va, VM_WRITE) = 41;
    assert(page_unpin(&ram, &pin) == OK);
    assert(space_enter(&a, 0) == OK && space_enter(&a, 1) == OK);
    assert(space_clone(&a, &b) == AGAIN);
    assert(space_ack(&a, 0, a.epoch - 1) == CANCELLED);
    assert(space_ack(&a, 0, a.epoch) == OK);
    assert(space_clone(&a, &b) == AGAIN);
    assert(space_translate(&a, va, VM_READ, &pa) == FAULT);
    assert(space_translate(&b, va, VM_READ, &pa) == FAULT);
    assert(owner.used.pages == 1 && space_destroy(&a) == BUSY);
    assert(space_ack(&a, 1, a.epoch) == OK && space_clone(&a, &b) == OK);
    assert(space_replaces(&a, va, 1) && space_replaces(&b, va + P - 1, 2));
    assert(!space_local(&a, va, P, true) && !space_replaces(&a, va + P, P));
    assert(space_translate(&a, va, VM_WRITE, &pa) == DENIED);
    assert(space_translate(&b, va, VM_WRITE, &pa) == DENIED);
    assert(space_leave(&a, 0, P) == OK && space_leave(&a, 1, P) == OK);

    child_owner.limit.pages = 0;
    assert(space_fault(&b, va, VM_WRITE, &id) == QUOTA);
    assert(*access_page(&b, va, VM_READ) == 41);
    child_owner.limit.pages = 1;
    assert(space_protect(&b, va, P, 0) == OK);
    assert(space_fault(&b, va, VM_READ, &id) == DENIED);
    assert(space_protect(&b, va, P, RW) == OK);
    assert(space_translate(&b, va, VM_WRITE, &pa) == DENIED);
    *access_page(&b, va, VM_WRITE) = 72;
    assert(space_local(&b, va, P, true) && !space_replaces(&b, va, 1));
    assert(*access_page(&a, va, VM_READ) == 41 && child_owner.used.pages == 1);
    assert(space_move(&b, va, 2 * BASE, 2 * P) == OK);
    assert(space_fault(&b, va, VM_READ, &id) == FAULT);
    assert(*access_page(&b, 2 * BASE, VM_READ) == 72);
    assert(space_query(&b, 2 * BASE, &info) == OK && info.key == 15);
    assert(space_query(&b, 2 * BASE + P, &info) == OK && info.key == 2);
    assert(space_key(&b, 2 * BASE, P, 0) == OK);
    assert(space_query(&a, va, &info) == OK && info.key == 15);
    assert(space_query(&b, 2 * BASE, &info) == OK && !info.key);
    /* 撤去要求を受けても、最後のCPUの確認までは課金も物理ページも返さない。 */
    assert(space_enter(&a, 1) == OK);
    uint32_t free_before = ram.available[0];
    assert(space_unmap(&a, va, 2 * P) == AGAIN && owner.used.pages == 1);
    assert(space_ack(&a, 1, a.epoch - 1) == CANCELLED);
    assert(space_resume(&a) == AGAIN && ram.available[0] == free_before);
    assert(space_ack(&a, 1, a.epoch) == OK);
    assert(space_unmap(&a, va, 2 * P) == OK && !owner.used.pages);
    assert(space_leave(&a, 1, P) == OK && ram.available[0] > free_before);
    assert(space_destroy(&a) == OK);
    assert(space_destroy(&b) == OK);
    check_empty(&child_owner);
    vm_teardown();
}

void test_memory(void)
{
    allocator();
    page_contents();
    sparse_records();
    fragmented_tables();
    compression();
    placement();
    sparse_root();
    clone_rollback();
    fork_and_tlb();
    test_pager();
    test_vm_model();
    puts("Phase 2 memory tests passed");
}
