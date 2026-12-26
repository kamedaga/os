/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <errno.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include "../abi/include/pacha/invoke.h"

enum { DEVICE = 0, RAM = 1, POOL = 2, PAGE = 4096, BASE = 0x200000 };
static struct pacha_resource window;
static unsigned stops;
static uint64_t pool_bytes;
static int master, next, reject, active[64], retired[64], retries, fail_stop;
static int rights_error, allocation_error;
static unsigned maps;
static jmp_buf fatal;
static struct pacha_dma_source received[PACHA_BATCH];
static size_t count;
static uint64_t last_iova, direction;

/* DMA停止前に写像を操作した場合と、無効化を確認せずに閉じた場合を検出する。 */
static int64_t dispatch(uint64_t group, uint64_t op, int64_t fd, const void *in,
                        uint64_t size, void *out, uint64_t capacity)
{
    if (group == PACHA_SYS_THREAD) {
        assert(op == PACHA_THREAD_YIELD);
        return 0;
    }
    if (group == PACHA_SYS_FD && op == PACHA_FD_TABLE) {
        assert(capacity == sizeof(struct pacha_table_info));
        uint64_t n = *(const uint64_t *)in;
        *(struct pacha_table_info *)out = (struct pacha_table_info){n ? n : 4, n ? n - 2 : 2};
        return allocation_error;
    }
    if (group == PACHA_SYS_DEVICE && op == PACHA_DEVICE_ENABLE) {
        assert(fd == DEVICE);
        if (fail_stop) return PACHA_IO_ERROR;
        if (retries) { --retries; return PACHA_AGAIN; }
        master = *(const uint64_t *)in;
        if (!master) ++stops;
        return 0;
    }

    if (group == PACHA_SYS_FD) {
        assert(op == PACHA_FD_CLOSE && retired[fd] && active[fd]);
        active[fd] = 0;
        return 0;
    }
    assert(group == PACHA_SYS_DEVICE);
    switch (op) {
    case PACHA_DEVICE_INSPECT:
        assert(fd == DEVICE && *(const uint64_t *)in == PACHA_DMA_INFO);
        *(struct pacha_resource *)out = window;
        return rights_error;
    case PACHA_DEVICE_POOL:
        assert(fd == DEVICE);
        pool_bytes = ((const struct pacha_alloc *)in)->amount;
        assert(pool_bytes && pool_bytes <= window.bytes);
        assert(!active[POOL]);
        retired[POOL] = 0;
        active[POOL] = 1;
        return POOL;
    case PACHA_DEVICE_MAP: {
        assert(fd == POOL && active[fd] && size == sizeof(struct pacha_dma));
        const struct pacha_dma *a = in;
        count = a->sources.count;
        assert(count && count <= PACHA_BATCH && a->create.rights == PACHA_R_CONFIG);
        const struct pacha_dma_source *source = (void *)a->sources.address;
        for (size_t i = 0; i < count; ++i) {
            assert(source[i].fd == RAM && source[i].pages);
            received[i] = source[i];
        }
        last_iova = a->iova;
        direction = a->direction;
        if (++maps == (unsigned)reject) return PACHA_QUOTA;
        assert(next < 64);
        active[next] = 1;
        *(struct pacha_dma_result *)out = (struct pacha_dma_result){next++, 0, last_iova};
        return 0;
    }
    case PACHA_DEVICE_QUIESCE:
        assert(active[fd] && !retired[fd] && *(const uint64_t *)in == PACHA_RETIRE);
        retired[fd] = 1;
        return 0;
    default: abort();
    }
}

#define pacha_invoke dispatch
#include "../userland/kobox2_adapter/device_dma.c"
#undef pacha_invoke

void ph_log(const char *s) { assert(s); }
_Noreturn void ph_fail(const char *file, unsigned line, uint64_t result)
{
    assert(file && line && fail_stop && (int)result == PACHA_IO_ERROR);
    longjmp(fatal, 1);
}
#if defined(PH_DMA_LATENCY) && PH_DMA_LATENCY
void *ph_dma_task(void) { return &window; }
void *ph_dma_fiber(void) { return &maps; }
#endif

