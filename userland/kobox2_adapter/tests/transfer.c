/* SPDX-License-Identifier: MIT */
#include <pacha/channel.h>
#include <errno.h>
#include <stdio.h>
#include "../bootstrap.h"
#include "../runtime_native.h"
#include "../signal_native.h"
#include "../image_native.h"
#include "../pager_native.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "Transfer failed at line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static atomic_uint started;
static uintptr_t self;
static _Alignas(16) char alternate[16384];
static atomic_uint delivered;
static int port, ram;
static _Noreturn void supply(void)
{
    for (int i = 0; i < 2; i++) {
        struct ph_page_request request;
        int rc;
        do rc = ph_pager_receive(port, &request); while (rc == -EAGAIN);
        if (rc || request.cookie != 77 || request.offset ||
            ph_pager_supply(port, request.id, ram, i)) ph_exit(11);
    }
    ph_exit_thread();
}

static int shared_pages(void)
{
    ram = ph_ram_create(8192);
    port = ph_pager_open();
    CHECK(ram >= 0 && port >= 0);
    int fd = ph_view_create(port, 77, 1, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_MAP_EXEC);
    CHECK(fd >= 0);
    long direct = ph_window_reserve(0, 8192);
    long window = ph_window_reserve(0, 4096);
    const unsigned rw = PACHA_VM_READ | PACHA_VM_WRITE;
    CHECK(direct > 0 && window > 0);
    CHECK(ph_map_ram(ram, direct, 0, 8192, rw) == direct);
    CHECK(ph_map_ram(fd, window, 0, 4096, rw) == window);
    volatile unsigned char *source = (void *)direct, *view = (void *)window;
    source[0] = 17;
    source[4096] = 31;
    void *stack;
    CHECK(!ph_allocate_private(65536, &stack));
    int thread = ph_new_thread((uintptr_t)supply, (uintptr_t)stack + 65536 - 8, self);
    CHECK(thread >= 0 && !ph_start_thread(thread));
    CHECK(view[0] == 17);
    CHECK(ph_view_retire(port, fd, 0) == -EBUSY);
    view[0] = 18;
    CHECK(source[0] == 18 && ph_view_discard(fd, 1) == -EBUSY);
    uint64_t bits = 0;
    CHECK(!ph_view_dirty(port, fd, 1, &bits) && bits == 1);
    bits = 0;
    CHECK(!ph_view_dirty(port, fd, 1, &bits) && !bits);
    source[0] = 22;
    CHECK(view[0] == 22 && !ph_view_dirty(port, fd, 1, &bits) && bits == 1);
    CHECK(!ph_view_discard(fd, 1));
    CHECK(view[0] == 31);
    CHECK(!ph_join_thread(thread));
    CHECK(!ph_unmap(stack, 65536));
    CHECK(!ph_unmap((void *)window, 4096));
    CHECK(!ph_view_retire(port, fd, 0));
    CHECK(!ph_pager_close(port));
    CHECK(!ph_unmap((void *)direct, 8192));
    CHECK(!pacha_sys_fd_close(ram));
    return 0;
}


static void handle(struct pacha_signal_frame *frame)
{
    ph_redirect_signal(frame, 0);
}

void ph_resume_interruption(struct ph_interruption *record)
{
    if (record->frame.vector == 6) {
        record->frame.context.rip += 2;
        atomic_fetch_or(&delivered, 1);
    } else if (record->frame.vector == 3) {
        /* INT3の保存RIPは命令の直後。別のソフトウェア割込みは引き続き拒否する。 */
        if ((uintptr_t)record->frame.context.rip != record->frame.context.rax) ph_exit(10);
        atomic_fetch_or(&delivered, 4);
    } else if (record->frame.vector == 13 && record->frame.error == ((0x20 << 3) | 2)) {
        record->frame.context.rip += 2;
        atomic_fetch_or(&delivered, 8);
    } else if (record->frame.signal.number == 12) {
        atomic_fetch_or(&delivered, 2);
    } else {
        ph_exit(9);
    }
}

