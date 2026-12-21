#include "device.h"
#include "../kobox2_adapter/device_pci.h"

enum { BUS = 1, EDU = 0x11e81234, E1000E = 0x10d38086, PCI_TEST = 0x00051b36, QEMU_NVME = 0x00101b36 };
static const uint64_t rights = PACHA_R_INSPECT | PACHA_R_MAP | PACHA_R_CONFIG | PACHA_R_IRQ;

void close_fd(int fd)
{
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, fd, EMPTY, EMPTY) == 0);
}

int operation(int fd, unsigned op, uint64_t value)
{
    struct pacha_value a = {value};
    return invoke(PACHA_SYS_DEVICE, op, fd, INPUT(a), EMPTY);
}

static struct pacha_resource inspect(int fd, unsigned index)
{
    struct pacha_value a = {index};
    struct pacha_resource r;
    REQUIRE(invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_INSPECT, fd, INPUT(a), OUTPUT(r)) == 0);
    return r;
}

uint64_t now(void)
{
    struct pacha_value clock = {PACHA_MONOTONIC};
    struct pacha_time t;
    REQUIRE(invoke(PACHA_SYS_TIME, PACHA_TIME_READ, NONE, INPUT(clock), OUTPUT(t)) == 0);
    return t.ns;
}

void check_master(int fd, int enabled)
{
    struct pacha_access a = {.space = PACHA_PCI_CONFIG, .offset = 4, .width = 2};
    struct pacha_value command;
    REQUIRE(invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_ACCESS, fd, INPUT(a), OUTPUT(command)) == 0);
    REQUIRE(((command.value & 4) != 0) == enabled);
}

static void test_access(int fd, uint32_t id)
{
    struct pacha_access a = {.space = PACHA_PCI_CONFIG, .width = 4};
    struct pacha_value out;
    REQUIRE(invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_ACCESS, fd, INPUT(a), OUTPUT(out)) == 0);
    REQUIRE(out.value == id);
    a = (struct pacha_access){4, 7, PACHA_PCI_CONFIG, 2, 1, 0};
    REQUIRE(invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_ACCESS, fd, INPUT(a), OUTPUT(out)) == PACHA_DENIED);
    check_master(fd, 0);
    a = (struct pacha_access){0xcf8, 0, PACHA_PORT_IO, 4, 1, 0};
    REQUIRE(invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_ACCESS, fd, INPUT(a), OUTPUT(out)) == PACHA_DENIED);
    if (id == E1000E) {
        struct pacha_resource io = inspect(fd, 2);
        REQUIRE(io.kind == PACHA_IO_BAR);
        a.offset = io.start;
        a.value = 8;
        REQUIRE(invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_ACCESS, fd, INPUT(a), OUTPUT(out)) == 0);
        a.write = 0;
        REQUIRE(invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_ACCESS, fd, INPUT(a), OUTPUT(out)) == 0);
        REQUIRE(out.value == 8);
    }
}

static volatile uint32_t *registers(int fd, uint32_t id, uint64_t address)
{
    struct pacha_resource bar = inspect(fd, 0);
    uint64_t bytes = id == QEMU_NVME ? 2 * PAGE : PAGE;
    REQUIRE(bar.kind == PACHA_MMIO_BAR && bar.bytes >= bytes);
    struct pacha_mmio a = {{NONE, 0, PACHA_R_READ | PACHA_R_WRITE}, {0, bytes}, PACHA_UC};
    REQUIRE(invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_MMIO, fd, INPUT(a), EMPTY) == PACHA_DENIED);
    if (id == E1000E) {
        struct pacha_resource table = inspect(fd, 3);
        REQUIRE(table.attributes & PACHA_KERNEL_PAGES);
        a.range.address = table.start;
        REQUIRE(invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_MMIO, fd, INPUT(a), EMPTY) == PACHA_DENIED);
    }
    a.range.address = bar.start;
    int view = invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_MMIO, fd, INPUT(a), EMPTY);
    REQUIRE(view >= 0);
    struct pacha_mapping m = {
        .address = address, .bytes = bytes, .source = view,
        .protection = PACHA_VM_READ | PACHA_VM_WRITE, .ceiling = 7,
    };
    struct pacha_list list = {(uintptr_t)&m, 1};
    uint64_t va;
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, SELF, INPUT(list), OUTPUT(va)) == PACHA_DENIED);
    m.ceiling = m.protection;
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, SELF, INPUT(list), OUTPUT(va)) == 0);
    close_fd(view);
    REQUIRE(va == m.address);
    return (volatile uint32_t *)(uintptr_t)va;
}

