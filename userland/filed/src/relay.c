/* SPDX-License-Identifier: MIT */
#include "dispatch/authority.h"
#include "dispatch/rx.h"
#include <fcntl.h>
#include <string.h>

int filed_file_close(filed_runtime_t *rt, struct filed_file *file)
{
    if (file->lane) {
        return filed_detach(rt, file);
    }
    if (!file->opened) {
        return 0;
    }
    file->opened = false;
    if (file->source) {
        struct exec_source *source = file->source;
        file->source = NULL;
        return exec_source_close(rt, source);
    }
    return file->executable ? filed_storage_exec_close(rt, file->handle)
                            : filed_storage_close(rt, file->handle);
}

int filed_open_path(filed_runtime_t *rt, struct filed_file *file, struct file_request q,
                    const char *path)
{
    if (!q.length || q.length > FILE_PATH_MAX) {
        return -ENAMETOOLONG;
    }
    if ((path[0] != '/' && !q.directory) || path[q.length - 1] ||
        memchr(path, 0, q.length - 1)) {
        return -EINVAL;
    }

    int rc;
    if (q.op == FILE_EXEC) {
        /* 実行専用の利用端は Supervisor が保有する。 */
        if (rt->actor && !rt->actor->exec_reader) {
            return -EPERM;
        }

        rc = filed_storage_exec_at(rt, q.directory, path, q.flags, &file->handle);
    } else {
        if (!rt->actor) {
            return -EPERM;
        }
        kb2_fs_request_t open = {.opcode = KB2_FILESYSTEM_OP_OPENAT2, .flags = q.flags};
        rc = authorize(rt, &open);
        if (rc) {
            return rc;
        }
        bool creates = (q.flags & O_CREAT) || (q.flags & O_TMPFILE) == O_TMPFILE;
        unsigned mode = creates ? q.mode & 07777 : 0;
        unsigned mask = q.use_mask ? q.creation_mask : rt->actor->creation_mask;
        if (mask > 0777) {
            return -EINVAL;
        }
        rc = filed_storage_open(rt, q.directory, path, q.flags, mode, mask, &file->handle);
    }
    if (!rc) {
        file->opened = true;
        file->readable = (q.flags & O_ACCMODE) != O_WRONLY && !(q.flags & 010000000u);
        file->writable = (q.flags & O_ACCMODE) == O_RDWR && file->readable;
        file->executable = q.op == FILE_EXEC;
    }
    return rc;
}

static int open_file(filed_runtime_t *rt, struct filed_file *file, struct file_request q)
{
    char path[FILE_PATH_MAX];
    if (!q.length || q.length > sizeof path) {
        return -ENAMETOOLONG;
    }
    /* 呼出元が書き換えられる窓から一度だけ取り込み、検査と送信に同じ値を使う。 */
    memcpy(path, file->window, q.length);
    return filed_open_path(rt, file, q, path);
}

static int stat_file(filed_runtime_t *rt, struct filed_file *file, struct file_info *info)
{
    filed_storage_stat_t st;
    int rc = file->executable ? filed_storage_exec_stat(rt, file->handle, &st)
                              : filed_storage_stat(rt, file->handle, &st);
    if (rc) {
        return rc;
    }
    *info = (struct file_info){.inode = st.inode,
                               .size = st.size,
                               .blocks = st.blocks,
                               .mode = st.mode,
                               .uid = st.uid,
                               .gid = st.gid,
                               .links = st.nlink,
                               .block_size = st.block_size};
    return 0;
}

int64_t filed_file_request(filed_runtime_t *rt, struct filed_file *file, struct file_request q,
                           struct file_info *info)
{
    if (q.length > (file->executable && q.op == FILE_PREAD ? file->window_size : FILE_WINDOW)) {
        return -EINVAL;
    }
    if (q.op == FILE_EXCHANGE) {
        return filed_exchange(rt, file, q.length);
    }
    if (q.op == FILE_OPEN || q.op == FILE_EXEC) {
        return file->opened ? -EBADF : open_file(rt, file, q);
    }
    if (!file->opened) {
        return -EBADF;
    }
    if (q.op == FILE_FS_TYPE) {
        long type = filed_storage_type(rt, file->handle);
        if (type < 0) {
            return type;
        }
        memcpy(file->window, &type, sizeof type);
        return 0;
    }
    if (q.op == FILE_EXEC_ATTRIBUTES) {
        if (!file->executable || !rt->actor || !rt->actor->exec_reader) {
            return -EPERM;
        }

        return filed_storage_exec_attributes(rt, file->handle, file->window);
    }

    kb2_fs_request_t r = {.handle = file->handle};
    size_t input = 0, output = 0;
    switch (q.op) {
    case FILE_PREAD:
        r.opcode = KB2_FILESYSTEM_OP_PREAD;
        break;
    case FILE_STAT:
        r.opcode = KB2_FILESYSTEM_OP_STATX;
        break;
    case FILE_READ:
        r.opcode = KB2_FILESYSTEM_OP_READ;
        output = r.length = q.length;
        break;
    case FILE_WRITE:
        r.opcode = KB2_FILESYSTEM_OP_WRITE;
        r.data = (kb2_fs_span_t){KB2_FILESYSTEM_REQUEST_SIZE, q.length};
        input = r.length = q.length;
        break;
    case FILE_SYNC:
        r.opcode = KB2_FILESYSTEM_OP_FSYNC;
        break;
    case FILE_SEEK:
        r.opcode = KB2_FILESYSTEM_OP_LSEEK;
        r.offset = q.offset;
        r.flags = q.flags;
        break;
    default:
        return -EINVAL;
    }
    if (file->executable && q.op != FILE_STAT && q.op != FILE_PREAD) {
        return -EPERM;
    }
    int rc = authorize(rt, &r);
    if (rc) {
        return rc;
    }
    if (q.op == FILE_STAT) {
        return stat_file(rt, file, info);
    }
    if (q.op == FILE_PREAD) {
        size_t got = 0;
        if (q.offset < 0) {
            return -EINVAL;
        }
        rc = file->executable ? filed_storage_exec_pread(rt, file->handle, q.offset,
                                                         file->window, q.length, &got)
                              : filed_storage_pread(rt, file->handle, q.offset, file->window,
                                                    q.length, &got);
        return rc ? rc : (int64_t)got;
    }
    kb2_fs_response_t response;
    rc = filed_storage_request(rt, &r, file->window, input, &response, file->window, output);
    if (rc) {
        return rc;
    }
    if (q.op == FILE_READ && response.data_length != (uint64_t)response.result) {
        return -EPROTO;
    }
    return response.result;
}
