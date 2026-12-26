/* SPDX-License-Identifier: MIT */
#include "device_dma.h"
#include "image_native.h"
#include "runtime_native.h"
#include "../../abi/include/pacha/invoke.h"
#if __has_include(<errno.h>)
#include <errno.h>
#else
#include <bits/errno.h>
#endif

#define PH_PAGE_SIZE KOBOX_LINUX_MEMORY_PAGE_SIZE
_Noreturn void ph_fail(const char *, unsigned, uint64_t);
void ph_log(const char *);

#if defined(PH_DMA_LATENCY) && PH_DMA_LATENCY
int ph_notifications_save(uint64_t *);
int ph_notifications_restore(uint64_t);
void *ph_dma_task(void);
void *ph_dma_fiber(void);
#define ph_current_task ph_dma_task
#define ph_current_fiber ph_dma_fiber
#define PH_OK(x) do { int rc = (x); if (rc) ph_fail(__FILE__, __LINE__, rc); } while (0)
#include <string.h>
#define PH_DMA_LATENCY_IMPLEMENTATION
#include "dma_latency.h"
#endif

#if defined(PH_DMA_PROFILE) && PH_DMA_PROFILE
/* Successful operations only. Log powers of two per size/direction/path
 * bucket; no clocks or additional locks. Counts in logs are lower bounds.
 * A private diagnostic build changes neither the wire nor native DMA ABI.
 */
static void dma_profile_record(struct ph_dma *dma, struct ph_dma_mapping *mapping,
    unsigned int operation, unsigned int direction) {
    const size_t pages = mapping->length / PH_PAGE_SIZE;
    const unsigned int bucket = pages <= 1 ? 0 : pages <= 2 ? 1 :
        pages <= 4 ? 2 : pages <= 16 ? 3 : pages <= 256 ? 4 : 5;
    const unsigned int view = mapping->scatter;
    uint64_t *count = &dma->profile_counts[operation][direction - 1][bucket][view];
    if (*count == UINT64_MAX) return;
    ++*count;
    if ((*count & (*count - 1)) != 0) return;
    const char *labels[] = {" op=", " device=", " direction=", " pages=",
        " view=", " bucket=", " count="};
    const uint64_t values[] = {operation, dma->config.native_device, direction,
        pages, view, bucket, *count};
    char buffer[256] = "PH_DMA";
    size_t length = 6;
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
        for (const char *label = labels[i]; *label; ++label) buffer[length++] = *label;
        buffer[length++] = '0';
        buffer[length++] = 'x';
        for (int shift = 60; shift >= 0; shift -= 4)
            buffer[length++] = "0123456789abcdef"[(values[i] >> shift) & 15];
    }
    buffer[length++] = '\n';
    buffer[length] = '\0';
    ph_log(buffer);
}
#endif

static void dma_lock(struct ph_dma *dma) {
#if defined(PH_DMA_LATENCY) && PH_DMA_LATENCY
    int token=dl_begin(2,0,0,0,dma->config.native_device);uint64_t before=token>=0?dl_tsc():0;dl_started(token,before);
#endif
    while (atomic_exchange_explicit(&dma->lock, 1, memory_order_acquire))
        __asm__ volatile("pause");
#if defined(PH_DMA_LATENCY) && PH_DMA_LATENCY
    uint64_t after=token>=0?dl_tsc():0;dl_finished(token,after);
    uint64_t elapsed=after-before;dl_end(token,elapsed,0,dma->live);
#endif
}

static void dma_unlock(struct ph_dma *dma) {
    atomic_store_explicit(&dma->lock, 0, memory_order_release);
}