static void raise_irq(volatile uint32_t *reg, uint32_t id)
{
    if (id == EDU) {
        reg[0x60 / 4] = 0x20;
        REQUIRE(reg[0x24 / 4] & 0x20);
    } else {
        /* RXQ0の原因をMSI-Xの項目1へ向ける。実際のパケットやDMAは不要。 */
        reg[0xe4 / 4] = 0x9;
        reg[0xd0 / 4] = 1 << 20;
        reg[0xc8 / 4] = 1 << 20;
    }
}

static void receive_irq(int ep, int irq, volatile uint32_t *reg, uint32_t id)
{
    struct pacha_take take = {0x80, now() + 1000000000};
    struct pacha_value out;
    REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_TAKE, ep, INPUT(take), OUTPUT(out)) == 0);
    REQUIRE(out.value == take.mask);
    if (id == EDU) {
        reg[0x64 / 4] = 0x20;
        REQUIRE(!reg[0x24 / 4]);
    } else {
        REQUIRE(reg[0xc0 / 4] & (1 << 20));
        reg[0xd8 / 4] = 1 << 20;
        reg[0xc0 / 4] = 1 << 20;
        /* EITRの遅延分が原因の消去後にも届く。通知ビットは合流するので、
         * 到着件数を読み、確認中に増えた分も次の割込み試験までに排出する。 */
        int count = operation(irq, PACHA_DEVICE_ACK, 0);
        REQUIRE(count > 0);
        for (;;) {
            while (count > 0)
                count = operation(irq, PACHA_DEVICE_ACK, count);
            REQUIRE(count == 0);
            take.deadline = now() + 2000000;
            int rc = invoke(PACHA_SYS_IPC, PACHA_IPC_TAKE, ep, INPUT(take), OUTPUT(out));
            count = operation(irq, PACHA_DEVICE_ACK, 0);
            if (rc == PACHA_TIMEOUT && count == 0)
                return;
            REQUIRE(rc == 0 || rc == PACHA_TIMEOUT);
        }
    }
    REQUIRE(operation(irq, PACHA_DEVICE_ACK, 0) == 1);
    REQUIRE(operation(irq, PACHA_DEVICE_ACK, 2) == PACHA_INVALID);
    REQUIRE(operation(irq, PACHA_DEVICE_ACK, 1) == 0);
}

void route_irq(int irq, int ep)
{
    struct pacha_route target = {ep, 0, 0x80};
    uint64_t end = now() + 1000000000;
    int result;
    do {
        result = invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_ROUTE, irq, INPUT(target), EMPTY);
    } while (result == PACHA_AGAIN && now() < end);
    REQUIRE(result == 0);
}

static struct driver receive_device(int endpoint)
{
    /* 起動Taskの列挙権を継承せず、キューから届いた一台のFDだけで動作する。 */
    struct pacha_fd_info info;
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_INSPECT, BUS, EMPTY, OUTPUT(info)) == PACHA_BAD_FD);
    struct pacha_receive receive = {64, 1, PACHA_FOREVER};
    struct pacha_delivery d;
    REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_RECEIVE, endpoint, INPUT(receive), OUTPUT(d)) == 0);
    REQUIRE(d.message.count == 1 && d.message.size == 2);
    int fd = d.message.fd[0];
    unsigned mode = d.message.data[0], flags = d.message.data[1];
    uint32_t id = mode == PACHA_MSIX ? E1000E : EDU;
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_INSPECT, fd, EMPTY, OUTPUT(info)) == 0);
    REQUIRE(info.type == PACHA_DEVICE && info.rights == (rights | (flags & USE_DMA ? PACHA_R_DMA : 0)));
    test_access(fd, id);
    volatile uint32_t *reg = registers(fd, id, 0x3000000);
    if (id == EDU) {
        REQUIRE(reg[0] == 0x010000ed);
        /* 前のドライバが残したEDU内部の要求は、BMEを許す前に排出する。 */
        wait_edu_idle(reg);
        reg[1] = 0xdeadbeef;
        REQUIRE(reg[1] == 0x21524110);
    }
    struct pacha_alloc a = {{NONE, 0, PACHA_R_CONFIG | PACHA_R_WAIT},
                             mode == PACHA_MSIX ? PACHA_MSIX_ENTRY(1) : mode};
    int irq = invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_IRQ, fd, INPUT(a), EMPTY);
    REQUIRE(irq >= 0);
    REQUIRE(invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_IRQ, fd, INPUT(a), EMPTY) == PACHA_BUSY);
    REQUIRE(operation(fd, PACHA_DEVICE_QUIESCE, PACHA_RETIRE) == PACHA_BUSY);
    a = (struct pacha_alloc){{NONE, 0, PACHA_R_SEND | PACHA_R_WAIT}, 1};
    int ep = invoke(PACHA_SYS_IPC, PACHA_IPC_ENDPOINT, NONE, INPUT(a), EMPTY);
    REQUIRE(ep >= 0);
    return (struct driver){.fd = fd, .irq = irq, .ep = ep, .id = id, .mode = mode, .flags = flags, .reg = reg};
}

