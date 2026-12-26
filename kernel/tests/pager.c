#include "memory_test.h"

static void shared_writeback(void)
{
    vm_setup();
    struct shared_memory m;
    struct capability source;
    struct pager port;
    struct address_space a, b;
    assert(memory_create(&m, &pool, &owner, 3 * P) == OK);
    assert(pager_create(&port, &pool, &owner, 2) == OK);
    struct fd_table table = {0};
    struct fd_entry slot;
    struct capability receiver;
    struct object *borrowed;
    assert(fd_grow(&table, &owner, &slot, 1) == OK);
    assert(cap_create(&port.object, R_RECV, &receiver) == OK);
    assert(fd_install(&table, 0, &receiver, 0) == OK);
    assert(fd_acquire(&table, 0, OBJ_PAGER, R_SUPPLY, &borrowed) == DENIED);
    assert(fd_acquire(&table, 0, OBJ_PAGER, R_RECV, &borrowed) == OK);
    assert(fd_close(&table, 0, &receiver) == OK && !cap_drop(&receiver));
    assert(!object_put(borrowed));
    struct factory *last;
    assert(fd_destroy(&table, &last) == OK && !last);
    assert(cap_create(&m.object, R_READ | R_WRITE, &source) == OK);
    assert(pager_attach(&port, &source, 0, 3 * P) == DENIED);
    assert(!cap_drop(&source));
    assert(cap_create(&m.object, R_READ | R_WRITE | R_PAGER, &source) == OK);
    assert(pager_attach(&port, &source, 0, 3 * P) == OK);
    assert(space_create(&a, &pool, &owner, NULL, 0, NULL) == OK);
    assert(space_create(&b, &pool, &owner, NULL, 0, NULL) == OK);
    struct vm_region r = { .address = BASE, .length = 3 * P, .source = &source,
                           .protection = RW, .ceiling = RW };
    uint64_t va, other, id, same, pa;
    assert(space_map(&a, &r, 1, &va) == OK);
    assert(space_map(&b, &r, 1, &other) == OK);
    assert(space_fault(&a, va, VM_READ, &id) == AGAIN && id);
    assert(space_fault(&b, other, VM_READ, &same) == AGAIN && same == id);
    /* 同じページの再要求は統合し、受信前の取消しは別の要求を残す。 */
    assert(port.unread == 1);
    assert(space_fault(&a, va + P, VM_READ, &same) == AGAIN && same != id);
    assert(port.unread == 2);
    assert(memory_discard(&m, P, P) == OK && port.unread == 1);
    struct page_request req;
    assert(pager_receive(&port, &req) == OK && req.id == id);
    assert(!port.unread && pager_receive(&port, &req) == AGAIN);
    struct frame *f;
    assert(page_new(&ram, &owner, &f) == OK);
    assert(pager_supply(&port, id, f) == OK);
    assert(pager_fail(&port, id, IO) == CANCELLED);
    *access_page(&a, va, VM_WRITE) = 71;
    assert(*access_page(&b, other, VM_READ) == 71);
    *access_page(&b, other, VM_WRITE) = 72;
    struct write_page out;
    uint32_t n;
    struct page_pin pin = {0};
    assert(space_pin(&a, va, true, &pin) == OK);
    assert(memory_resize(&m, 0) == BUSY);
    assert(pager_writeback_begin(&port, &m, 0, P, &out, 1, &n, &id) == BUSY);
    assert(page_unpin(&ram, &pin) == OK);
    assert(memory_discard(&m, 0, P) == BUSY);
    assert(pager_writeback_begin(&port, &m, 0, P, &out, 0, &n, &id) == LIMIT);
    assert(pager_writeback_begin(&port, &m, 0, P, &out, 1, &n, &id) == OK);
    assert(n == 1 && out.data[0] == 72);
    assert(space_translate(&a, va, VM_WRITE, &pa) == DENIED);
    assert(space_translate(&b, other, VM_WRITE, &pa) == DENIED);
    *access_page(&b, other, VM_WRITE) = 73;
    assert(pager_writeback_end(&port, id, true) == OK);
    assert(pager_writeback_end(&port, id, true) == CANCELLED);
    assert(pager_writeback_begin(&port, &m, 0, P, &out, 1, &n, &id) == OK);
    assert(out.data[0] == 73 && pager_writeback_end(&port, id, false) == OK);
    assert(pager_writeback_begin(&port, &m, 0, P, &out, 1, &n, &id) == OK);
    assert(pager_writeback_end(&port, id, true) == OK);
    assert(memory_discard(&m, 0, P) == OK);
    assert(space_fault(&a, va, VM_READ, &id) == AGAIN);
    assert(pager_receive(&port, &req) == OK);
    assert(pager_detach(&port, &m, 0) == OK);
    assert(space_fault(&b, va, VM_READ, &same) == IO);
    assert(pager_attach(&port, &source, 0, 3 * P) == OK);
    assert(space_fault(&a, va, VM_READ, &same) == AGAIN && same != id);
    assert(pager_receive(&port, &req) == OK);
    assert(page_new(&ram, &owner, &f) == OK);
    assert(pager_supply(&port, id, f) == CANCELLED);
    assert(pager_supply(&port, same, f) == OK);
    assert(!cap_drop(&source));
    assert(space_destroy(&a) == OK && space_destroy(&b) == OK);
    assert(object_put(&port.object) && pager_reap(&port) == OK);
    assert(object_put(&m.object));
    assert(memory_reap(&m) == OK);
    vm_teardown();
}