int ph_dma_cache_overlap(struct ph_dma *dma, size_t ram_offset, size_t length,
    size_t *direct_count, size_t *scatter_count, uint64_t *sample_iova) {
    if (!dma || !length || ram_offset > SIZE_MAX - length || !direct_count || !scatter_count || !sample_iova)
        return -EINVAL;
    /* A cache-policy failure may occur under Linux's CPA lock. Never wait
     * for another DMA operation just to produce a diagnostic snapshot. */
    if (atomic_exchange_explicit(&dma->lock, 1, memory_order_acquire))
        return -EBUSY;
    *direct_count = 0;
    *scatter_count = 0;
    *sample_iova = 0;
    for (size_t i = 0; i < dma->config.mapping_capacity; ++i) {
        const struct ph_dma_mapping *mapping = &dma->config.mappings[i];
        if (!mapping->length) continue;
        if (mapping->scatter) {
            ++*scatter_count;
        } else if (ram_offset < mapping->ram_offset + mapping->length &&
            mapping->ram_offset < ram_offset + length) {
            if ((*direct_count)++ == 0) *sample_iova = mapping->iova;
        }
    }
    dma_unlock(dma);
    return 0;
}

static int status(int rc)
{
    switch (rc) {
    case PACHA_OK: return 0;
    case PACHA_INVALID: return -EINVAL;
    case PACHA_BAD_FD: return -EBADF;
    case PACHA_DENIED: return -EACCES;
    case PACHA_BUSY: return -EBUSY;
    case PACHA_AGAIN: return -EAGAIN;
    case PACHA_NO_MEMORY: return -ENOMEM;
    case PACHA_LIMIT:
    case PACHA_QUOTA: return -ENOSPC;
    default: return -EIO;
    }
}

/* 停止と無効化が完了する前にLinuxへページを返してはいけない。
 * AGAINは同じ操作の完了待ち。失敗後の装置状態が不明なら継続しない。 */
static void complete(int fd, unsigned op, uint64_t value)
{
    int rc;
    do {
        rc = pacha_invoke(PACHA_SYS_DEVICE, op, fd, &value, sizeof value, NULL, 0);
        if (rc == PACHA_AGAIN)
            pacha_invoke(PACHA_SYS_THREAD, PACHA_THREAD_YIELD, -1, NULL, 0, NULL, 0);
    } while (rc == PACHA_AGAIN);
    if (rc) ph_fail(__FILE__, __LINE__, rc);
}

static void retire(int fd)
{
    complete(fd, PACHA_DEVICE_QUIESCE, PACHA_RETIRE);
    int rc = pacha_invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, fd, NULL, 0, NULL, 0);
    if (rc) ph_fail(__FILE__, __LINE__, rc);
}

/* Linuxは最初のmapより前にenableを呼べる。空のドメインでは要求だけ保持する。 */
static void set_master(struct ph_dma *dma, unsigned enable)
{
    if (enable == !dma->drained) return;
    complete(dma->config.device_fd, PACHA_DEVICE_ENABLE, enable);
    dma->drained = !enable;
}

static int dma_enable(void *context, unsigned enable)
{
    struct ph_dma *dma = context;
    if (enable > 1) return -EINVAL;
    dma_lock(dma);
    if (enable && !dma->admitted) {
        dma_unlock(dma);
        return -ENODEV;
    }
    dma->enabled = enable;
    set_master(dma, enable && dma->live);
    dma_unlock(dma);
    return 0;
}

/* 1回のLinux側のmapが複数のFDに分かれる。公開単位は常に元のIOVA全体。 */
static void release_group(struct ph_dma *dma, uint64_t group)
{
    for (size_t i = 0; i < dma->config.mapping_capacity; ++i) {
        struct ph_dma_mapping *slot = &dma->config.mappings[i];
        if (!slot->length || slot->group != group) continue;
#if defined(PH_DMA_LATENCY) && PH_DMA_LATENCY
        int token = dl_begin(1, slot->length / PH_PAGE_SIZE, slot->scatter,
                             dma->live, dma->config.native_device);
        uint64_t start = dl_tsc();
        dl_started(token, start);
#endif
        retire(slot->fd);
#if defined(PH_DMA_LATENCY) && PH_DMA_LATENCY
        uint64_t end = dl_tsc();
        dl_finished(token, end);
        dl_end(token, end - start, 0, 0);
#endif
#if defined(PH_DMA_PROFILE) && PH_DMA_PROFILE
        dma_profile_record(dma, slot, 1, slot->profile_direction);
#endif
        *slot = (struct ph_dma_mapping){0};
        --dma->live;
    }
}

