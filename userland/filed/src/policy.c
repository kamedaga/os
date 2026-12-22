/* SPDX-License-Identifier: MIT */
#include "dispatch/files.h"
#include "filed/storage.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>

static bool valid_name(const char *name, size_t capacity)
{
    const char *alphabet = "abcdefghijklmnopqrstuvwxyz0123456789_";
    return name[0] && memchr(name, 0, capacity) && !name[strspn(name, alphabet)];
}

/* 照会に必要なノードだけを選ぶ。クラス名と権限名は各一要素に限る。 */
static int node_path(unsigned node, const struct file_policy_query *q, char *path, size_t size)
{
    const char *base = "/sys/fs/selinux";
    switch (node) {
    case POLICY_STATUS:
        return snprintf(path, size, "%s/status", base);
    case POLICY_CONTEXT:
        return snprintf(path, size, "%s/context", base);
    case POLICY_ACCESS:
        return snprintf(path, size, "%s/access", base);
    case POLICY_CLASS:
    case POLICY_PERMISSION:
        if (!valid_name(q->kind, sizeof q->kind)) {
            return -EINVAL;
        }
        if (node == POLICY_CLASS) {
            return snprintf(path, size, "%s/class/%s/index", base, q->kind);
        }
        if (!valid_name(q->permission, sizeof q->permission)) {
            return -EINVAL;
        }
        return snprintf(path, size, "%s/class/%s/perms/%s", base, q->kind, q->permission);
    default:
        return -EINVAL;
    }
}

/* 一問ごとに同じ open file description で書いて読む。
 * 利用側にハンドルを公開せず、失敗時もこの中で閉じる。 */
static int transaction(filed_runtime_t *rt, struct filed_file *file, size_t length)
{
    long type = filed_storage_type(rt, file->handle);
    if (type != 0xf97cff8cL) {
        return type < 0 ? type : -ENODEV;
    }
    if (length) {
        struct file_request write = {.op = FILE_WRITE, .length = length};
        long result = filed_file_request(rt, file, write, NULL);
        if (result != (long)length) {
            return result < 0 ? result : -EIO;
        }
    }

    struct file_request read = {.op = FILE_READ, .length = file->window_size};
    return filed_file_request(rt, file, read, NULL);
}

int filed_policy_query(filed_runtime_t *rt, unsigned char *window, unsigned node)
{
    struct file_policy_query q;
    memcpy(&q, window, sizeof q);

    char path[160];
    int size = node_path(node, &q, path, sizeof path);
    if (size < 0 || (size_t)size >= sizeof path) {
        return -EINVAL;
    }

    size_t length = 0;
    if (node == POLICY_CONTEXT || node == POLICY_ACCESS) {
        length = strnlen(q.question, sizeof q.question);
        if (!length || length == sizeof q.question) {
            return -EINVAL;
        }
    }

    struct filed_file file = {
        .opened = true,
        .window = (unsigned char *)q.question,
        .window_size = sizeof q.question,
    };
    int flags = (length ? O_RDWR : O_RDONLY) | O_NOFOLLOW;
    int error = filed_storage_open(rt, 0, path, flags, 0, 0022, &file.handle);
    if (error) {
        return error;
    }
    int result = transaction(rt, &file, length);
    error = filed_file_close(rt, &file);
    if (result < 0) {
        return result;
    }
    if ((size_t)result > file.window_size) {
        return -EPROTO;
    }
    memcpy(window, file.window, result);
    return error ? error : result;
}