static _Noreturn void driver(int endpoint)
{
    const struct driver d = receive_device(endpoint);
    for (unsigned i = 0; i < 2; ++i) {
        route_irq(d.irq, d.ep);
        check_master(d.fd, d.mode != PACHA_INTX);
        REQUIRE(operation(d.irq, PACHA_DEVICE_ACK, 0) == 0);
        for (unsigned j = 0; j < 2; ++j) {
            raise_irq(d.reg, d.id);
            receive_irq(d.ep, d.irq, d.reg, d.id);
        }
        if (!i) {
            REQUIRE(operation(d.irq, PACHA_DEVICE_QUIESCE, PACHA_IRQ_PAUSE) == 0);
            check_master(d.fd, 0);
        }
    }
    if (d.flags & USE_DMA)
        test_dma(&d);
    if (d.flags & FORCE_EXIT) {
        /* 経路も写像も使用中のまま親に制御を返す。終了要求は待機登録の前後どちらでもよい。 */
        struct pacha_value ready = {1};
        REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_NOTIFY, endpoint, INPUT(ready), EMPTY) == 0);
        struct pacha_take wait = {0x80, PACHA_FOREVER};
        invoke(PACHA_SYS_IPC, PACHA_IPC_TAKE, d.ep, INPUT(wait), OUTPUT(ready));
        finish(__LINE__);
    }
    /* INTxは明示的に回収し、MSIとMSI-Xは経路と写像を残してTask終了時の回収を調べる。 */
    if (d.mode == PACHA_INTX) {
        REQUIRE(operation(d.irq, PACHA_DEVICE_QUIESCE, PACHA_RETIRE) == 0);
        REQUIRE(operation(d.irq, PACHA_DEVICE_ACK, 0) == PACHA_CLOSED);
        REQUIRE(operation(d.fd, PACHA_DEVICE_QUIESCE, PACHA_RETIRE) == PACHA_BUSY);
        struct pacha_range r = {(uintptr_t)d.reg, PAGE};
        REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_UNMAP, SELF, INPUT(r), EMPTY) == 0);
        REQUIRE(operation(d.fd, PACHA_DEVICE_QUIESCE, PACHA_RETIRE) == 0);
    }
    finish(0);
}

static int claim_with(uint64_t id, uint64_t request)
{
    struct pacha_alloc a = {{NONE, 0, request | PACHA_R_TRANSFER}, id};
    return invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_CLAIM, BUS, INPUT(a), EMPTY);
}

static int claim(uint64_t id)
{
    return claim_with(id, rights);
}

static void check_wide_bar(uint64_t id)
{
    int fd = claim(id);
    REQUIRE(fd >= 0);
    struct pacha_resource bar = inspect(fd, 2);
    REQUIRE(bar.kind == PACHA_MMIO_BAR && bar.start > UINT32_MAX && bar.bytes == (8 << 20));
    REQUIRE(bar.attributes == (PACHA_BAR_64 | PACHA_PREFETCH));
    struct pacha_value lo, hi;
    struct pacha_access a = {.space = PACHA_PCI_CONFIG, .offset = 0x18, .width = 4};
    REQUIRE(invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_ACCESS, fd, INPUT(a), OUTPUT(lo)) == 0);
    a.offset += 4;
    REQUIRE(invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_ACCESS, fd, INPUT(a), OUTPUT(hi)) == 0);
    REQUIRE(bar.start == ((hi.value << 32) | (lo.value & ~15u)));
    struct pacha_mmio view = {{NONE, 0, PACHA_R_READ}, {bar.start + bar.bytes - PAGE, PAGE}, PACHA_UC};
    int last = invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_MMIO, fd, INPUT(view), EMPTY);
    REQUIRE(last >= 0);
    close_fd(last);
    view.range.address += PAGE;
    REQUIRE(invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_MMIO, fd, INPUT(view), EMPTY) == PACHA_DENIED);
    close_fd(fd);
}