static void private_tail(void)
{
    vm_setup();
    struct address_space parent, child;
    struct shared_memory m;
    struct capability cap;
    assert(space_create(&parent, &pool, &owner, NULL, 0, NULL) == OK);
    assert(space_create(&child, &pool, &owner, NULL, 0, NULL) == OK);
    assert(memory_create(&m, &pool, &owner, 2 * P) == OK);
    assert(cap_create(&m.object, R_READ, &cap) == OK);
    struct vm_region r = { .address = BASE, .length = 2 * P, .source = &cap,
                           .protection = RW, .ceiling = RW };
    uint64_t va, request;
    assert(space_map(&parent, &r, 1, &va) == DENIED);
    r.private = true;
    assert(space_map(&parent, &r, 1, &va) == OK);
    assert(space_map(&parent, &r, 1, &va) == BUSY && m.mappings == 1);
    assert(!cap_drop(&cap));
    assert(!*access_page(&parent, va, VM_READ));
    assert(!space_local(&parent, va, 1, false));
    *access_page(&parent, va + 4, VM_WRITE) = 90;
    assert(space_local(&parent, va, 1, true));
    *access_page(&parent, va + 56, VM_WRITE) = 73;
    *access_page(&parent, va + P, VM_WRITE) = 88;
    assert(space_clone(&parent, &child) == OK);
    assert(!space_local(&parent, va, 1, true) && !space_local(&child, va, 1, false));
    uint64_t used = owner.used.pages;
    owner.limit.pages = used + 1;
    assert(memory_resize(&m, 8) == QUOTA);
    assert(m.size == 2 * P && owner.used.pages == used);
    assert(*access_page(&parent, va + 56, VM_READ) == 73);
    owner.limit = TEST_BUDGET;
    assert(memory_resize(&m, 8) == OK);
    assert(*access_page(&child, va + 4, VM_READ) == 90);
    assert(space_fault(&parent, va + P, VM_READ, &request) == FAULT);
    *access_page(&child, va + 9, VM_WRITE) = 17;
    assert(memory_resize(&m, 2 * P) == OK);
    assert(!*access_page(&parent, va + 56, VM_READ));
    assert(!*access_page(&child, va + 9, VM_READ));
    assert(!*access_page(&parent, va + P, VM_READ));
    assert(space_destroy(&parent) == OK && m.mappings == 1);
    assert(space_aliases(&child, &m));
    assert(memory_resize(&m, 0) == OK);
    assert(space_fault(&child, va, VM_READ, &request) == FAULT);
    assert(space_destroy(&child) == OK && !m.mappings);
    assert(object_put(&m.object) && memory_reap(&m) == OK);
    vm_teardown();
}

