/* SPDX-License-Identifier: MIT */
#include "files.h"
#include "authority.h"
#include <sys/stat.h>

/* 書込み可能な写像はFileD内で破棄してから、読み取り権だけを渡す。 */
static int fill(filed_runtime_t *rt,
                uint64_t handle,
                uint64_t offset,
                size_t length,
                const filed_storage_stat_t *stat,
                int fd,
                int *valid)
{
    unsigned rw = PACHA_VM_READ | PACHA_VM_WRITE;
    struct pacha_mapping map = {.source = fd,
                                .bytes = length,
                                .address = 0x60000000,
                                .protection = rw,
                                .ceiling = rw,
                                .placement = PACHA_HINT};
    struct pacha_value address;
    if (pacha_sys_memory_map(PACHA_LIBC_SELF, (struct pacha_list){(uintptr_t)&map, 1}, &address, 1))
        return -ENOMEM;
    size_t pos = 0;
    int rc = 0;
    while (pos < length && offset + pos < stat->size) {
        size_t n = length - pos, got = 0;
        if (n > FILE_WINDOW)
            n = FILE_WINDOW;
        if (n > stat->size - offset - pos)
            n = stat->size - offset - pos;
        rc = filed_storage_snapshot_pread(
            rt, handle, offset + pos, (void *)(address.value + pos), n, &got, stat, valid);
        if (rc || !got) {
            *valid = 0;
            break;
        }
        pos += got;
    }
    if (pacha_sys_memory_unmap(PACHA_LIBC_SELF, (struct pacha_range){address.value, length}))
        return -EIO;
    return rc;
}

int filed_snapshot(filed_runtime_t *rt,
                   struct filed_file *file,
                   struct file_request q,
                   struct ipc_inbox *box)
{
    if (!rt->actor || !file->opened || !file->readable || file->executable)
        return -EBADF;
    if (q.offset < 0 || q.offset % 4096 || !q.length || q.length % 4096)
        return -EINVAL;

    kb2_fs_request_t check = {.opcode = KB2_FILESYSTEM_OP_PREAD,
                              .mode = KB2_FILESYSTEM_SNAPSHOT_QUERY};
    int rc = authorize(rt, &check);
    if (rc)
        return rc;
    filed_storage_stat_t stat;
    rc = filed_storage_snapshot_stat(rt, file->handle, &stat);
    if (rc)
        return rc;
    if (!S_ISREG(stat.mode))
        return -ENODEV;
    /* 大きな範囲はkobox2のPagerを読取り専用で共有し、書込みは呼出側のCOWに任せる。
     * EOFを越える範囲ではゼロ埋めの契約を保つため、クライアントの分割読込みに戻す。 */
    if (q.length > rt->bootstrap.queue_arena_bytes) {
        if ((uint64_t)q.offset + q.length > stat.size)
            return -E2BIG;
        q.flags = 0;
        return filed_shared(rt, file, q, box);
    }
    filed_snapshot_cache_t *cache = &rt->snapshots;
    filed_snapshot_cache_observe(cache, rt->storage_generation, &stat);
    filed_snapshot_cache_reserve_fds(cache);
    uint64_t start = 0, rights = PACHA_R_READ | PACHA_R_DUP | PACHA_R_TRANSFER;
    int fd;
    int hit = filed_snapshot_cache_get(cache, &stat, q.offset, q.length, rights, &fd, &start);
    if (hit < 0)
        return hit;
    if (!hit) {
        struct pacha_alloc alloc = {{PACHA_NO_FD, 0, rights | PACHA_R_WRITE}, q.length};
        fd = pacha_sys_memory_create(alloc);
        if (fd < 0)
            return -ENOMEM;
        int valid = stat.snapshot_valid;
        rc = fill(rt, file->handle, q.offset, q.length, &stat, fd, &valid);
        if (!rc && valid)
            filed_snapshot_cache_put(cache, &stat, q.offset, q.length, fd);
    }
    if (!rc) {
        struct file_response response = {.result = start};
        struct pacha_message message;
        ipc_message(&message, &response, sizeof response);
        ipc_attach(&message, fd, PACHA_R_READ);
        rc = ipc_reply(box, &message);
    }
    pacha_sys_fd_close(fd);
    return rc;
}