static void delegate(uint64_t id, unsigned mode, unsigned flags)
{
    int cancel = flags & FORCE_EXIT;
    uint64_t granted = rights | (flags & USE_DMA ? PACHA_R_DMA : 0);
    int fd = claim_with(id, granted);
    REQUIRE(fd >= 0 && claim(id) == PACHA_BUSY);
    struct pacha_pair_create pair = {{{NONE, 0, PACHA_R_SEND | PACHA_R_WAIT}, 1},
                                     PACHA_R_RECV | PACHA_R_SEND};
    _Alignas(8) struct pacha_pair ends;
    REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_PAIR, NONE, INPUT(pair), OUTPUT(ends)) == 0);
    struct pacha_create clone = {NONE, 0, PACHA_R_SPAWN | PACHA_R_INSPECT};
    int child = invoke(PACHA_SYS_TASK, PACHA_TASK_CLONE, SELF, INPUT(clone), EMPTY);
    REQUIRE(child >= 0);
    struct pacha_message m = {.size = 2, .data = {mode, flags}, .count = 1, .fd = {fd}, .rights = {granted}};
    REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_SEND, ends.first, INPUT(m), EMPTY) == 0);
    close_fd(fd);
    REQUIRE(claim(id) == PACHA_BUSY);
    int worker = spawn_on(child, (uintptr_t)driver, 0x7f8000, ends.second, cpu_count() > 1 ? 2 : 1);
    if (cancel) {
        struct pacha_take take = {1, now() + 5000000000};
        struct pacha_value ready;
        REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_TAKE, ends.first, INPUT(take), OUTPUT(ready)) == 0);
        REQUIRE(ready.value == 1 && claim(id) == PACHA_BUSY);
        _Alignas(8) struct pacha_reason reason = {PACHA_CANCELLED, 0};
        REQUIRE(invoke(PACHA_SYS_THREAD, PACHA_THREAD_KILL, worker, INPUT(reason), EMPTY) == 0);
    }
    join(worker, cancel ? PACHA_CANCELLED : 0);
    /* 終了結果を参照する親のTask FDが、装置の旧写像を引き留めてはいけない。 */
    uint64_t end = now() + 1000000000;
    do {
        fd = claim(id);
    } while (fd == PACHA_BUSY && now() < end);
    REQUIRE(fd >= 0);
    struct pacha_value old = {0x3000000};
    struct pacha_region region;
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_QUERY, child, INPUT(old), OUTPUT(region)) == PACHA_CLOSED);
    struct pacha_task_info info;
    REQUIRE(invoke(PACHA_SYS_TASK, PACHA_TASK_INSPECT, child, EMPTY, OUTPUT(info)) == 0);
    REQUIRE(info.result == (cancel ? PACHA_CANCELLED : 0));
    close_fd(child);
    close_fd(ends.first);
    close_fd(ends.second);
    close_fd(fd);
}

static void test_interrupts(struct pacha_resource r)
{
    int fd = claim(r.id);
    REQUIRE(fd >= 0);
    REQUIRE(operation(fd, PACHA_DEVICE_ENABLE, 1) == PACHA_DENIED);
    if (r.start == E1000E) {
        struct pacha_value ext;
        struct pacha_access a = {.space = PACHA_PCI_CONFIG, .offset = 256, .width = 4};
        REQUIRE(r.bytes == 4096);
        REQUIRE(invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_ACCESS, fd, INPUT(a), OUTPUT(ext)) == 0);
    }
    struct pacha_resource irq = inspect(fd, PACHA_IRQ_INFO);
    struct pacha_resource dma = inspect(fd, PACHA_DMA_INFO);
    REQUIRE(dma.kind == PACHA_DMA_WINDOW);
    unsigned flags = dma.bytes ? USE_DMA : 0;
    for (unsigned mode = PACHA_INTX; mode <= PACHA_MSIX; mode <<= 1) {
        if (irq.attributes & mode)
            continue;
        struct pacha_alloc a = {{NONE, 0, PACHA_R_WAIT}, mode};
        REQUIRE(invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_IRQ, fd, INPUT(a), EMPTY) == PACHA_DENIED);
    }
    close_fd(fd);
    if (!flags) {
        REQUIRE(claim_with(r.id, rights | PACHA_R_DMA) == PACHA_DENIED);
    } else if (r.start == E1000E) {
        /* IRQとDMAの可否は別々に決まる。MSI-Xを使わない構成でも取得を確認し、
         * DMA権を持つだけで送信が有効になっていないことを確かめる。 */
        fd = claim_with(r.id, rights | PACHA_R_DMA);
        REQUIRE(fd >= 0);
        check_master(fd, 0);
        close_fd(fd);
    }
    if (r.start == EDU) {
        if (irq.attributes & PACHA_INTX) {
            delegate(r.id, PACHA_INTX, flags | FORCE_EXIT);
            delegate(r.id, PACHA_INTX, flags);
        }
        if (irq.attributes & PACHA_MSI)
            delegate(r.id, PACHA_MSI, flags);
    } else if (irq.attributes & PACHA_MSIX) {
        delegate(r.id, PACHA_MSIX, 0);
    }
}

