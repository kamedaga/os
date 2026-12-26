/* SPDX-License-Identifier: MIT */
#include "rx.h"
#include "authority.h"
#include "../../../kobox2/linux-sandbox/kobox/boot/fs_exec_attributes.h"
#include <elf.h>
#include <filed/scan.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* 本文と .eh_frame は同じハンドルから読み、全転送で変更番号を確認する。
 * 1 回の長さは storage_pread が実際のキュー容量に合わせる。 */
int snapshot_read(void *context, uint64_t offset, uint8_t *dst, size_t bytes)
{
    struct snapshot_reader *r = context;
    if (offset > r->stat->size || bytes > r->stat->size - offset)
        return -EIO;
    while (bytes) {
        size_t got = 0;
        int rc = r->executable
                     ? filed_storage_exec_pread(r->rt, r->handle, offset, dst, bytes, &got)
                     : filed_storage_snapshot_pread(r->rt, r->handle, offset, dst, bytes,
                                                    &got, r->stat, &r->valid);
        if (rc || !got)
            return rc ? rc : -EIO;
        offset += got;
        dst += got;
        bytes -= got;
    }
    return 0;
}

static int allocate(size_t bytes, int executable)
{
    uint64_t rights = PACHA_R_READ | PACHA_R_WRITE | PACHA_R_DUP | PACHA_R_TRANSFER;
    if (executable)
        rights |= PACHA_R_MAP_EXEC;
    struct pacha_alloc alloc = {{PACHA_NO_FD, 0, rights}, bytes};
    int fd = pacha_sys_memory_create(alloc);
    return fd < 0 ? -ENOMEM : fd;
}

/* exec の直前に取得した ELF 全体から、同じ変更番号の範囲だけを借りる。
 * 生データは書き換えず、実行権のある別の領域で必ず命令を検査する。 */
static bool copy_program(struct snapshot_reader *r, struct file_request q, unsigned char *dst)
{
    uint64_t start;
    int fd;
    uint64_t rights = PACHA_R_READ | PACHA_R_DUP | PACHA_R_TRANSFER;
    int hit = filed_snapshot_cache_get(&r->rt->snapshots, r->stat, q.offset, q.length,
                                       rights, &fd, &start);
    if (hit <= 0)
        return false;

    size_t bytes = start + q.length;
    const unsigned char *src = file_readonly_window(fd, bytes);
    pacha_sys_fd_close(fd);
    if (!src)
        return false;
    memcpy(dst, src + start, q.length);
    file_unmap_window((void *)src, bytes);
    return true;
}

static int fill(struct snapshot_reader *r, struct file_request q, int fd)
{
    unsigned char *data = file_map_window(fd, q.length);
    if (!data)
        return -ENOMEM;

    uint64_t offset = q.offset;
    uint64_t available = offset < r->stat->size ? r->stat->size - offset : 0;
    size_t size = available < q.length ? available : q.length;
    int rc = 0;
    if (size && !(r->executable && q.op == FILE_RX && copy_program(r, q, data)))
        rc = snapshot_read(r, offset, data, size);
    if (!rc && q.op == FILE_RX) {
        struct scan_source source = {snapshot_read, r, r->stat->size, offset};
        rc = scan_segment(data, size, &source);
    }

    /* 書き込み可能な窓を閉じてからコードを公開する。 */
    struct pacha_range range = {(uintptr_t)data, q.length};
    if (pacha_sys_memory_unmap(PACHA_LIBC_SELF, range))
        rc = -EIO;
    return rc;
}

enum { LAZY_EXEC_MIN = 4 * 1024 * 1024 };

int filed_snapshot(filed_runtime_t *rt,
                   struct filed_file *file,
                   struct file_request q,
                   struct ipc_inbox *box)
{
    if (!rt->actor || !file->opened)
        return -EBADF;
    if (file->executable) {
        if (!rt->actor->exec_reader)
            return -EPERM;
    } else if (!file->readable) {
        return -EBADF;
    }
    if (q.offset < 0 || q.offset % 4096 || !q.length || q.length % 4096 ||
        q.offset > INT64_MAX - q.length || q.flags)
        return -EINVAL;

    int rx = q.op == FILE_RX;
    uint64_t requested = q.length;
    bool large_data = !rx && !file->executable && q.length > rt->bootstrap.queue_arena_bytes;

