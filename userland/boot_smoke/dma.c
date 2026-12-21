#include "device.h"
#include "../kobox2_adapter/device_dma.h"

enum { EDU_WINDOW = 0x40000, LENGTH = 128, OFFSET = PAGE - LENGTH / 2 };
static int buffer(int fd, uint64_t va)
{
    struct pacha_buffer request = {
        {{NONE, 0, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_DMA}, PAGE}, PAGE
    };
    int memory = invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_BUFFER, fd, INPUT(request), EMPTY);
    REQUIRE(memory >= 0);
    struct pacha_mapping m = {
        .address = va, .bytes = PAGE, .source = memory,
        .protection = PACHA_VM_READ | PACHA_VM_WRITE, .ceiling = PACHA_VM_READ | PACHA_VM_WRITE,
    };
    struct pacha_list list = {(uintptr_t)&m, 1};
    uint64_t address;
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, SELF, INPUT(list), OUTPUT(address)) == 0);
    REQUIRE(address == va && !*(volatile uint64_t *)va);
    return memory;
}

static struct pacha_dma_result map_pair(int fd, int pool, uint64_t va, unsigned direction)
{
    /* 独立した2枚をCPUと装置の両方で連続領域にする。元FDの寿命には依存しない。 */
    struct pacha_dma_source pages[] = {{buffer(fd, va), 1, 0}, {buffer(fd, va + PAGE), 1, 0}};
    struct pacha_dma request = {{NONE, 0, PACHA_R_CONFIG}, {(uintptr_t)pages, 2}, direction, 0};
    struct pacha_dma_result result;
    REQUIRE(invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_MAP, pool, INPUT(request), OUTPUT(result)) == 0);
    REQUIRE(result.fd >= 0 && result.iova && !(result.iova % PAGE) && !result.reserved);
    close_fd(pages[0].fd);
    close_fd(pages[1].fd);
    return result;
}

static void complete(int fd, unsigned op, unsigned value)
{
    uint64_t deadline = now() + 1000000000;
    int result;
    do {
        result = operation(fd, op, value);
    } while (result == PACHA_AGAIN && now() < deadline);
    REQUIRE(result == 0);
}

static void enable(int fd, int value)
{
    complete(fd, PACHA_DEVICE_ENABLE, value);
}

static void start(volatile uint32_t *reg, uint64_t iova, int to_ram, int interrupt)
{
    volatile uint64_t *dma = (volatile uint64_t *)(reg + 0x80 / 4);
    dma[0] = to_ram ? EDU_WINDOW : iova;
    dma[1] = to_ram ? iova : EDU_WINDOW;
    dma[2] = LENGTH;
    dma[3] = 1 | (to_ram ? 2 : 0) | (interrupt ? 4 : 0);
}

static void transfer(const struct driver *d, uint64_t iova, int to_ram)
{
    volatile uint32_t *reg = d->reg;
    start(reg, iova, to_ram, 1);
    struct pacha_take take = {0x80, now() + 1000000000};
    struct pacha_value bit;
    REQUIRE(invoke(PACHA_SYS_IPC, PACHA_IPC_TAKE, d->ep, INPUT(take), OUTPUT(bit)) == 0);
    /* EDUの完了は転送要求を処理した印。実際の書込み結果は呼出側で照合する。 */
    REQUIRE(bit.value == take.mask && !(reg[0x98 / 4] & 1) && reg[0x24 / 4] == 0x100);
    reg[0x64 / 4] = 0x100;
    REQUIRE(!reg[0x24 / 4] && operation(d->irq, PACHA_DEVICE_ACK, 1) == 0);
}

static int create_pool(int fd)
{
    struct pacha_alloc request = {{NONE, 0, PACHA_R_DMA | PACHA_R_CONFIG}, 8 * PAGE};
    int pool = invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_POOL, fd, INPUT(request), EMPTY);
    REQUIRE(pool >= 0 && operation(fd, PACHA_DEVICE_ENABLE, 1) == PACHA_INVALID);
    return pool;
}

static void grow(void)
{
    struct pacha_value capacity = {32};
    _Alignas(8) struct pacha_table_info table;
    REQUIRE(invoke(PACHA_SYS_FD, PACHA_FD_TABLE, NONE, INPUT(capacity), OUTPUT(table)) == 0);
}

