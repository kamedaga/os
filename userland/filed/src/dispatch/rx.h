/* SPDX-License-Identifier: MIT */
#pragma once
#include "files.h"

/* The dispatcher and pager worker serialize access under rx_lock.
 * Each active pager and the LRU own one reference. A set bit means the
 * page is immutable, even if the kernel accepted only part of a batch. */
struct page_store {
    int fd;
    size_t refs;
    unsigned char ready[];
};

struct page_store *exec_pages_get(filed_snapshot_cache_t *, const filed_storage_stat_t *,
                                  uint64_t offset, uint64_t length);
void exec_pages_put(filed_snapshot_cache_t *, const filed_storage_stat_t *,
                    uint64_t offset, uint64_t length, struct page_store *);
void page_store_release(struct page_store *);

struct snapshot_reader {
    filed_runtime_t *rt;
    uint64_t handle;
    const filed_storage_stat_t *stat;
    int valid;
    int executable;
};

int snapshot_read(void *, uint64_t, uint8_t *, size_t);
int rx_start(filed_runtime_t *);
void rx_stop(filed_runtime_t *);
void rx_lock(filed_runtime_t *);
void rx_unlock(filed_runtime_t *);
int exec_source_close(filed_runtime_t *, struct exec_source *);
int rx_create(filed_runtime_t *, struct filed_file *, const filed_storage_stat_t *, struct file_request);
void rx_evict(struct filed_pager_record *);