    int rc = 0;
    filed_storage_stat_t stat;
    if (file->executable) {
        rc = filed_storage_exec_stat(rt, file->handle, &stat);
        if (rc)
            return rc;
        /* Keep exec-handle snapshots in an isolated cache key namespace so
         * their statx-derived cookie never collides with snapshot_stat. */
        stat.filesystem |= UINT64_C(1) << 63;
    } else {
        kb2_fs_request_t check = {.opcode = KB2_FILESYSTEM_OP_PREAD,
                                  .mode = KB2_FILESYSTEM_SNAPSHOT_QUERY};
        rc = authorize(rt, &check);
        /* Check the current credentials and mount even on a cache hit.
         * Older owners, mutable files and entirely anonymous ranges
         * stay on the original shared-view path, including its EOF rules. */
        if (large_data) {
            if (rc)
                return filed_shared(rt, file, q, box);
            rc = filed_storage_map_read_stat(rt, file->handle, &stat);
            if (rc && rc != -EINVAL && rc != -ENODEV && rc != -EOPNOTSUPP)
                return rc;
            if (rc || !stat.snapshot_valid || (uint64_t)q.offset >= stat.size)
                return filed_shared(rt, file, q, box);
            /* ELF reservations often extend past EOF. Publish only the
             * file prefix so the caller can supply anonymous BSS pages. */
            uint64_t available = stat.size - q.offset;
            if (available < q.length)
                q.length = (available + 4095) & ~UINT64_C(4095);
        } else if (!rc) {
            rc = rx ? filed_storage_rx_stat(rt, file->handle, &stat)
                    : filed_storage_snapshot_stat(rt, file->handle, &stat);
        }
        if (rc)
            return rc;
    }
    if (!S_ISREG(stat.mode))
        return -ENODEV;

    filed_snapshot_cache_t *cache = &rt->snapshots;
    filed_snapshot_cache_observe(cache, rt->storage_generation, &stat);
    filed_snapshot_cache_reserve_fds(cache);
    uint64_t rights = PACHA_R_READ | PACHA_R_DUP | PACHA_R_TRANSFER;
    if (rx) rights |= PACHA_R_MAP_EXEC;
    uint64_t start = 0;
    int fd;
    int hit = filed_snapshot_cache_get_variant(cache, &stat, q.offset, q.length,
                                                rights, rx, &fd, &start, NULL);
    if (hit < 0)
        return hit;
    /* Dense executable segments benefit from a single scan and reuse.
     * Only the raw image of a large program is supplied on demand. */
    bool lazy = file->executable ? !rx && stat.size >= LAZY_EXEC_MIN : rx || large_data;
    if (!hit && lazy && stat.snapshot_valid && q.length > 65536) {
        fd = rx_create(rt, file, &stat, q);
        if (fd < 0 && !rt->storage_generation)
            return -EIO;
        hit = fd >= 0;
    }
    if (!hit && large_data) {
        q.length = requested;
        return filed_shared(rt, file, q, box);
    }
    if (!hit) {
        fd = allocate(q.length, rx);
        if (fd < 0)
            return fd;
        struct snapshot_reader reader = {rt, file->handle, &stat, stat.snapshot_valid, file->executable};
        rc = fill(&reader, q, fd);
        if (!rc && reader.valid)
            filed_snapshot_cache_put_variant(cache, &stat, q.offset, q.length, fd, rx);
    }
    if (!rc) {
        struct file_response response = {.result = start, .info.size = q.length};
        struct pacha_message message;
        ipc_message(&message, &response, sizeof response);
        uint64_t reply_rights = PACHA_R_READ | (rx ? PACHA_R_MAP_EXEC : 0) |
                                (file->executable ? PACHA_R_TRANSFER : 0);
        ipc_attach(&message, fd, reply_rights);
        rc = ipc_reply(box, &message);
    }
    pacha_sys_fd_close(fd);
    return rc;
}

/* キャッシュ済みの exec イメージについて ELF 種別と PF_X セグメント位置を
 * (storage_generation, filesystem, inode, change_cookie, size) ごとに保持する。 */
struct exec_meta {
    uint64_t generation;
    uint64_t filesystem;
    uint64_t inode;
    uint64_t cookie;
    uint64_t size;
    uint32_t rx_offset;
    uint32_t rx_length;
    uint8_t valid;
    uint8_t eligible; /* 0: script/ET_EXEC/invalid -> fallback */
    char interp[32];
};

enum { EXEC_META_SLOTS = 64 };
static struct exec_meta exec_meta_cache[EXEC_META_SLOTS];

static struct exec_meta *exec_meta_find(uint64_t gen, const filed_storage_stat_t *st)
{
    uint64_t h = st->inode ^ (st->filesystem * UINT64_C(0x9e3779b97f4a7c15));
    struct exec_meta *m = &exec_meta_cache[h & (EXEC_META_SLOTS - 1)];
    if (m->valid && m->generation == gen && m->filesystem == st->filesystem &&
        m->inode == st->inode && m->cookie == st->change_cookie && m->size == st->size)
        return m;
    return NULL;
}