static void shared_batch(void)
{
    vm_setup();
    struct shared_memory src, dst;
    struct capability from, to;
    struct pager port;
    struct address_space space;
    assert(memory_create(&src, &pool, &owner, 3 * P) == OK);
    assert(memory_create(&dst, &pool, &owner, 6 * P) == OK);
    assert(cap_create(&src.object, R_READ | R_WRITE | R_SHARE, &from) == OK);
    assert(cap_create(&dst.object, R_READ | R_WRITE | R_PAGER, &to) == OK);
    struct tlb_cpu cpu = {0};
    assert(space_create(&space, &pool, &owner, &cpu, 1, NULL) == OK);
    struct vm_region regions[] = {
        { .address = BASE, .length = 3 * P, .protection = RW, .ceiling = RW, .source = &from },
        { .address = 2 * BASE, .length = 6 * P, .protection = RW, .ceiling = RW, .source = &to },
    };
    uint64_t va[2], id, pending, pa;
    assert(space_map(&space, regions, 2, va) == OK);
    for (unsigned i = 0; i < 3; ++i)
        *access_page(&space, BASE + i * P, VM_WRITE) = 10 + i;

    assert(pager_create(&port, &pool, &owner, 2) == OK);
    assert(pager_attach(&port, &to, 0, 5 * P) == OK);
    assert(space_fault(&space, va[1], VM_READ, &id) == AGAIN);
    assert(space_fault(&space, va[1] + 2 * P, VM_READ, &pending) == AGAIN);
    struct page_request req;
    const uint64_t offsets[] = {2 * P, 0, P};
    const uint64_t invalid[] = {P, 1};
    assert(pager_share_batch(&port, id, &from, offsets, 3) == CANCELLED);
    assert(pager_receive(&port, &req) == OK && req.id == id);
    assert(pager_share_batch(&port, id, &from, offsets, 0) == INVALID);
    assert(pager_share_batch(&port, id, &from, offsets, PACHA_BATCH + 1) == INVALID);
    assert(pager_share_batch(&port, id, &to, offsets, 3) == DENIED);
    assert(pager_share_batch(&port, id, &from, invalid + 1, 1) == INVALID);

    /* 未受信の別要求はそのまま残す。供給元は各ページで再保護される。 */
    uint64_t epoch = space.epoch;
    assert(pager_share_batch(&port, id, &from, offsets, 3) == 2);
    assert(space.epoch == epoch);
    assert(pager_share_batch(&port, id, &from, offsets, 3) == CANCELLED);
    assert(*access_page(&space, va[1], VM_READ) == 12);
    assert(*access_page(&space, va[1] + P, VM_READ) == 10);
    assert(space_translate(&space, BASE, VM_WRITE, &pa) == DENIED);
    assert(space_translate(&space, BASE + 2 * P, VM_WRITE, &pa) == DENIED);
    assert(pager_receive(&port, &req) == OK && req.id == pending);

    /* 旧変換を使えるCPUがいれば、離脱の確認前に共有してはならない。 */
    assert(space_enter(&space, 0) == OK);
    assert(pager_share_batch(&port, pending, &from, invalid, 2) == AGAIN);
    assert(space.frozen && space.epoch > epoch);
    assert(space_leave(&space, 0, P) == OK);
    /* 不正な後続位置と接続範囲の末尾は、どちらも直前で打ち切る。 */
    assert(pager_share_batch(&port, pending, &from, invalid, 2) == 1);
    assert(*access_page(&space, va[1] + 2 * P, VM_READ) == 11);
    assert(space_fault(&space, va[1] + 3 * P, VM_READ, &id) == AGAIN);
    assert(pager_receive(&port, &req) == OK && req.id == id);
    assert(pager_share_batch(&port, id, &from, offsets, 3) == 2);
    assert(*access_page(&space, va[1] + 5 * P, VM_READ) == 0);

    assert(space_destroy(&space) == OK);
    assert(!cap_drop(&from) && !cap_drop(&to));
    assert(object_put(&port.object) && pager_reap(&port) == OK);
    assert(!object_put(&src.object));
    assert(object_put(&dst.object) && memory_reap(&dst) == OK);
    vm_teardown();
}

/* 同じ実体を別の番地と子空間にも置く。保護変更や移動のあとでも、
 * 再保護は全共有先に届き、私有化したページには届かないことを調べる。 */