void test_devices(void)
{
    /* 実機にも同じPCI IDのNICがある。試験用のEDUがあるときだけ装置を取得する。
     * NICとEDUの列挙順はスロットやブリッジの位置で変わる。 */
    struct pacha_cursor cursor = {PACHA_PCI, 0};
    struct pacha_resource edu = {0}, second = {0}, nic = {0}, wide = {0}, nvme = {0};
    do {
        struct pacha_resource r;
        int rc = invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_LIST, BUS, INPUT(cursor), OUTPUT(r));
        if (rc == PACHA_AGAIN && !cursor.cursor)
            return;
        REQUIRE(rc == 0 && r.kind == PACHA_PCI);
        switch (r.start) {
        case EDU:
            if (edu.kind)
                second = r;
            else
                edu = r;
            break;
        case E1000E: nic = r; break;
        case PCI_TEST: wide = r; break;
        case QEMU_NVME: nvme = r; break;
        }
        cursor.cursor = r.next;
    } while (cursor.cursor);
    if (!edu.kind)
        return;
    test_interrupts(edu);
    if (nic.kind)
        test_interrupts(nic);
    if (wide.kind)
        check_wide_bar(wide.id);
    if (nvme.kind) {
        int fd = claim_with(nvme.id, rights | PACHA_R_DMA);
        REQUIRE(fd >= 0);
        struct pacha_range bars = {0x3000000, 2 * PAGE};
        struct ph_pci pci = {0};
        struct ph_pci_mapping slot;
        struct ph_pci_config config = {
            .device_fd = fd, .task_fd = SELF, .generation = 1,
            .reservation = (void *)bars.address, .reservation_size = bars.bytes,
            .mappings = &slot, .mapping_capacity = 1,
        };
        REQUIRE(ph_pci_init(&pci, &config) == 0 && pci.native_device == nvme.id);
        REQUIRE(pci.host.window_count && pci.host.windows[0].length >= bars.bytes);
        REQUIRE(pci.host.memory_map(&pci, config.reservation, pci.host.windows[0].start,
            bars.bytes, KOBOX_LINUX_MEMORY_READ | KOBOX_LINUX_MEMORY_WRITE, KOBOX_MMIO_UC) == 0);
        test_nvme(fd, config.reservation);
        REQUIRE(ph_pci_revoke(&pci, 1) == 0);
        REQUIRE(pci.host.memory_unmap(&pci, config.reservation, bars.bytes) == 0);
        REQUIRE(ph_pci_destroy(&pci) == 0);
        REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_UNMAP, SELF, INPUT(bars), EMPTY) == 0);
        close_fd(fd);
    }
    if (second.kind) {
        int fd[2];
        fd[0] = claim_with(edu.id, rights | PACHA_R_DMA);
        if (fd[0] == PACHA_DENIED)
            return;
        REQUIRE(fd[0] >= 0);
        fd[1] = claim_with(second.id, rights | PACHA_R_DMA);
        if (fd[1] == PACHA_DENIED) {
            close_fd(fd[0]);
            return;
        }
        REQUIRE(fd[1] >= 0);
        volatile uint32_t *regs[] = {registers(fd[0], EDU, 0x3000000), registers(fd[1], EDU, 0x3001000)};
        wait_edu_idle(regs[0]);
        wait_edu_idle(regs[1]);
        test_domains(fd, regs);
        struct pacha_range bars = {0x3000000, 2 * PAGE};
        REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_UNMAP, SELF, INPUT(bars), EMPTY) == 0);
        close_fd(fd[0]);
        close_fd(fd[1]);
    }
}