static int publish(struct ph_dma *dma, struct ph_dma_mapping *slot,
                   struct pacha_dma_source *sources, unsigned count, unsigned direction)
{
    struct pacha_dma request = {
        .create = {PACHA_NO_FD, 0, PACHA_R_CONFIG},
        .sources = {(uintptr_t)sources, count}, .direction = direction, .iova = slot->iova,
    };
    struct pacha_dma_result result;
#if defined(PH_DMA_LATENCY) && PH_DMA_LATENCY
    int token = dl_begin(0, slot->length / PH_PAGE_SIZE, slot->scatter,
                         dma->live, dma->config.native_device);
    uint64_t start = dl_tsc();
    dl_started(token, start);
#endif
    int rc = pacha_invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_MAP, dma->pool,
                          &request, sizeof request, &result, sizeof result);
#if defined(PH_DMA_LATENCY) && PH_DMA_LATENCY
    uint64_t end = dl_tsc();
    dl_finished(token, end);
    dl_end(token, end - start, rc, 0);
#endif
    if (rc) return status(rc);
    if (result.iova != request.iova || result.fd < 0) ph_fail(__FILE__, __LINE__, result.iova);
    slot->fd = result.fd;
    ++dma->live;
#if defined(PH_DMA_PROFILE) && PH_DMA_PROFILE
    slot->profile_direction = direction;
    dma_profile_record(dma, slot, 0, direction);
#endif
    return 0;
}

/* Pagerに貸出中のページはDMA用に固定できない。ストレージへの書き戻しに
 * 限り、装置が読む内容を別のMemoryに退避する。逆方向はコピーで代替できない。 */
#if PH_SANDBOX_FS
static int publish_writeback(struct ph_dma *dma, struct ph_dma_mapping *slot,
                             const struct pacha_dma_source *sources, unsigned count)
{
    struct pacha_alloc alloc = {
        {PACHA_NO_FD, 0, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_DMA}, slot->length
    };
    int fd = pacha_invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_CREATE, PACHA_NO_FD,
                          &alloc, sizeof alloc, NULL, 0);
    if (fd < 0) return status(fd);
    long address = ph_map_queue(fd, slot->length);
    int rc;
    if (address < 0) {
        rc = status(address);
    } else {
        unsigned char *dest = (void *)address;
        const unsigned char *ram = dma->config.ram;
        for (unsigned i = 0; i < count; ++i) {
            size_t bytes = (size_t)sources[i].pages * PH_PAGE_SIZE;
            __builtin_memcpy(dest, ram + sources[i].offset, bytes);
            dest += bytes;
        }
        rc = ph_unmap((void *)address, slot->length);
        if (rc) ph_fail(__FILE__, __LINE__, rc);
        struct pacha_dma_source copy = {fd, slot->length / PH_PAGE_SIZE, 0};
        rc = publish(dma, slot, &copy, 1, KOBOX_DMA_DEVICE_READ);
    }
    /* 公開成功後はDMAマッピングが転送完了まで参照を保持する。 */
    int closed = pacha_invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, fd, NULL, 0, NULL, 0);
    if (closed) ph_fail(__FILE__, __LINE__, closed);
    return rc;
}
#endif

