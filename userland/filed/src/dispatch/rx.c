/* SPDX-License-Identifier: MIT */
#include "rx.h"
#include <filed/scan.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum { PAGE = 4096, WINDOW = PAGE * PACHA_BATCH };

/* The original endpoint and each lazy range own one reference. The exec
 * handle is private to its client and carries the VFS deny-write guard. */
struct exec_source {
    uint64_t handle;
    size_t refs;
};

int exec_source_close(filed_runtime_t *rt, struct exec_source *source)
{
    if (--source->refs)
        return 0;
    int rc = rt->storage_generation ? filed_storage_exec_close(rt, source->handle) : 0;
    free(source);
    return rc;
}

struct filed_pager_record {
    struct exec_source *exec;
    struct filed_pager_record *next;
    struct filed_client *client;
    filed_storage_stat_t stat;
    uint64_t offset, length, handle, cookie;
    struct page_store *pages;
    int fd;
    bool cached, code;
};

struct filed_pager {
    pthread_mutex_t lock;
    pthread_t thread;
    atomic_bool stopping;
    int port;
    uint64_t next;
    struct filed_pager_record *records;
    unsigned char buffer[SCAN_BEFORE + WINDOW + SCAN_AFTER];
};

/* The dispatcher owns the storage queue and current credentials. The worker
 * borrows both for one fault, never while waiting for a pager request. */
void rx_lock(filed_runtime_t *rt)
{
    pthread_mutex_lock(&rt->pager->lock);
}

void rx_unlock(filed_runtime_t *rt)
{
    pthread_mutex_unlock(&rt->pager->lock);
}

void page_store_release(struct page_store *pages)
{
    if (--pages->refs == 0) {
        pacha_sys_fd_close(pages->fd);
        free(pages);
    }
}

static struct page_store *page_store_create(size_t bytes)
{
    struct page_store *pages = calloc(1, sizeof *pages + (bytes / PAGE + 7) / 8);
    if (!pages)
        return NULL;
    uint64_t rights = PACHA_R_READ | PACHA_R_WRITE | PACHA_R_SHARE;
    pages->fd = pacha_sys_memory_create((struct pacha_alloc){{PACHA_NO_FD, 0, rights}, bytes});
    if (pages->fd < 0) {
        free(pages);
        return NULL;
    }
    pages->refs = 1;
    return pages;
}

void rx_evict(struct filed_pager_record *r)
{
    r->cached = false;
}

/* A cache eviction drops only one FD. DETACH checks all remaining mappings,
 * fork copies and transfers atomically before releasing the source handle. */
static void reap(filed_runtime_t *rt, bool stopping)
{
    struct filed_pager *p = rt->pager;
    for (struct filed_pager_record **slot = &p->records; *slot;) {
        struct filed_pager_record *r = *slot;
        if (!stopping && (r->cached ||
            pacha_sys_pager_detach(p->port, (struct pacha_value){r->fd}))) {
            slot = &r->next;
            continue;
        }
        *slot = r->next;
        pacha_sys_fd_close(r->fd);
        page_store_release(r->pages);
        struct filed_client *client = r->client;
        rt->actor = client;
        /* A client close can race retirement. Handle numbers are never
         * reused, so an already closed handle needs no further action. */
        if (r->exec) {
            if (exec_source_close(rt, r->exec))
                rt->storage_generation = 0;
        } else if (rt->storage_generation) {
            int rc = filed_storage_close(rt, r->handle);
            if (rc && rc != -EBADF)
                rt->storage_generation = 0;
        }
        rt->actor = NULL;
        if (!--client->open_files && client->fd < 0)
            filed_client_release(rt, client);
        free(r);
    }
}

int rx_create(filed_runtime_t *rt, struct filed_file *file, const filed_storage_stat_t *stat,
              struct file_request q)
{
    struct filed_pager *p = rt->pager;
    uint64_t handle = file->handle;
    bool code = q.op == FILE_RX;
    if (p->next == UINT64_MAX || file_reserve_fds(PACHA_IPC_FDS + 5) ||
        (code && filed_storage_memory_backed(rt, handle)))
        return -ENOTSUP;
    struct filed_pager_record *r = calloc(1, sizeof *r);
    if (!r)
        return -ENOMEM;
    uint64_t rights = PACHA_R_READ | PACHA_R_DUP | PACHA_R_TRANSFER;
    if (code)
        rights |= PACHA_R_MAP_EXEC;
    struct pacha_alloc a = {{PACHA_NO_FD, 0, rights | PACHA_R_PAGER | PACHA_R_RESIZE}, q.length};
    struct page_store *pages = file->executable
        ? exec_pages_get(&rt->snapshots, stat, q.offset, q.length) : NULL;
    bool reuse = pages != NULL;
    if (!reuse)
        pages = page_store_create(q.length);
    if (!pages) {
        free(r);
        return -ENOMEM;
    }
    int fd = pacha_sys_memory_create(a);
    if (fd < 0)
        goto fail;
    int copy = pacha_sys_fd_dup(fd, (struct pacha_dup){0, 0, rights});
    if (copy < 0)
        goto fail;
    struct pacha_attachment link = {fd, 0, 0, q.length, ++p->next};
    if (pacha_sys_pager_attach(p->port, link))
        goto close_copy;