static void shared_aliases(void)
{
    vm_setup();
    struct shared_memory src, dst;
    struct capability from, to;
    struct pager port;
    struct address_space parent, child;
    struct tlb_cpu cpu = {0};
    assert(memory_create(&src, &pool, &owner, P) == OK);
    assert(memory_create(&dst, &pool, &owner, P) == OK);
    assert(cap_create(&src.object, R_READ | R_WRITE | R_SHARE, &from) == OK);
    assert(cap_create(&dst.object, R_READ | R_WRITE | R_PAGER, &to) == OK);
    assert(pager_create(&port, &pool, &owner, 1) == OK);
    assert(pager_attach(&port, &to, 0, P) == OK);
    assert(space_create(&parent, &pool, &owner, NULL, 0, NULL) == OK);
    assert(space_create(&child, &pool, &owner, &cpu, 1, NULL) == OK);
    struct vm_region regions[] = {
        { .address = BASE, .length = P, .protection = RW, .ceiling = RW, .source = &from },
        { .address = BASE + P, .length = P, .protection = RW, .ceiling = RW, .source = &from },
        { .address = BASE + 2 * P, .length = P, .protection = RW, .ceiling = RW,
          .source = &from, .private = true },
        { .address = BASE + 3 * P, .length = P, .protection = RW, .ceiling = RW, .source = &to },
    };
    uint64_t va[4], id, pa;
    assert(space_map(&parent, regions, 4, va) == OK);
    assert(!*access_page(&parent, va[0], VM_READ));

    /* 既存の読取葉と未配置の葉の両方で、登録に失敗しても書込みを許さない。 */
    owner.limit.bytes = owner.used.bytes;
    assert(space_fault(&parent, va[0], VM_WRITE, &id) == QUOTA);
    assert(space_fault(&parent, va[1], VM_WRITE, &id) == QUOTA);
    assert(space_translate(&parent, va[0], VM_READ, &pa) == OK);
    assert(space_translate(&parent, va[0], VM_WRITE, &pa) == DENIED);
    assert(space_translate(&parent, va[1], VM_READ, &pa) == FAULT);
    owner.limit = TEST_BUDGET;
    *access_page(&parent, va[0], VM_WRITE) = 1;
    *access_page(&parent, va[1], VM_WRITE) = 2;
    assert(*access_page(&parent, va[2], VM_READ) == 2);
    *access_page(&parent, va[2], VM_WRITE) = 3;

    /* 子の下位表 3 個と最初の登録まで許し、2 個目で巻き戻す。 */
    uint64_t used = owner.used.bytes;
    owner.limit.bytes = used + 3 * (4 * P + pool.tables.stride) + pool.write_aliases.stride;
    assert(space_clone(&parent, &child) == QUOTA);
    assert(owner.used.bytes == used);
    owner.limit = TEST_BUDGET;
    assert(space_clone(&parent, &child) == OK);
    assert(space_protect(&parent, va[1], P, VM_READ) == OK);
    assert(space_unmap(&child, va[0], P) == OK);
    assert(space_move(&child, va[1], 2 * BASE, P) == OK);
    *access_page(&parent, va[2], VM_WRITE) = 4;

    struct page_request req;
    assert(space_fault(&parent, va[3], VM_READ, &id) == AGAIN);
    assert(pager_receive(&port, &req) == OK);
    assert(space_enter(&child, 0) == OK);
    assert(pager_supply_fd(&port, id, &from, 0, true) == AGAIN);
    assert(space_leave(&child, 0, P) == OK);
    assert(pager_supply_fd(&port, id, &from, 0, true) == OK);
    assert(space_protect(&parent, va[1], P, RW) == OK);
    assert(space_translate(&parent, va[0], VM_WRITE, &pa) == DENIED);
    assert(space_translate(&parent, va[1], VM_WRITE, &pa) == DENIED);
    assert(space_translate(&child, 2 * BASE, VM_WRITE, &pa) == DENIED);
    assert(space_translate(&parent, va[2], VM_WRITE, &pa) == OK);
    assert(*access_page(&parent, va[3], VM_READ) == 2);
    assert(*access_page(&child, va[2], VM_READ) == 3);

    *access_page(&child, 2 * BASE, VM_WRITE) = 5;
    *access_page(&parent, va[3], VM_WRITE) = 6;
    struct write_page out;
    uint32_t count;
    assert(pager_writeback_begin(&port, &dst, 0, P, &out, 1, &count, &id) == OK);
    assert(count == 1 && out.data[0] == 6);
    assert(space_translate(&child, 2 * BASE, VM_WRITE, &pa) == DENIED);
    assert(space_translate(&parent, va[3], VM_WRITE, &pa) == DENIED);
    assert(pager_writeback_end(&port, id, true) == OK);
    assert(space_destroy(&child) == OK && space_destroy(&parent) == OK);
    assert(!cap_drop(&from) && !cap_drop(&to));
    assert(object_put(&port.object) && pager_reap(&port) == OK);
    assert(!object_put(&src.object));
    assert(object_put(&dst.object) && memory_reap(&dst) == OK);
    vm_teardown();
}