static void check_reuse(const struct driver *d, int pool, struct pacha_dma_result old,
                        volatile uint8_t *tx, volatile uint8_t *rx)
{
    enable(d->fd, 0);
    check_master(d->fd, d->mode == PACHA_MSI);
    if (d->mode == PACHA_MSI) {
        /* MSIを残した状態でも撤去したIOVAへの書込みは届かない。 */
        for (unsigned i = 0; i < LENGTH; ++i)
            rx[OFFSET + i] ^= 0xff;
        transfer(d, old.iova + OFFSET, 1);
        for (unsigned i = 0; i < LENGTH; ++i)
            REQUIRE((rx[OFFSET + i] ^ tx[OFFSET + i]) == 0xff);
    }

    complete(old.fd, PACHA_DEVICE_QUIESCE, PACHA_RETIRE);
    close_fd(old.fd);
    volatile uint8_t *other = (volatile uint8_t *)0x3300000;
    struct pacha_dma_result next = map_pair(d->fd, pool, (uintptr_t)other, PACHA_BIDIRECTIONAL);
    REQUIRE(next.iova == old.iova);
    enable(d->fd, 1);
    transfer(d, next.iova + OFFSET, 1);
    for (unsigned i = 0; i < LENGTH; ++i)
        REQUIRE(other[OFFSET + i] == tx[OFFSET + i]);
    /* 明示的な廃止では無効化の完了を待つ。最後のcloseに任せる経路は強制終了で試す。 */
    complete(next.fd, PACHA_DEVICE_QUIESCE, PACHA_RETIRE);
    close_fd(next.fd);
    /* 受信先だけの撤去では、送信元の写像とバスマスタを維持する。 */
    check_master(d->fd, 1);
    enable(d->fd, 0);
    check_master(d->fd, d->mode == PACHA_MSI);
}

void test_dma(const struct driver *d)
{
    grow();
    int pool = create_pool(d->fd);
    volatile uint8_t *tx = (volatile uint8_t *)0x3100000, *rx = (volatile uint8_t *)0x3200000;
    struct pacha_dma_result src = map_pair(d->fd, pool, (uintptr_t)tx, PACHA_TO_DEVICE);
    struct pacha_dma_result dst = map_pair(d->fd, pool, (uintptr_t)rx, PACHA_FROM_DEVICE);
    REQUIRE(dst.iova == src.iova + 2 * PAGE);
    for (unsigned i = 0; i < LENGTH; ++i)
        tx[OFFSET + i] = (uint8_t)(i * 37 + d->mode + d->flags);
    enable(d->fd, 1);
    check_master(d->fd, 1);
    REQUIRE(operation(d->irq, PACHA_DEVICE_QUIESCE, PACHA_IRQ_PAUSE) == 0);
    check_master(d->fd, 1);
    route_irq(d->irq, d->ep);
    transfer(d, src.iova + OFFSET, 0);
    transfer(d, dst.iova + OFFSET, 1);
    for (unsigned i = 0; i < LENGTH; ++i)
        REQUIRE(rx[OFFSET + i] == tx[OFFSET + i]);
    REQUIRE(!rx[OFFSET - 1] && !rx[OFFSET + LENGTH]);

    /* 読取りだけを許可したページに装置から書き戻せないことを確認する。 */
    transfer(d, src.iova, 1);
    for (unsigned i = 0; i < LENGTH; ++i)
        REQUIRE(!tx[i]);
    if (d->flags & FORCE_EXIT) {
        /* 次の要求を残したまま親から終了させる。待機がIRQで完了しないようにする。 */
        start(d->reg, dst.iova + OFFSET, 1, 0);
        REQUIRE(d->reg[0x98 / 4] & 1);
        return;
    }
    check_reuse(d, pool, dst, tx, rx);
    close_fd(src.fd);
    complete(pool, PACHA_DEVICE_QUIESCE, PACHA_RETIRE);
    close_fd(pool);
}

void wait_edu_idle(volatile uint32_t *reg)
{
    uint64_t deadline = now() + 1000000000;
    while (reg[0x98 / 4] & 1)
        REQUIRE(now() < deadline);
}

void test_domains(const int fd[2], volatile uint32_t *const regs[2])
{
    grow();
    volatile uint8_t *memory[] = {(volatile uint8_t *)0x3100000, (volatile uint8_t *)0x3200000};
    struct pacha_dma_result map[2];
    int pool[2];
    for (unsigned i = 0; i < 2; ++i) {
        pool[i] = create_pool(fd[i]);
        map[i] = map_pair(fd[i], pool[i], (uintptr_t)memory[i], PACHA_BIDIRECTIONAL);
        enable(fd[i], 1);
        for (unsigned j = 0; j < LENGTH; ++j)
            memory[i][OFFSET + j] = 0x20 + i + j;
    }
    REQUIRE(map[0].iova == map[1].iova);
    for (unsigned i = 0; i < 2; ++i)
        start(regs[i], map[i].iova + OFFSET, 0, 0);
    for (unsigned i = 0; i < 2; ++i)
        wait_edu_idle(regs[i]);
    /* 同じIOVAを持つ相手が稼働中に片方だけを切り替え、無効化キューを一周させる。 */
    for (unsigned i = 0; i < 90; ++i) {
        enable(fd[0], 0);
        enable(fd[0], 1);
    }
    for (unsigned i = 0; i < 2; ++i)
        start(regs[i], map[i].iova, 1, 0);
    for (unsigned i = 0; i < 2; ++i) {
        wait_edu_idle(regs[i]);
        for (unsigned j = 0; j < LENGTH; ++j)
            REQUIRE(memory[i][j] == 0x20 + i + j);
        close_fd(map[i].fd);
        close_fd(pool[i]);
        struct pacha_range range = {(uintptr_t)memory[i], 2 * PAGE};
        REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_UNMAP, SELF, INPUT(range), EMPTY) == 0);
    }
}