static _Noreturn void worker(void)
{
    uintptr_t value;
    __asm__ volatile("mov %%fs:0, %0" : "=r"(value));
    if (ph_install_handler(handle, (uintptr_t)(alternate + sizeof alternate))) ph_exit(8);
    __asm__ volatile("ud2; lea 1f(%%rip), %%rax; int3; 1: int $0x20" ::: "rax", "memory");
    atomic_store(&started, value == (uintptr_t)&self ? 1 : 2);
    ph_wake_all(&started);
    while (atomic_load(&delivered) != 15) ph_yield_thread();
    ph_exit_thread();
}

static int image_aliases(void)
{
    /* 1回の上限より多い非連続ページを逆順で写像し、別名越しの更新を確認する。 */
    enum { pages = 33, bytes = 4096 * pages };
    int fd = ph_ram_create(bytes);
    CHECK(fd >= 0);
    long direct = ph_window_reserve(0, bytes);
    long window = ph_window_reserve(0, bytes);
    CHECK(direct > 0 && window > 0 && direct != window);
    const unsigned rw = PACHA_VM_READ | PACHA_VM_WRITE;
    CHECK(ph_map_ram(fd, direct, 0, bytes, rw) == direct);
    uint64_t indices[pages];
    volatile unsigned char *source = (void *)direct;
    volatile unsigned char *view = (void *)window;
    for (int i = 0; i < pages; ++i) {
        source[i * 4096] = i + 1;
        indices[i] = pages - i - 1;
    }
    CHECK(!ph_map_pages(fd, window, indices, pages, rw));
    for (int i = 0; i < pages; ++i) CHECK(view[i * 4096] == pages - i);
    view[0] = 42;
    CHECK(source[bytes - 4096] == 42);
    CHECK(!ph_set_access(window, bytes, PACHA_VM_READ));
    CHECK(ph_window_reset(window, bytes) == window);
    CHECK(!ph_drop_ram(fd, bytes - 4096, 4096));
    CHECK(!source[bytes - 4096]);
    CHECK(!ph_unmap((void *)window, bytes));
    CHECK(!ph_unmap((void *)direct, bytes));
    CHECK(!pacha_sys_fd_close(fd));
    return 0;
}