static void loan_and_wait(void)
{
    vm_setup();
    struct factory lender;
    factory_root(&lender, TEST_BUDGET);
    struct shared_memory src, dst;
    struct capability from, to;
    struct pager port;
    struct address_space space;
    assert(memory_create(&src, &pool, &lender, P) == OK);
    assert(memory_create(&dst, &pool, &owner, 2 * P) == OK);
    assert(cap_create(&src.object, R_READ | R_WRITE | R_SHARE, &from) == OK);
    assert(cap_create(&dst.object, R_READ | R_WRITE | R_PAGER, &to) == OK);
    assert(space_create(&space, &pool, &owner, NULL, 0, NULL) == OK);
    struct vm_region regions[] = {
        { .address = BASE, .length = P, .protection = RW, .ceiling = RW, .source = &from },
        { .address = BASE + P, .length = 2 * P, .protection = RW, .ceiling = RW, .source = &to },
    };
    uint64_t va[2], id, pending, pa, old;
    assert(space_map(&space, regions, 2, va) == OK);
    *access_page(&space, BASE, VM_WRITE) = 19;
    assert(space_translate(&space, BASE, VM_READ, &old) == OK);
    assert(pager_create(&port, &pool, &owner, 1) == OK);
    assert(pager_attach(&port, &to, 0, 2 * P) == OK);
    assert(space_fault(&space, va[1], VM_READ, &id) == AGAIN);
    assert(space_fault(&space, va[1] + P, VM_READ, &pending) == LIMIT);
    struct page_request req;
    assert(pager_receive(&port, &req) == OK && req.id == id);
    assert(pager_supply_fd(&port, id, &to, 0, false) == DENIED);
    assert(pager_supply_fd(&port, id, &from, 0, false) == OK);
    assert(space_fault(&space, BASE, VM_READ, &pending) == BUSY);
    assert(memory_resize(&src, 0) == BUSY);
    assert(*access_page(&space, va[1], VM_READ) == 19);
    assert(space_translate(&space, va[1], VM_READ, &pa) == OK && pa == old);
    assert(lender.used.pages == 1 && owner.used.pages == 0);
    assert(memory_discard(&dst, 0, P) == OK);
    assert(*access_page(&space, BASE, VM_READ) == 19);

    /* 直接引ける葉でも、共有後の最初の書込みを必ず fault にする。 */
    *access_page(&space, BASE, VM_WRITE) = 19;
    assert(space_fault(&space, va[1], VM_READ, &id) == AGAIN);
    assert(pager_receive(&port, &req) == OK);
    assert(pager_supply_fd(&port, id, &from, 0, true) == OK);
    assert(space_translate(&space, BASE, VM_WRITE, &pa) == DENIED);

    /* 同じ実体を再度供給しても、両方の共有先に変更が通知される。 */
    assert(space_fault(&space, va[1] + P, VM_READ, &id) == AGAIN);
    assert(pager_receive(&port, &req) == OK);
    assert(pager_supply_fd(&port, id, &from, 0, true) == OK);
    *access_page(&space, BASE, VM_WRITE) = 20;
    assert(*access_page(&space, va[1] + P, VM_READ) == 20);
    assert(memory_discard(&dst, 0, 2 * P) == BUSY);
    struct write_page both[2];
    uint32_t pages;
    uint64_t sequence;
    assert(pager_writeback_begin(&port, &dst, 0, 2 * P, both, 2, &pages, &sequence) == OK);
    assert(pages == 2 && both[0].data[0] == 20 && both[1].data[0] == 20);
    assert(pager_writeback_end(&port, sequence, true) == OK);
    assert(memory_discard(&dst, 0, 2 * P) == OK);

    /* DMA中も共有先だけを撤去できる。CPU固定・貸出・書戻しは別に検査する。 */
    struct page_pin dma = {0}, cpu_pin = {0};
    struct frame *frame = frame_at(pool.ram, access_page(&space, BASE, VM_READ));
    assert(page_pin_dma(frame, true, &dma) == OK);
    assert(space_fault(&space, va[1], VM_READ, &id) == AGAIN);
    assert(pager_receive(&port, &req) == OK);
    assert(pager_supply_fd(&port, id, &from, 0, false) == BUSY);
    assert(page_pin(frame, false, &cpu_pin) == OK);
    assert(pager_supply_fd(&port, id, &from, 0, true) == BUSY);
    assert(page_unpin(pool.ram, &cpu_pin) == OK);
    assert(pager_supply_fd(&port, id, &from, 0, true) == OK);
    assert(*access_page(&space, va[1], VM_READ) == 20);
    assert(pager_writeback_begin(&port, &dst, 0, P, both, 2, &pages, &sequence) == BUSY);
    assert(memory_resize(&src, 0) == BUSY);
    assert(memory_resize(&dst, 0) == OK);
    assert(page_pinned(frame) && !frame->shares);
    assert(page_unpin(pool.ram, &dma) == OK);
    assert(memory_resize(&dst, 2 * P) == OK);

    /* 逆引きも移動先へ引き継ぎ、古い葉に触れずに再保護する。 */
    *access_page(&space, BASE, VM_WRITE) = 19;
    assert(space_move(&space, BASE, 2 * BASE, P) == OK);
    assert(space_fault(&space, va[1], VM_READ, &id) == AGAIN);
    assert(pager_receive(&port, &req) == OK);
    assert(pager_supply_fd(&port, id, &from, 0, true) == OK);
    assert(space_translate(&space, 2 * BASE, VM_WRITE, &pa) == DENIED);
    assert(space_move(&space, 2 * BASE, BASE, P) == OK);
    assert(memory_resize(&src, 0) == BUSY && memory_resize(&dst, 4) == BUSY);
    assert(pager_release(&port, &to) == DENIED);
    struct capability manager = {&dst.object, R_RESIZE | R_PAGER};
    assert(pager_release(&port, &manager) == BUSY);
    *access_page(&space, BASE, VM_WRITE) = 41;
    assert(*access_page(&space, va[1], VM_READ) == 41);
    struct write_page page;
    uint32_t count;
    uint64_t batch;
    assert(pager_writeback_begin(&port, &dst, 0, P, &page, 1, &count, &batch) == OK);
    assert(count == 1 && page.data[0] == 41);
    *access_page(&space, va[1], VM_WRITE) = 42;
    assert(*access_page(&space, BASE, VM_READ) == 42);
    assert(pager_writeback_end(&port, batch, true) == OK);
    assert(memory_discard(&dst, 0, P) == BUSY);
    assert(pager_writeback_begin(&port, &dst, 0, P, &page, 1, &count, &batch) == OK);
    assert(count == 1 && page.data[0] == 42);
    assert(pager_writeback_end(&port, batch, true) == OK);
    assert(memory_discard(&dst, 0, P) == OK);
    *access_page(&space, BASE, VM_WRITE) = 19;

    struct task task;
    struct thread th;
    struct scheduler sched;
    struct cpu cpu;
    struct pager_waiter w = {0};
    uint64_t token;
    int result;
    sched_init(&sched, &cpu, 1);
    assert(task_create(&task, &owner) == OK);
    assert(thread_create(&th, &task, &owner, ALL_CPUS) == OK);
    assert(thread_add_start(&th) == OK && thread_start(&cpu, &th) == OK);
    thread_drop_start(&th);
    assert(sched_dispatch(&cpu, 0) == OK);
    assert(space_fault(&space, va[1], VM_READ, &id) == AGAIN);
    assert(wait_begin(&th, UINT64_MAX, &token) == OK);
    assert(pager_wait(&port, id, &w, &th, token) == OK);
    assert(wait_arm(&th, token, false, 0) == OK);
    assert(pager_receive(&port, &req) == OK);
    uint64_t save, completed;
    struct thread *ready;
    assert(sched_save(&cpu, PARK, 0, true, &save) == OK);
    assert(sched_saved(&cpu, save) == OK && th.state == BLOCKED);
    assert(pager_fail(&port, id, IO) == OK && !w.request);
    assert(pager_take_completion(&port, &ready, &completed) == OK);
    assert(ready == &th && completed == token && sched_wake(&cpu, ready) == OK);
    assert(pager_take_completion(&port, &ready, &completed) == AGAIN);
    assert(sched_dispatch(&cpu, 1) == OK);
    assert(wait_take(&th, token, &result) == OK && result == IO);
    assert(space_fault(&space, va[1] + P, VM_READ, &id) == AGAIN);
    assert(pager_receive(&port, &req) == OK);
    assert(memory_resize(&dst, P) == OK && pager_fail(&port, id, IO) == CANCELLED);
    assert(pager_detach(&port, &dst, 0) == OK);
    assert(pager_attach(&port, &to, 0, 2 * P) == OK);

    /* 古い供給が同じ番地の新しい匿名領域を書き換えないことを確かめる。 */
    assert(space_fault(&space, va[1], VM_READ, &id) == AGAIN);
    assert(pager_receive(&port, &req) == OK);
    struct vm_region replacement = { .address = va[1], .length = P, .private = true,
                                     .protection = RW, .ceiling = RW, .placement = VM_REPLACE };
    assert(space_map(&space, &replacement, 1, va) == OK);
    *access_page(&space, va[0], VM_WRITE) = 77;
    assert(pager_supply_fd(&port, id, &from, 0, false) == OK);
    assert(*access_page(&space, va[0], VM_READ) == 77);
    assert(task_exit(&task, 0) == OK);
    assert(sched_save(&cpu, EXIT_THREAD, 1, false, &id) == OK && sched_saved(&cpu, id) == OK);
    release_thread(&th);
    release_task(&task);
    assert(space_destroy(&space) == OK);
    assert(!cap_drop(&from) && !cap_drop(&to));
    assert(object_put(&port.object) && pager_reap(&port) == OK);
    assert(!object_put(&src.object));
    assert(object_put(&dst.object) && memory_reap(&dst) == OK);
    check_empty(&lender);
    vm_teardown();
}

