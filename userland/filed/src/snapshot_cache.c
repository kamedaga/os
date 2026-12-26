/* SPDX-License-Identifier: MIT */
#include "filed/snapshot_cache.h"
#ifdef FILED_SUBSCRIPTION
#include <errno.h>
#include "dispatch/rx.h"
#else
#include "filed/pager.h"
#include <pacha/ipc.h>
#endif
#include <stdlib.h>

struct filed_snapshot_inode {
    struct filed_snapshot_inode *next;
    struct filed_snapshot_entry *first;
    uint64_t filesystem, inode;
};

struct filed_snapshot_entry {
    struct filed_snapshot_entry *previous, *next;
    struct filed_snapshot_entry *inode_previous, *inode_next;
    struct filed_snapshot_inode *owner;
    filed_storage_stat_t stat;
    uint64_t offset, length;
    pacha_fd_t fd;
    struct filed_pager_record *pager;
    struct page_store *pages;
    int rx;
};

#ifdef FILED_SUBSCRIPTION
static const uint64_t cache_rights = PACHA_R_READ | PACHA_R_DUP | PACHA_R_TRANSFER;

static long duplicate(int fd, uint64_t rights)
{
    return pacha_sys_fd_dup(fd, (struct pacha_dup){0, 0, rights});
}
#else
static const uint64_t cache_rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_CLOSE |
                                     PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_DUP |
                                     PACHA_FD_RIGHT_MAP_READ | PACHA_FD_RIGHT_MAP_EXEC;

static long duplicate(int fd, uint64_t rights)
{
    long copy = pacha_fd_fcntl(fd, PACHA_FD_FCNTL_DUP, 16, rights);
    return copy >= 0 && copy < 16 ? -5 : copy;
}
#endif

static uint64_t charge_bytes(struct filed_pager_record *pager, uint64_t length)
{
#ifdef FILED_SUBSCRIPTION
    (void)pager;
    return length;
#else
    return pager ? filed_pager_resident_bytes(pager) : length;
#endif
}

static uint64_t entry_charge(const struct filed_snapshot_entry *e)
{
    return charge_bytes(e->pager, e->length);
}

static void refresh_bytes(filed_snapshot_cache_t *cache)
{
#ifdef FILED_SUBSCRIPTION
    /* スナップショットの課金は挿入から削除まで固定。常駐量が変わる
     * pager を保持する構成だけ、一覧から再計算する。 */
    (void)cache;
#else
    uint64_t bytes = 0;
    for (struct filed_snapshot_entry *e = cache->first; e; e = e->next)
        bytes += entry_charge(e);
    cache->bytes = bytes;
#endif
}

/* Mix both identity components before masking; device numbers and sequential
 * inode numbers must not leave most of the bounded index unused. Buckets only
 * link inode groups, while ranges and global LRU order have independent links. */