static int map_pages(struct ph_dma *dma, uint64_t iova, uint64_t offset,
                     const uint64_t *pages, size_t length, unsigned protection)
{
    const struct ph_dma_config *cfg = &dma->config;
    if (!length || (iova | offset | length) % PH_PAGE_SIZE || !protection || protection > 3)
        return -EINVAL;
    if (iova < cfg->aperture_start || iova > cfg->aperture_end ||
        length - 1 > cfg->aperture_end - iova) return -ERANGE;
    if (!pages && (offset >= cfg->ram_length || length > cfg->ram_length - offset))
        return -ERANGE;

    /* 受信バッファは Linux が一度も読み書きせずに DMA に渡すことがある。
     * MAP は未生成のページを固定できないので、ロック外で実体化する。 */
    for (size_t i = 0; i < length / PH_PAGE_SIZE; ++i) {
        uint64_t page = pages ? pages[i] : offset / PH_PAGE_SIZE + i;
        if (page >= cfg->ram_length / PH_PAGE_SIZE) {
            return -ERANGE;
        }
        const volatile unsigned char *ram = cfg->ram;
        (void)ram[page * PH_PAGE_SIZE];
    }

    dma_lock(dma);
    int error = 0;
    if (!dma->admitted) { error = -ENODEV; goto out; }
    for (size_t i = 0; i < cfg->mapping_capacity; ++i) {
        const struct ph_dma_mapping *m = &cfg->mappings[i];
        if (m->length && iova < m->iova + m->length && m->iova < iova + length) {
            error = -EBUSY;
            goto out;
        }
    }

    size_t cursor = 0;
    for (size_t done = 0; done < length;) {
        while (cursor < cfg->mapping_capacity && cfg->mappings[cursor].length) ++cursor;
        if (cursor == cfg->mapping_capacity) { error = -ENOSPC; break; }

        struct pacha_dma_source sources[PACHA_BATCH];
        unsigned count = 0;
        size_t start = done;
        /* 隣接ページをまとめ、飛び飛びのページも元の順序を保つ。 */
        while (done < length && done - start < dma->batch_bytes) {
            uint64_t page = pages ? pages[done / PH_PAGE_SIZE] : (offset + done) / PH_PAGE_SIZE;
            if (page >= cfg->ram_length / PH_PAGE_SIZE) { error = -ERANGE; break; }
            if (count && sources[count - 1].offset / PH_PAGE_SIZE + sources[count - 1].pages == page) {
                ++sources[count - 1].pages;
            } else {
                if (count == PACHA_BATCH) break;
                sources[count++] = (struct pacha_dma_source){cfg->ram_fd, 1, page * PH_PAGE_SIZE};
            }
            done += PH_PAGE_SIZE;
        }
        if (error) break;
        struct ph_dma_mapping slot = {
            .group = iova, .total = length, .iova = iova + start,
            .length = done - start, .scatter = pages != NULL, .ram_offset = offset + start,
        };
        error = publish(dma, &slot, sources, count, protection);
#if PH_SANDBOX_FS
        if (error == -EBUSY && protection == KOBOX_DMA_DEVICE_READ)
            error = publish_writeback(dma, &slot, sources, count);
#endif
        if (error) break;
        cfg->mappings[cursor++] = slot;
    }
    if (error) {
        release_group(dma, iova);
    } else if (dma->enabled) {
        /* 稼働中も追加分の公開を確認してからLinuxにIOVAを返す。 */
        complete(dma->config.device_fd, PACHA_DEVICE_ENABLE, 1);
        dma->drained = 0;
    }
out:
    dma_unlock(dma);
    return error;
}

static int dma_map(void *context, uint64_t iova, uint64_t offset, size_t length, unsigned prot)
{
    return map_pages(context, iova, offset, NULL, length, prot);
}

static int dma_map_page_list(void *context, uint64_t iova, const uint64_t *pages,
                             size_t count, unsigned prot)
{
    if (!pages || count > SIZE_MAX / PH_PAGE_SIZE) return -EINVAL;
    return map_pages(context, iova, 0, pages, count * PH_PAGE_SIZE, prot);
}

static int dma_unmap(void *context, uint64_t iova, size_t length)
{
    struct ph_dma *dma = context;
    dma_lock(dma);
    int error = -ENOENT;
    for (size_t i = 0; i < dma->config.mapping_capacity; ++i) {
        const struct ph_dma_mapping *slot = &dma->config.mappings[i];
        if (!slot->length || slot->group != iova || slot->total != length) continue;
        release_group(dma, iova);
        set_master(dma, dma->enabled && dma->live);
        error = 0;
        break;
    }
    dma_unlock(dma);
    return error;
}