    if (file->executable) {
        if (!file->source) {
            file->source = malloc(sizeof *file->source);
            if (!file->source)
                goto detach;
            *file->source = (struct exec_source){handle, 1};
        }
        ++file->source->refs;
    } else {
        /* Keep the original credentials and open description across close
         * and fork. Reopening a path could read a different inode. */
        kb2_fs_request_t request = {.opcode = KB2_FILESYSTEM_OP_DUP, .handle = handle};
        kb2_fs_response_t reply;
        if (filed_storage_request(rt, &request, NULL, 0, &reply, NULL, 0))
            goto detach;
        handle = reply.handle;
    }
    ++rt->actor->open_files;
    *r = (struct filed_pager_record){.client = rt->actor, .pages = pages, .handle = handle,
        .exec = file->source, .code = code,
        .offset = q.offset, .length = q.length, .stat = *stat, .cookie = link.cookie,
        .fd = fd, .next = p->records};
    p->records = r;
    /* An executable's handle denies writes. Cache just the initialized
     * pages, never its pager or the client's open file description. */
    if (!r->exec)
        r->cached = filed_snapshot_cache_put_pager(&rt->snapshots, stat, q.offset, q.length, fd, r, code);
    else if (!reuse)
        exec_pages_put(&rt->snapshots, stat, q.offset, q.length, pages);
    return copy;

detach:
    pacha_sys_fd_close(copy);
    pacha_sys_pager_detach(p->port, (struct pacha_value){fd});
    goto fail;
close_copy:
    pacha_sys_fd_close(copy);
fail:
    page_store_release(pages);
    if (fd >= 0)
        pacha_sys_fd_close(fd);
    free(r);
    return -ENOMEM;
}

static int read_pages(filed_runtime_t *rt, struct filed_pager_record *r, uint64_t offset,
                      unsigned char *dst, size_t bytes)
{
    uint64_t size = r->stat.size > r->offset ? r->stat.size - r->offset : 0;
    if (size > r->length)
        size = r->length;
    size_t used = offset < size ? size - offset : 0;
    if (used > bytes)
        used = bytes;
    if (used < bytes)
        memset(dst + used, 0, bytes - used);
    if (!used)
        return 0;

    struct snapshot_reader reader = {rt, r->handle, &r->stat, 1, r->exec != NULL};
    if (!r->code) {
        int rc = snapshot_read(&reader, r->offset + offset, dst, used);
        /* Unlink or modification need not break an existing private mapping.
         * Never reuse that mapping for a new snapshot. */
        if (!reader.valid && r->cached) {
            filed_storage_stat_t stale = r->stat;
            stale.snapshot_valid = 0;
            filed_snapshot_cache_observe(&rt->snapshots, rt->storage_generation, &stale);
        }
        return rc;
    }

    /* Keep the decoder's resync history even for a split syscall.
     * The suffix covers the rustix fixup and its successor. */
    size_t first = offset < SCAN_BEFORE ? offset : SCAN_BEFORE;
    size_t tail = size - offset - used;
    if (tail > SCAN_AFTER)
        tail = SCAN_AFTER;
    struct scan_source source = {snapshot_read, &reader, r->stat.size, r->offset + offset - first};
    size_t total = first + used + tail;
    unsigned char *buffer = rt->pager->buffer;
    if (snapshot_read(&reader, source.offset, buffer, total) || !reader.valid ||
        scan_segment_window(buffer, total, &source, first, first + used) || !reader.valid)
        return -EIO;
    memcpy(dst, buffer + first, used);
    return 0;
}

static int fill_pages(filed_runtime_t *rt, struct filed_pager_record *r, uint64_t offset,
                      size_t bytes)
{
    /* Publish only fully inspected anonymous pages, with no writable alias.
     * The kernel stops a batch before an existing page or another fault. */
    unsigned rw = PACHA_VM_READ | PACHA_VM_WRITE;
    struct pacha_mapping map = {.source = r->pages->fd, .offset = offset,
        .bytes = bytes, .protection = rw, .ceiling = rw, .placement = PACHA_HINT};
    struct pacha_value addr;
    if (pacha_sys_memory_map(PACHA_LIBC_SELF, (struct pacha_list){(uintptr_t)&map, 1}, &addr, 1))
        return -ENOMEM;
    unsigned char *dst = (void *)addr.value;
    int rc = read_pages(rt, r, offset, dst, bytes);
    if (pacha_sys_memory_unmap(PACHA_LIBC_SELF, (struct pacha_range){addr.value, bytes}))
        return -EIO;
    return rc;
}