static struct exec_meta *exec_meta_put(uint64_t gen, const filed_storage_stat_t *st,
                                       uint32_t rx_offset, uint32_t rx_length, int eligible,
                                       const char *interp)
{
    uint64_t h = st->inode ^ (st->filesystem * UINT64_C(0x9e3779b97f4a7c15));
    struct exec_meta *m = &exec_meta_cache[h & (EXEC_META_SLOTS - 1)];
    *m = (struct exec_meta){
        .generation = gen,
        .filesystem = st->filesystem,
        .inode = st->inode,
        .cookie = st->change_cookie,
        .size = st->size,
        .rx_offset = rx_offset,
        .rx_length = rx_length,
        .valid = 1,
        .eligible = eligible != 0,
    };
    if (interp && interp[0]) {
        strncpy(m->interp, interp, sizeof(m->interp) - 1);
    }
    return m;
}

static int exec_fetch_part(filed_runtime_t *rt, struct filed_file *file,
                           const filed_storage_stat_t *stat, uint64_t offset, uint64_t length,
                           int rx, int *fd_out, uint64_t *start_out)
{
    filed_snapshot_cache_t *cache = &rt->snapshots;
    filed_snapshot_cache_reserve_fds(cache);
    uint64_t rights = PACHA_R_READ | PACHA_R_DUP | PACHA_R_TRANSFER;
    if (rx) rights |= PACHA_R_MAP_EXEC;
    uint64_t start = 0;
    int fd = PACHA_NO_FD;
    int hit = filed_snapshot_cache_get_variant(cache, stat, offset, length,
                                               rights, rx, &fd, &start, NULL);
    if (hit < 0)
        return hit;
    struct file_request q = {.op = rx ? FILE_RX : FILE_SNAPSHOT,
                             .offset = (int64_t)offset, .length = (uint32_t)length};
    bool lazy = !rx && stat->size >= LAZY_EXEC_MIN;
    if (!hit && lazy && stat->snapshot_valid && length > 65536) {
        fd = rx_create(rt, file, stat, q);
        if (fd < 0 && !rt->storage_generation)
            return -EIO;
        hit = fd >= 0;
    }
    if (!hit) {
        fd = allocate(length, rx);
        if (fd < 0)
            return fd;
        struct snapshot_reader reader = {rt, file->handle, stat, stat->snapshot_valid, 1};
        int rc = fill(&reader, q, fd);
        if (rc) {
            pacha_sys_fd_close(fd);
            return rc;
        }
        if (reader.valid)
            filed_snapshot_cache_put_variant(cache, stat, offset, length, fd, rx);
    }
    *fd_out = fd;
    *start_out = start;
    return 0;
}

static bool parse_exec_elf(const unsigned char *bytes, size_t available, size_t size,
                           uint32_t *rx_off, uint32_t *rx_len, char interp[32])
{
    interp[0] = 0;
    if (available < sizeof(Elf64_Ehdr) || memcmp(bytes, ELFMAG, SELFMAG))
        return false;
    const Elf64_Ehdr *h = (const void *)bytes;
    if (h->e_ident[EI_CLASS] != ELFCLASS64 || h->e_ident[EI_DATA] != ELFDATA2LSB ||
        h->e_machine != EM_X86_64 || h->e_type != ET_DYN ||
        h->e_phentsize != sizeof(Elf64_Phdr) || h->e_phoff > available || (h->e_phoff % 8) ||
        h->e_phnum > (available - h->e_phoff) / sizeof(Elf64_Phdr)) {
        return false;
    }
    const Elf64_Phdr *ph = (const void *)(bytes + h->e_phoff);
    for (unsigned i = 0; i < h->e_phnum; ++i) {
        const Elf64_Phdr *s = ph + i;
        if (s->p_type == PT_INTERP && !interp[0] && s->p_filesz >= 2 &&
            s->p_filesz <= 32 && s->p_offset <= available && s->p_filesz <= available - s->p_offset &&
            bytes[s->p_offset] == '/' && !bytes[s->p_offset + s->p_filesz - 1]) {
            memcpy(interp, bytes + s->p_offset, s->p_filesz);
            continue;
        }
        if (s->p_type != PT_LOAD || !(s->p_flags & PF_X) || (s->p_flags & PF_W))
            continue;
        if (!s->p_filesz || (s->p_vaddr % 4096) || (s->p_offset % 4096) ||
            s->p_offset > size || s->p_filesz > size - s->p_offset)
            continue;
        size_t len = (s->p_filesz + 4095) & ~(size_t)4095;
        /* 共有できる RX 領域は一つ。最大の領域を残し、後続の PT_INTERP も探す。 */
        if (s->p_memsz <= len && len <= UINT32_MAX && len > *rx_len) {
            *rx_off = (uint32_t)s->p_offset;
            *rx_len = (uint32_t)len;
        }
    }
    return true;
}