int ph_dma_init(struct ph_dma *dma, const struct ph_dma_config *config)
{
    if (!dma || !config || dma->config.generation || config->device_fd < 0 ||
        config->ram_fd < 0 || !config->generation || !config->ram || !config->ram_length ||
        ((uintptr_t)config->ram | config->ram_length) % PH_PAGE_SIZE ||
        (uintptr_t)config->ram > UINTPTR_MAX - config->ram_length ||
        !config->mappings || !config->mapping_capacity ||
        config->mapping_capacity > SIZE_MAX / sizeof(*config->mappings)) return -EINVAL;

    uint64_t selector = PACHA_DMA_INFO;
    struct pacha_resource window;
    int rc = pacha_invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_INSPECT, config->device_fd,
                          &selector, sizeof selector, &window, sizeof window);
    if (rc) return status(rc);
    if (window.kind != PACHA_DMA_WINDOW || !window.start || !window.bytes ||
        !window.attributes || (window.start | window.bytes | window.attributes) % PH_PAGE_SIZE ||
        window.start > UINT64_MAX - window.bytes) return -ERANGE;

    /* inspect は表現可能な上限を返す。全デバイスに最大長の変換表を
     * 課金しないよう、指定のないドライバは従来と同じ量だけ要求する。 */
    uint64_t bytes = config->window_bytes ? config->window_bytes : (64ull << 20);
    if (bytes % PH_PAGE_SIZE) return -EINVAL;
    if (bytes > window.bytes) bytes = window.bytes;

    /* Linuxの割込み禁止区間でFD表を拡張しないよう、起動時に枠を確保する。 */
    struct pacha_table_info table;
    uint64_t capacity = 0;
    rc = pacha_invoke(PACHA_SYS_FD, PACHA_FD_TABLE, -1, &capacity, sizeof capacity, &table, sizeof table);
    if (rc) return status(rc);
    capacity = table.capacity - table.free + config->mapping_capacity + 1;
    if (capacity > table.capacity) {
        rc = pacha_invoke(PACHA_SYS_FD, PACHA_FD_TABLE, -1, &capacity, sizeof capacity, &table, sizeof table);
        if (rc) return status(rc);
    }
    struct pacha_alloc request = {{PACHA_NO_FD, 0, PACHA_R_DMA | PACHA_R_CONFIG}, bytes};
    int pool = pacha_invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_POOL, config->device_fd,
                            &request, sizeof request, NULL, 0);
    if (pool < 0) return status(pool);
    __builtin_memset(config->mappings, 0, config->mapping_capacity * sizeof(*config->mappings));
    *dma = (struct ph_dma){
        .config = *config, .admitted = 1, .drained = 1, .pool = pool,
        .batch_bytes = window.attributes,
        .host = {
            .size = sizeof(dma->host), .context = dma,
            .aperture_start = window.start, .aperture_end = window.start + bytes - 1,
            .ram_size = config->ram_length, .coherent = 1,
            .enable = dma_enable, .map = dma_map, .map_page_list = dma_map_page_list,
            .unmap = dma_unmap,
        },
    };
    dma->config.window_bytes = bytes;
    dma->config.aperture_start = dma->host.aperture_start;
    dma->config.aperture_end = dma->host.aperture_end;
    return 0;
}

int ph_dma_revoke(struct ph_dma *dma, uint64_t generation)
{
    if (!dma || !dma->config.generation) return -EINVAL;
    if (generation != dma->config.generation) return -ESTALE;
    dma->admitted = 0;
    return dma_enable(dma, 0);
}

int ph_dma_destroy(struct ph_dma *dma)
{
    if (!dma || !dma->config.generation) return -EINVAL;
    if (dma->admitted || dma->enabled || !dma->drained || dma->live) return -EBUSY;
    retire(dma->pool);
    *dma = (struct ph_dma){0};
    return 0;
}