int main(void)
{
    struct pacha_table_info before, after;
    CHECK(!pacha_sys_fd_table((struct pacha_value){0}, &before));
    CHECK(!image_aliases());
    void *base = NULL;
    CHECK(!ph_allocate_private(4096, &base));
    atomic_uint *word = base;
    atomic_init(word, 1);
    CHECK(!ph_wait_word(word, 0));
    struct ph_clock_scale scale;
    CHECK(!ph_clock_scale(&scale) && scale.ticks_per_ms);
    uint64_t start, end;
    CHECK(!ph_read_clock(PACHA_MONOTONIC, &start));
    CHECK(!ph_wait_until(word, 1, start + 1000000));
    CHECK(!ph_read_clock(PACHA_MONOTONIC, &end) && end >= start + 1000000);
    CHECK(!ph_wake_all(word));
    CHECK(!ph_unmap(base, 4096));
    self = (uintptr_t)&self;
    CHECK(!shared_pages());
    void *stack = NULL;
    CHECK(!ph_allocate_private(65536, &stack));
    CHECK(!ph_guard_page(stack));
    /* C関数の入口では呼出元の戻り番地の分だけRSPを下げる。 */
    int thread = ph_new_thread((uintptr_t)worker, (uintptr_t)stack + 65536 - 8, self);
    if (thread < 0) fprintf(stderr, "Thread creation failed: %d\n", thread);
    CHECK(thread >= 0);
    CHECK(!ph_start_thread(thread));
    while (!atomic_load(&started)) CHECK(!ph_wait_word(&started, 0));
    CHECK(atomic_load(&started) == 1);
    CHECK(atomic_load(&delivered) == 13);
    CHECK(!ph_notify_thread(thread, 12));
    CHECK(!ph_join_thread(thread));
    CHECK(atomic_load(&delivered) == 15);
    CHECK(!ph_unmap(stack, 65536));
    struct pacha_pair pair;
    CHECK(!ipc_pair(4, PH_IPC_CHANNEL_RIGHTS, PH_IPC_CHANNEL_RIGHTS, &pair));
    struct ph_ipc tx = {0}, rx = {0};
    CHECK(!ph_ipc_init(&tx, pair.first, 1));
    CHECK(!ph_ipc_init(&rx, pair.second, 1));

    /* キューに積んだ時点から、受信後のFDを閉じるまで通常の回収を拒否する。 */
    int pager = ph_pager_open();
    CHECK(pager >= 0);
    int view = ph_view_create(pager, 7, 1, PACHA_R_TRANSFER | PACHA_R_READ | PACHA_R_INSPECT);
    CHECK(view >= 0);
    struct ph_ipc_packet sent = {.operation = 1, .generation = 1, .fd_count = 1,
        .fds = {{view, PACHA_R_READ | PACHA_R_INSPECT}}};
    struct ph_ipc_packet received = {0};
    CHECK(!ph_ipc_send(&tx, &sent));
    CHECK(ph_view_retire(pager, view, 0) == -EBUSY);
    CHECK(!ph_ipc_receive(&rx, 1, &received) && received.fd_count == 1);
    CHECK(ph_view_retire(pager, view, 0) == -EBUSY);
    CHECK(!ph_view_retire(pager, view, 1));
    struct pacha_fd_info info;
    CHECK(!pacha_sys_fd_inspect(received.fds[0].fd, &info) && info.rights == (PACHA_R_READ | PACHA_R_INSPECT));
    CHECK(!ph_ipc_packet_release(&received));
    CHECK(!ph_pager_close(pager));

    /* 送信元は借用し、受け手に渡す権限から書込みと再転送を外す。 */
    struct ph_bootstrap_item items[3];
    for (unsigned i = 0; i < 3; ++i) {
        struct pacha_alloc alloc = {{PACHA_NO_FD, 0,
            PH_BOOTSTRAP_BLOB_RIGHTS | PACHA_R_WRITE | PACHA_R_TRANSFER}, 4096};
        int fd = pacha_sys_memory_create(alloc);
        CHECK(fd >= 0);
        items[i] = (struct ph_bootstrap_item){{fd, PH_BOOTSTRAP_BLOB_RIGHTS}, 128 + i};
    }
    struct ph_bootstrap_sender sender = {0};
    struct ph_bootstrap_receiver receiver = {0};
    CHECK(!ph_bootstrap_sender_init(&sender, 1, items, 1, 0));
    CHECK(!ph_bootstrap_receiver_init(&receiver, 1, 1, 0));
    while (!sender.finished) {
        CHECK(!ph_bootstrap_send_next(&sender, &tx));
        CHECK(!ph_bootstrap_receive_next(&receiver, &rx));
    }
    CHECK(receiver.complete && receiver.received == 3);
    CHECK(!ph_bootstrap_release(&receiver));
    for (unsigned i = 0; i < 3; ++i)
        CHECK(!pacha_sys_fd_close(items[i].capability.fd));

    CHECK(!ph_ipc_notify(&(struct ph_ipc_notice){tx.fd}));
    CHECK(!ph_ipc_notify_consume(rx.fd));
    CHECK(ph_ipc_notify_consume(rx.fd) == -EAGAIN);
    uint64_t now;
    CHECK(!ph_ipc_now(&now));
    struct ph_ipc_packet empty = {0};
    CHECK(ph_ipc_receive_wait(&rx, 1, &empty, now + 1000000) == -EAGAIN);
    CHECK(!ph_ipc_destroy(&tx, 1));
    CHECK(!ph_ipc_destroy(&rx, 1));
    CHECK(!pacha_sys_fd_table((struct pacha_value){0}, &after));
    CHECK(before.free == after.free);
    puts("Kobox2 transfer passed");
    return 0;
}