static int inspect_exec(struct snapshot_reader *reader, int fd, size_t length,
                        uint32_t *rx_off, uint32_t *rx_len, int *eligible, char interp[32])
{
    size_t size = reader->stat->size;
    if (size >= LAZY_EXEC_MIN) {
        /* rx_lock 中に自分の pager を呼べない。先頭ページに収まらない
         * プログラムヘッダーは Supervisor 側で従来どおり読む。 */
        _Alignas(Elf64_Ehdr) unsigned char header[4096];
        int rc = snapshot_read(reader, 0, header, sizeof header);
        if (rc) return rc;
        *eligible = parse_exec_elf(header, sizeof header, size, rx_off, rx_len, interp);
    } else {
        const unsigned char *bytes = file_readonly_window(fd, length);
        if (!bytes) return -ENOMEM;
        *eligible = parse_exec_elf(bytes, size, size, rx_off, rx_len, interp);
        file_unmap_window((void *)bytes, length);
    }
    return 0;
}

int filed_exec_bundle(filed_runtime_t *rt, const struct file_inline_open *open,
                      struct ipc_inbox *box)
{
    if (!rt->actor || !rt->actor->exec_reader || !open->request.length ||
        open->request.length > sizeof open->path ||
        !memchr(open->path, 0, open->request.length) || open->path[0] != '/')
        return -EINVAL;

    struct fs_exec_request req = {
        .no_new_privs = open->request.no_new_privs,
        .interpreter = open->request.interpreter,
    };
    struct fs_exec_attributes attrs;
    filed_storage_stat_t stat;
    int rc = filed_storage_exec_probe(rt, open->path, open->request.flags, &req, &attrs, &stat);
    if (!rc) {
        /* 1 RPC の高速経路: 属性・メタ・キャッシュがすべて揃っていれば
         * EXEC_ATTR / EXEC_STAT / EXEC_CLOSE を一切発行せずに返す。 */
        if (!S_ISREG(attrs.mode) || attrs.size < sizeof(Elf64_Ehdr) || attrs.size > INT32_MAX ||
            attrs.has_caps || (!attrs.nosuid && (attrs.mode & 06000)) ||
            (attrs.context[0] && strncmp(attrs.context, rt->actor->exec_context, sizeof attrs.context)) ||
            attrs.size != stat.size || !stat.snapshot_valid) {
            return -EAGAIN;
        }
        stat.filesystem |= UINT64_C(1) << 63;
        filed_snapshot_cache_observe(&rt->snapshots, rt->storage_generation, &stat);
        struct exec_meta *meta = exec_meta_find(rt->storage_generation, &stat);
        if (meta && meta->eligible) {
            uint64_t mapped_len = (attrs.size + 4095) & ~UINT64_C(4095);
            uint64_t rights = PACHA_R_READ | PACHA_R_DUP | PACHA_R_TRANSFER;
            int snap_fd = PACHA_NO_FD, rx_fd = PACHA_NO_FD;
            uint64_t snap_start = 0, rx_start = 0;
            filed_snapshot_cache_reserve_fds(&rt->snapshots);
            int s_hit = filed_snapshot_cache_get_variant(
                &rt->snapshots, &stat, 0, mapped_len, rights, 0, &snap_fd, &snap_start, NULL);
            int r_hit = 1;
            if (s_hit > 0 && !snap_start && meta->rx_length) {
                r_hit = filed_snapshot_cache_get_variant(
                    &rt->snapshots, &stat, meta->rx_offset, meta->rx_length,
                    rights | PACHA_R_MAP_EXEC, 1, &rx_fd, &rx_start, NULL);
            }
            if (s_hit > 0 && !snap_start && r_hit > 0 && !rx_start) {
                struct file_exec_bundle_reply reply = {
                    .result = 0,
                    .size = (uint32_t)attrs.size,
                    .rx_offset = meta->rx_offset,
                    .rx_length = meta->rx_length,
                };
                memcpy(reply.interp, meta->interp, sizeof reply.interp);
                struct pacha_message message;
                ipc_message(&message, &reply, sizeof reply);
                ipc_attach(&message, snap_fd, PACHA_R_READ | PACHA_R_TRANSFER);
                if (rx_fd >= 0)
                    ipc_attach(&message, rx_fd, PACHA_R_READ | PACHA_R_MAP_EXEC | PACHA_R_TRANSFER);
                rc = ipc_reply(box, &message);
                pacha_sys_fd_close(snap_fd);
                if (rx_fd >= 0) pacha_sys_fd_close(rx_fd);
                return rc;
            }
            if (snap_fd >= 0) pacha_sys_fd_close(snap_fd);
            if (rx_fd >= 0) pacha_sys_fd_close(rx_fd);
        }
    } else if (rc != -EINVAL && rc != -EMSGSIZE) {
        return rc;
    }