static bool ready(const struct page_store *pages, size_t i)
{
    return pages->ready[i / 8] & (1u << (i % 8));
}

static int supply(filed_runtime_t *rt, struct filed_pager_record *r, struct pacha_fault fault)
{
    if (fault.bytes != PAGE || fault.offset % PAGE || fault.offset >= r->length)
        return -EINVAL;
    /* Never map a previously published page writable. Other mappings of
     * this executable can still be using it, even after LRU eviction. */
    size_t page = fault.offset / PAGE, count = 1;
    bool hit = ready(r->pages, page);
    /* A sequential exec read can fill three batches in one storage
     * request. Keep mutable data and instruction lookahead to one batch. */
    size_t limit = PACHA_BATCH;
    if (!hit && r->exec && page && ready(r->pages, page - 1))
        limit = 3 * PACHA_BATCH;
    while (count < limit && page + count < r->length / PAGE &&
           ready(r->pages, page + count) == hit)
        ++count;
    if (!hit) {
        int rc = fill_pages(rt, r, fault.offset, count * PAGE);
        if (rc)
            return rc;
        for (size_t i = page; i < page + count; ++i)
            r->pages->ready[i / 8] |= 1u << (i % 8);
    }
    if (count > PACHA_BATCH)
        count = PACHA_BATCH;
    uint64_t offsets[PACHA_BATCH];
    for (size_t i = 0; i < count; ++i)
        offsets[i] = fault.offset + i * PAGE;
    struct pacha_list list = {(uintptr_t)offsets, count};
    struct pacha_supply data = {fault.id, (uintptr_t)&list, r->pages->fd, PACHA_SHARE_BATCH};
    return pacha_sys_pager_supply(rt->pager->port, data);
}

static void *worker(void *arg)
{
    filed_runtime_t *rt = arg;
    struct filed_pager *p = rt->pager;
    uint64_t next_reap = 0;
    while (!atomic_load(&p->stopping)) {
        struct pacha_time now;
        if (pacha_sys_time_read((struct pacha_value){PACHA_MONOTONIC}, &now))
            abort();
        /* Busy readers must not postpone reclaim indefinitely. Bound the
         * wait as well so shutdown can join the receiver before port close. */
        if (now.ns >= next_reap) {
            rx_lock(rt);
            reap(rt, false);
            rx_unlock(rt);
            next_reap = now.ns + 100000000;
        }
        struct pacha_value deadline = {next_reap};
        struct pacha_fault fault;
        int rc = pacha_sys_pager_receive(p->port, deadline, &fault);
        if (rc == PACHA_TIMEOUT || rc == PACHA_AGAIN)
            continue;
        if (rc)
            abort();
        rx_lock(rt);
        struct filed_pager_record *r = p->records;
        while (r && r->cookie != fault.cookie)
            r = r->next;
        if (r && rt->storage_generation) {
            rt->actor = r->client;
            rc = supply(rt, r, fault);
            rt->actor = NULL;
        }
        if (rc <= 0) {
            /* A stale handle must not poison later mappings of the same
             * inode. Existing mappings retain their inspected pages. */
            if (r && r->cached && rc != PACHA_CANCELLED) {
                filed_storage_stat_t stale = r->stat;
                stale.snapshot_valid = 0;
                filed_snapshot_cache_observe(&rt->snapshots, rt->storage_generation, &stale);
            }
            struct pacha_failure failure = {fault.id, PACHA_IO_ERROR, 0};
            pacha_sys_pager_fail(p->port, failure);
        }
        rx_unlock(rt);
    }
    return NULL;
}

int rx_start(filed_runtime_t *rt)
{
    struct filed_pager *p = calloc(1, sizeof *p);
    if (!p)
        return -ENOMEM;
    struct pacha_alloc a = {{PACHA_NO_FD, 0, PACHA_R_BIND | PACHA_R_RECV | PACHA_R_SUPPLY}, 64};
    p->port = pacha_sys_pager_create(a);
    if (p->port >= 0) {
        if (pthread_mutex_init(&p->lock, NULL)) {
            pacha_sys_fd_close(p->port);
            free(p);
            return -ENOMEM;
        }
        rt->pager = p;
        if (!pthread_create(&p->thread, NULL, worker, rt))
            return 0;
        pthread_mutex_destroy(&p->lock);
        pacha_sys_fd_close(p->port);
        rt->pager = NULL;
    }
    free(p);
    return -ENOMEM;
}

void rx_stop(filed_runtime_t *rt)
{
    struct filed_pager *p = rt->pager;
    if (!p)
        return;
    atomic_store(&p->stopping, true);
    pthread_join(p->thread, NULL);
    filed_snapshot_cache_clear(&rt->snapshots);
    pacha_sys_fd_close(p->port);
    reap(rt, true);
    pthread_mutex_destroy(&p->lock);
    free(p);
    rt->pager = NULL;
}