int main(void)
{
    static struct ph_dma dma;
    static struct ph_dma_mapping slots[5];
    static _Alignas(PAGE) unsigned char ram[128 * PAGE];
    struct ph_dma_config config = {
        .device_fd = DEVICE, .ram_fd = RAM, .generation = 7, .ram = ram,
        .ram_length = sizeof ram, .mappings = slots, .mapping_capacity = 5,
    };
    window = (struct pacha_resource){.kind = PACHA_DMA_WINDOW, .start = BASE,
        .bytes = 128 * PAGE, .attributes = 32 * PAGE};
    rights_error = PACHA_DENIED;
    assert(ph_dma_init(&dma, &config) == -EACCES);
    rights_error = 0;
    window.start++;
    assert(ph_dma_init(&dma, &config) == -ERANGE);
    window.start--;
    allocation_error = PACHA_NO_MEMORY;
    assert(ph_dma_init(&dma, &config) == -ENOMEM);
    allocation_error = 0;
    /* 大きい上限を報告する装置でも、未指定のドライバは従来の表だけを使う。 */
    window.bytes = 512ull << 20;
    assert(!ph_dma_init(&dma, &config));
    assert(pool_bytes == (64ull << 20) && dma.host.aperture_end == BASE + pool_bytes - 1);
    assert(!ph_dma_revoke(&dma, config.generation));
    assert(!ph_dma_destroy(&dma));

    config.window_bytes = 128 * PAGE - 1;
    assert(ph_dma_init(&dma, &config) == -EINVAL);
    config.window_bytes = 128 * PAGE;
    window.bytes = 512 * PAGE;
    next = 3;
    assert(!ph_dma_init(&dma, &config));
    struct kobox_linux_dma_host *h = &dma.host;
    assert(pool_bytes == config.window_bytes && h->aperture_end == BASE + pool_bytes - 1);
    assert(h->map(&dma, BASE + pool_bytes, 0, PAGE, 1) == -ERANGE);
    assert(!h->enable(&dma, 1) && !master);
    assert(h->map(&dma, BASE, 0, PAGE, 4) == -EINVAL);
    assert(h->map(&dma, BASE + 1, 0, PAGE, 1) == -EINVAL);
    assert(h->map(&dma, BASE, 128 * PAGE, PAGE, 1) == -ERANGE);
    assert(h->map(&dma, BASE + 128 * PAGE, 0, PAGE, 1) == -ERANGE);
    retries = 2;
    assert(!h->map(&dma, BASE, PAGE, PAGE, 3) && master && !retries);
    assert(count == 1 && received[0].offset == PAGE && direction == PACHA_BIDIRECTIONAL);
    assert(h->map(&dma, BASE, 0, PAGE, 1) == -EBUSY);
    uint64_t list[18];
    for (size_t i = 0; i < 18; ++i) list[i] = 2 * i;
    list[17] = 33;
    reject = maps + 2;
    assert(h->map_page_list(&dma, BASE + PAGE, list, 18, 1) == -ENOSPC);
    assert(master && dma.live == 1 && active[3] && !active[4]);
    list[17] = UINT64_MAX;
    assert(h->map_page_list(&dma, BASE + PAGE, list, 18, 1) == -ERANGE);
    assert(master && dma.live == 1 && active[3]);
    list[17] = 33;
    assert(!h->map_page_list(&dma, BASE + PAGE, list, 18, 1));
    assert(dma.live == 3 && last_iova == BASE + 17 * PAGE && direction == PACHA_TO_DEVICE);
    assert(count == 1 && received[0].pages == 2 && received[0].offset == 32 * PAGE);
    size_t direct, scatter;
    uint64_t sample;
    assert(!ph_dma_cache_overlap(&dma, PAGE, PAGE, &direct, &scatter, &sample));
    assert(direct == 1 && scatter == 2 && sample == BASE);
    assert(h->unmap(&dma, BASE + PAGE, PAGE) == -ENOENT && dma.live == 3);
    assert(!h->unmap(&dma, BASE + PAGE, 18 * PAGE) && master && dma.live == 1);
    assert(!h->map(&dma, BASE + PAGE, 0, 33 * PAGE, 2));
    assert(direction == PACHA_FROM_DEVICE && last_iova == BASE + 33 * PAGE);
    assert(!h->unmap(&dma, BASE + PAGE, 33 * PAGE));
    /* 先頭の写像を維持したまま他の写像を追加・撤去できる。 */
    assert(!stops);
    assert(ph_dma_revoke(&dma, 6) == -ESTALE);
    assert(!ph_dma_revoke(&dma, 7) && !master);
    assert(h->enable(&dma, 1) == -ENODEV);
    assert(ph_dma_destroy(&dma) == -EBUSY);
    assert(!h->unmap(&dma, BASE, PAGE));
    assert(!ph_dma_destroy(&dma));
    for (int i = POOL; i < next; ++i) assert(!active[i]);

    /* 停止が確認できない場合はページをLinuxへ返さず、サンドボックスを停止する。 */
    window.bytes = 32 * PAGE;
    assert(!ph_dma_init(&dma, &config));
    assert(pool_bytes == window.bytes && h->aperture_end == BASE + pool_bytes - 1);
    assert(!h->map(&dma, BASE, 0, PAGE, 3) && !h->enable(&dma, 1));
    fail_stop = 1;
    if (!setjmp(fatal)) {
        h->enable(&dma, 0);
        abort();
    }
    assert(dma.live == 1 && active[next - 1] && master);
    puts("PASS native DMA ranges, rollback, invalidation and retirement");
    return 0;
}