    uint64_t handle = 0;
    rc = filed_storage_exec_at(rt, 0, open->path, open->request.flags, &handle);
    if (rc)
        return rc;

    memcpy(&attrs, &req, sizeof req);
    rc = filed_storage_exec_attributes(rt, handle, &attrs);
    if (rc) {
        (void)filed_storage_exec_close(rt, handle);
        return rc;
    }

    /* スクリプトや権限遷移・特殊な実行形式は従来の経路に任せる。 */
    if (!S_ISREG(attrs.mode) || attrs.size < sizeof(Elf64_Ehdr) || attrs.size > INT32_MAX ||
        attrs.has_caps || (!attrs.nosuid && (attrs.mode & 06000)) ||
        (attrs.context[0] && strncmp(attrs.context, rt->actor->exec_context, sizeof attrs.context))) {
        (void)filed_storage_exec_close(rt, handle);
        return -EAGAIN;
    }

    rc = filed_storage_exec_stat(rt, handle, &stat);
    if (rc) {
        (void)filed_storage_exec_close(rt, handle);
        return rc;
    }
    stat.filesystem |= UINT64_C(1) << 63;

    struct filed_file file = {.handle = handle, .opened = 1, .executable = 1};
    filed_snapshot_cache_observe(&rt->snapshots, rt->storage_generation, &stat);

    uint64_t mapped_len = (attrs.size + 4095) & ~UINT64_C(4095);
    int snap_fd = PACHA_NO_FD, rx_fd = PACHA_NO_FD;
    uint64_t snap_start = 0, rx_start = 0;
    struct exec_meta *meta = stat.snapshot_valid
                                 ? exec_meta_find(rt->storage_generation, &stat)
                                 : NULL;
    uint32_t rx_off = 0, rx_len = 0;
    int eligible = 0;
    char interp[32] = {0};
    if (attrs.size != stat.size || (meta && !meta->eligible)) {
        rc = -EAGAIN;
        goto out;
    }

    rc = exec_fetch_part(rt, &file, &stat, 0, mapped_len, 0, &snap_fd, &snap_start);
    if (rc || snap_start) {
        if (!rc) rc = -EAGAIN;
        goto out;
    }

    if (meta) {
        rx_off = meta->rx_offset;
        rx_len = meta->rx_length;
        memcpy(interp, meta->interp, sizeof interp);
    } else {
        struct snapshot_reader reader = {rt, handle, &stat, stat.snapshot_valid, 1};
        rc = inspect_exec(&reader, snap_fd, mapped_len, &rx_off, &rx_len, &eligible, interp);
        if (rc) goto out;
        if (stat.snapshot_valid)
            exec_meta_put(rt->storage_generation, &stat, rx_off, rx_len, eligible, interp);
        if (!eligible) {
            rc = -EAGAIN;
            goto out;
        }
    }
    if (rx_len) {
        rc = exec_fetch_part(rt, &file, &stat, rx_off, rx_len, 1, &rx_fd, &rx_start);
        if (rc || rx_start) {
            if (!rc) rc = -EAGAIN;
            goto out;
        }
    }

    struct file_exec_bundle_reply reply = {
        .result = 0,
        .size = (uint32_t)attrs.size,
        .rx_offset = rx_off,
        .rx_length = rx_len,
    };
    memcpy(reply.interp, interp, sizeof reply.interp);
    struct pacha_message message;
    ipc_message(&message, &reply, sizeof reply);
    ipc_attach(&message, snap_fd, PACHA_R_READ | PACHA_R_TRANSFER);
    if (rx_fd >= 0)
        ipc_attach(&message, rx_fd, PACHA_R_READ | PACHA_R_MAP_EXEC | PACHA_R_TRANSFER);
    rc = ipc_reply(box, &message);
out:
    if (snap_fd >= 0) pacha_sys_fd_close(snap_fd);
    if (rx_fd >= 0) pacha_sys_fd_close(rx_fd);
    filed_file_close(rt, &file);
    return rc;
}