static size_t inode_bucket(uint64_t filesystem, uint64_t inode)
{
    uint64_t key = inode ^ (filesystem * UINT64_C(0x9e3779b97f4a7c15));
    key = (key ^ (key >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    key = (key ^ (key >> 27)) * UINT64_C(0x94d049bb133111eb);
    return (size_t)(key ^ (key >> 31)) & (FILED_SNAPSHOT_BUCKETS - 1);
}

static struct filed_snapshot_inode *find_inode(filed_snapshot_cache_t *cache,
                                               const filed_storage_stat_t *stat)
{
    for (struct filed_snapshot_inode *i =
             cache->buckets[inode_bucket(stat->filesystem, stat->inode)];
         i;
         i = i->next)
        if (i->filesystem == stat->filesystem && i->inode == stat->inode)
            return i;
    return NULL;
}

static void remove_entry(filed_snapshot_cache_t *cache, struct filed_snapshot_entry *e)
{
    if (e->previous)
        e->previous->next = e->next;
    else
        cache->first = e->next;
    if (e->next)
        e->next->previous = e->previous;
    else
        cache->last = e->previous;
    struct filed_snapshot_inode *owner = e->owner;
    if (e->inode_previous)
        e->inode_previous->inode_next = e->inode_next;
    else
        owner->first = e->inode_next;
    if (e->inode_next)
        e->inode_next->inode_previous = e->inode_previous;
    if (!owner->first) {
        struct filed_snapshot_inode **slot =
            &cache->buckets[inode_bucket(owner->filesystem, owner->inode)];
        while (*slot != owner)
            slot = &(*slot)->next;
        *slot = owner->next;
        free(owner);
    }
    cache->bytes -= entry_charge(e);
    --cache->count;
#ifdef FILED_SUBSCRIPTION
    if (e->pager)
        rx_evict(e->pager);
    if (e->pages)
        page_store_release(e->pages);
#endif
    if (!e->pages)
        (void)filed_close_fd(e->fd);
    free(e);
}

void filed_snapshot_cache_clear(filed_snapshot_cache_t *cache)
{
    refresh_bytes(cache);
    while (cache->last)
        remove_entry(cache, cache->last);
}

void filed_snapshot_cache_reserve_fds(filed_snapshot_cache_t *cache)
{
    refresh_bytes(cache);
    while (cache->last && cache->bytes > cache->limit) {
        ++cache->evictions;
        remove_entry(cache, cache->last);
    }

#ifdef FILED_SUBSCRIPTION
    while (cache->last && file_reserve_fds(PACHA_IPC_FDS + 4)) {
        ++cache->evictions;
        remove_entry(cache, cache->last);
    }
#else
    enum { control_headroom = 256 };
    struct pacha_fd_table_info info;
    /* Cache references must not consume the receive/control/exec headroom.
     * Keep a complete initial FD table available to existing workloads. Grow
     * through the existing FD_TABLE ABI before receiving another message;
     * on allocation pressure, surrender cache ownership instead of killing
     * filed or retaining references that starve its management channel. */
    if (pacha_fd_table(0, &info) || !info.capacity || info.capacity > info.maximum ||
        info.maximum > PACHA_THREAD_SELF_FD) {
        filed_snapshot_cache_clear(cache);
        cache->limit = 0;
        return;
    }
    if (info.free_slots >= control_headroom)
        return;
    if (info.capacity < info.maximum) {
        uint64_t target =
            info.capacity > info.maximum - info.capacity ? info.maximum : info.capacity * 2;
        struct pacha_fd_table_info grown;
        if (!pacha_fd_table(target, &grown))
            info = grown;
    }
    while (cache->last && info.free_slots < control_headroom) {
        ++cache->evictions;
        remove_entry(cache, cache->last);
        ++info.free_slots;
    }
    if (info.free_slots < control_headroom)
        cache->limit = 0;
#endif
}

void filed_snapshot_cache_observe(filed_snapshot_cache_t *cache,
                                  uint64_t generation,
                                  const filed_storage_stat_t *stat)
{
    refresh_bytes(cache);
    if (cache->generation != generation) {
        filed_snapshot_cache_clear(cache);
        cache->generation = generation;
    }
    struct filed_snapshot_inode *inode = find_inode(cache, stat);
    for (struct filed_snapshot_entry *e = inode ? inode->first : NULL, *next; e; e = next) {
        next = e->inode_next;
        if (!stat->snapshot_valid || !stat->nlink ||
            e->stat.inode_generation != stat->inode_generation ||
            e->stat.change_cookie != stat->change_cookie || e->stat.size != stat->size)
            remove_entry(cache, e);
    }
}

static void promote(filed_snapshot_cache_t *cache, struct filed_snapshot_entry *e)
{
    if (e != cache->first) {
        e->previous->next = e->next;
        if (e->next)
            e->next->previous = e->previous;
        else
            cache->last = e->previous;
        e->previous = NULL;
        e->next = cache->first;
        cache->first->previous = e;
        cache->first = e;
    }
}

int filed_snapshot_cache_get_variant(filed_snapshot_cache_t *cache,
                                     const filed_storage_stat_t *stat,
                                     uint64_t offset,
                                     uint64_t length,
                                     uint64_t rights,
                                     int rx,
                                     pacha_fd_t *fd,
                                     uint64_t *vmo_offset,
                                     int *pager)
{
    refresh_bytes(cache);
    while (cache->last && cache->bytes > cache->limit) {
        ++cache->evictions;
        remove_entry(cache, cache->last);
    }
#ifdef FILED_SUBSCRIPTION
    const uint64_t allowed = cache_rights | (rx ? PACHA_R_MAP_EXEC : 0);
    const uint64_t required = allowed;
#else
    const uint64_t allowed = cache_rights;
    const uint64_t required = allowed & ~(uint64_t)PACHA_FD_RIGHT_MAP_EXEC;
#endif
    if (rights & ~allowed || (rights & required) != required)
        return -22;
    if (!cache->limit || !stat->snapshot_valid || !stat->nlink) {
        ++cache->bypasses;
        return 0;
    }
    struct filed_snapshot_inode *inode = find_inode(cache, stat);
    for (struct filed_snapshot_entry *e = inode ? inode->first : NULL; e; e = e->inode_next) {
        /* 検査は範囲の境界にも依存する。部分一致を認めるのは生データだけ。 */
        if (rx && (offset != e->offset || length != e->length))
            continue;
        if (e->pages || e->rx != rx || e->stat.inode_generation != stat->inode_generation ||
            e->stat.change_cookie != stat->change_cookie || e->stat.size != stat->size ||
            offset < e->offset || offset - e->offset > e->length ||
            length > e->length - (offset - e->offset))
            continue;
        long copy = duplicate(e->fd, rights);
        if (copy < 0)
            return (int)copy;
        promote(cache, e);
        *fd = (pacha_fd_t)copy;
        *vmo_offset = offset - e->offset;
        if (pager)
            *pager = e->pager != NULL;
        ++cache->hits;
        return 1;
    }
    ++cache->misses;
    return 0;
}

int filed_snapshot_cache_get(filed_snapshot_cache_t *cache,
                             const filed_storage_stat_t *stat,
                             uint64_t offset,
                             uint64_t length,
                             uint64_t rights,
                             pacha_fd_t *fd,
                             uint64_t *vmo_offset)
{
    return filed_snapshot_cache_get_variant(
        cache, stat, offset, length, rights, 0, fd, vmo_offset, NULL);
}

static struct filed_snapshot_entry *
cache_put(filed_snapshot_cache_t *cache,
          const filed_storage_stat_t *stat,
          uint64_t offset,
          uint64_t length,
          pacha_fd_t source,
          struct filed_pager_record *pager,
          int rx,
          struct page_store *pages)
{
    refresh_bytes(cache);
    uint64_t charge = charge_bytes(pager, length);
    /* A pager retains a Linux source handle as well as its native pages.
     * On tmpfs that pins RAM/filesystem blocks after unlink even when no
     * caller mapping survives, but resident_bytes charges only native pages.
     * Keep such pagers only for their real users, never solely for reuse.
     * Eager independent byte snapshots do not retain a source and remain safe. */
    if (!stat->snapshot_valid || !stat->nlink || !length || charge > cache->limit ||
        (pager && stat->memory_backed))
        return NULL;
    struct filed_snapshot_entry *e = malloc(sizeof(*e));
    if (!e)
        return NULL;
    uint64_t rights = cache_rights;
#ifdef FILED_SUBSCRIPTION
    if (rx)
        rights |= PACHA_R_MAP_EXEC;
#endif
    /* Sparse backing stays private to FileD. Its page store owns the FD,
     * so it must never be duplicated as a complete client snapshot. */
    long copy = pages ? source : duplicate(source, rights);
    if (copy < 0) {
        free(e);
        return NULL;
    }
    /* Account the complete VMO, including zero EOF padding. A containment
     * hit does not charge a second copy. Bound metadata/FDs as well as RAM. */
    while (cache->last &&
           (cache->bytes > cache->limit - charge || cache->count >= FILED_SNAPSHOT_MAX_ENTRIES)) {
        ++cache->evictions;
        remove_entry(cache, cache->last);
    }
    /* Eviction may have removed this inode's last range. Resolve its group
     * after eviction so no entry borrows a freed group. Failure to allocate
     * the index drops only our new reference, never the caller's snapshot. */
    struct filed_snapshot_inode *inode = find_inode(cache, stat);
    if (!inode) {
        inode = malloc(sizeof(*inode));
        if (!inode) {
            if (!pages)
                (void)filed_close_fd((pacha_fd_t)copy);
            free(e);
            return NULL;
        }
        size_t bucket = inode_bucket(stat->filesystem, stat->inode);
        *inode = (struct filed_snapshot_inode){
            .filesystem = stat->filesystem, .inode = stat->inode, .next = cache->buckets[bucket]};
        cache->buckets[bucket] = inode;
    }
    *e = (struct filed_snapshot_entry){.stat = *stat,
                                       .offset = offset,
                                       .length = length,
                                       .fd = (pacha_fd_t)copy,
                                       .pager = pager,
                                       .pages = pages,
                                       .rx = rx,
                                       .next = cache->first,
                                       .owner = inode,
                                       .inode_next = inode->first};
    if (inode->first)
        inode->first->inode_previous = e;
    inode->first = e;
    if (cache->first)
        cache->first->previous = e;
    else
        cache->last = e;
    cache->first = e;
    cache->bytes += charge;
    ++cache->count;
    return e;
}

void filed_snapshot_cache_put(filed_snapshot_cache_t *cache,
                              const filed_storage_stat_t *stat,
                              uint64_t offset,
                              uint64_t length,
                              pacha_fd_t source)
{
    cache_put(cache, stat, offset, length, source, NULL, 0, NULL);
}

void filed_snapshot_cache_put_variant(filed_snapshot_cache_t *cache,
                                      const filed_storage_stat_t *stat,
                                      uint64_t offset,
                                      uint64_t length,
                                      pacha_fd_t source,
                                      int rx)
{
    cache_put(cache, stat, offset, length, source, NULL, rx, NULL);
}

int filed_snapshot_cache_put_pager(filed_snapshot_cache_t *cache,
                                    const filed_storage_stat_t *stat,
                                    uint64_t offset,
                                    uint64_t length,
                                    pacha_fd_t source,
                                    struct filed_pager_record *pager,
                                    int rx)
{
    return cache_put(cache, stat, offset, length, source, pager, rx, NULL) != NULL;
}

uint64_t filed_snapshot_cache_resident_bytes(filed_snapshot_cache_t *cache)
{
    refresh_bytes(cache);
    return cache->bytes;
}

#ifdef FILED_SUBSCRIPTION
/* The caller has observed the current generation and opened the executable
 * under its own credentials. Reuse only bytes from that exact image. */
struct page_store *exec_pages_get(filed_snapshot_cache_t *cache, const filed_storage_stat_t *stat,
                                  uint64_t offset, uint64_t length)
{
    struct filed_snapshot_inode *inode = find_inode(cache, stat);
    for (struct filed_snapshot_entry *e = inode ? inode->first : NULL; e; e = e->inode_next) {
        if (e->pages && e->offset == offset && e->length == length &&
            e->stat.inode_generation == stat->inode_generation &&
            e->stat.change_cookie == stat->change_cookie && e->stat.size == stat->size) {
            promote(cache, e);
            ++e->pages->refs;
            return e->pages;
        }
    }
    return NULL;
}

void exec_pages_put(filed_snapshot_cache_t *cache, const filed_storage_stat_t *stat,
                    uint64_t offset, uint64_t length, struct page_store *pages)
{
    if (cache_put(cache, stat, offset, length, pages->fd, NULL, 0, pages))
        ++pages->refs;
}
#endif