static void nvme_ready(volatile uint32_t *reg, int on)
{
    /* 4KiBページ、64バイトのSQ項目、16バイトのCQ項目を使う。 */
    reg[0x14 / 4] = on ? (4 << 20) | (6 << 16) | 1 : 0;
    uint64_t deadline = now() + 1000000000;
    while ((reg[0x1c / 4] & 1) != (unsigned)on)
        REQUIRE(!(reg[0x1c / 4] & 2) && now() < deadline);
}

_Noreturn void ph_fail(const char *file, unsigned line, uint64_t result)
{
    (void)file;
    (void)result;
    finish(1000 + line);
}

void test_nvme(int fd, volatile uint32_t *reg)
{
    /* 直結PCIeポート配下のQEMUコントローラ。媒体を接続せず管理コマンドだけを使う。
     * SQ取得・応答データ・完了通知で、二次バスの異なる3ページを実際に転送する。 */
    grow();
    struct pacha_buffer request = {
        {{NONE, 0, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_DMA}, 4 * PAGE}, PAGE
    };
    int ram = invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_BUFFER, fd, INPUT(request), EMPTY);
    REQUIRE(ram >= 0);
    struct pacha_mapping m = {
        .address = 0x3400000, .bytes = 4 * PAGE, .source = ram,
        .protection = PACHA_VM_READ | PACHA_VM_WRITE, .ceiling = PACHA_VM_READ | PACHA_VM_WRITE,
    };
    struct pacha_list list = {(uintptr_t)&m, 1};
    uint64_t address;
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, SELF, INPUT(list), OUTPUT(address)) == 0);

    /* Linuxが指定するIOVAの順序とRAMの順序を意図的に変える。 */
    volatile uint32_t *sq = (void *)(address + 3 * PAGE);
    volatile uint32_t *cq = (void *)(address + PAGE);
    volatile uint8_t *out = (void *)(address + 2 * PAGE);
    struct ph_dma_mapping maps[4];
    struct ph_dma dma = {0};
    struct ph_dma_config cfg = {
        .device_fd = fd, .generation = 1, .ram = (void *)address, .ram_fd = ram,
        .ram_length = m.bytes, .mappings = maps, .mapping_capacity = 4,
    };
    REQUIRE(ph_dma_init(&dma, &cfg) == 0);
    uint64_t queues = dma.host.aperture_start, reply = queues + 2 * PAGE;
    const uint64_t pages[] = {3, 1};
    REQUIRE(dma.host.enable(&dma, 1) == 0);
    REQUIRE(dma.host.map_page_list(&dma, queues, pages, 2, PACHA_BIDIRECTIONAL) == 0);
    REQUIRE(dma.host.map(&dma, reply, 2 * PAGE, PAGE, PACHA_FROM_DEVICE) == 0);
    nvme_ready(reg, 0);
    REQUIRE(!(reg[1] & 15)); /* ドアベルは4バイト間隔。 */
    reg[0xc / 4] = UINT32_MAX;
    reg[0x24 / 4] = (1 << 16) | 1;
    *(volatile uint64_t *)(reg + 0x28 / 4) = queues;
    *(volatile uint64_t *)(reg + 0x30 / 4) = queues + PAGE;
    check_master(fd, 1);
    nvme_ready(reg, 1);
    sq[0] = (1 << 16) | 6; /* CID=1、Identify Controller */
    sq[6] = (uint32_t)reply;
    sq[7] = (uint32_t)(reply >> 32);
    sq[10] = 1;
    reg[0x1000 / 4] = 1;
    uint64_t deadline = now() + 1000000000;
    while (!(cq[3] & (1 << 16)))
        REQUIRE(now() < deadline);
    REQUIRE(cq[3] == ((1 << 16) | 1));
    const char serial[] = "PachaPhase9";
    for (unsigned i = 0; i < sizeof serial - 1; ++i)
        REQUIRE(out[4 + i] == (unsigned char)serial[i]);
    reg[0x1004 / 4] = 1;
    nvme_ready(reg, 0);
    REQUIRE(dma.host.unmap(&dma, reply, PAGE) == 0);
    REQUIRE(dma.host.unmap(&dma, queues, 2 * PAGE) == 0);
    REQUIRE(ph_dma_revoke(&dma, 1) == 0 && ph_dma_destroy(&dma) == 0);
    close_fd(ram);
    struct pacha_range range = {address, m.bytes};
    REQUIRE(invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_UNMAP, SELF, INPUT(range), EMPTY) == 0);
}