static void compressed_fault(void)
{
    vm_setup();
    struct task task;
    struct thread th;
    struct scheduler sched;
    struct cpu cpu;
    struct address_space space;
    struct shared_memory memory;
    struct capability source;
    struct pager port;
    struct pager_waiter waiter = {0};
    sched_init(&sched, &cpu, 1);
    assert(task_create(&task, &owner) == OK);
    assert(space_create(&space, &pool, &owner, NULL, 0, NULL) == OK);
    assert(task_attach_space(&task, &space) == OK);
    assert(thread_create(&th, &task, &owner, ALL_CPUS) == OK);
    assert(thread_add_start(&th) == OK && thread_start(&cpu, &th) == OK);
    thread_drop_start(&th);
    assert(sched_dispatch(&cpu, 0) == OK);

    /* 2 MiBの圧縮領域の末尾だけをPagerに接続する。先頭で検索すると見つからない。 */
    assert(memory_create(&memory, &pool, &owner, 512 * P) == OK);
    assert(cap_create(&memory.object, R_READ | R_PAGER, &source) == OK);
    assert(pager_create(&port, &pool, &owner, 1) == OK);
    assert(pager_attach(&port, &source, 511 * P, P) == OK);
    struct vm_region r = { .address = BASE, .length = 512 * P, .source = &source,
                           .protection = VM_READ, .ceiling = VM_READ };
    uint64_t va, id;
    assert(space_map(&space, &r, 1, &va) == OK);
    va += 512 * P - 1;
    assert(space_fault(&space, va, VM_READ, &id) == AGAIN && id);
    assert(fault_wait(&th, va, id, &waiter) == OK);
    assert(fault_current(&waiter, va, VM_READ));
    assert(!fault_current(&waiter, va - P, VM_READ));
    assert(!fault_current(&waiter, va, VM_WRITE));

    /* CPUが退避するより前の切断でも、完了列にThreadの借用を残さない。 */
    assert(object_put(&port.object) && pager_reap(&port) == OK);
    int result;
    assert(!waiter.thread && wait_take(&th, th.wait.token, &result) == OK && result != OK);
    assert(task_exit(&task, 0) == OK);
    assert(sched_save(&cpu, EXIT_THREAD, 1, false, &id) == OK && sched_saved(&cpu, id) == OK);
    release_thread(&th);
    release_task(&task);
    assert(!cap_drop(&source));
    assert(object_put(&memory.object) && memory_reap(&memory) == OK);
    vm_teardown();
}

void test_pager(void)
{
    compressed_fault();
    shared_writeback();
    private_tail();
    shared_batch();
    shared_aliases();
    loan_and_wait();
}
