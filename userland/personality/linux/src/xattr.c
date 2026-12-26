#define _GNU_SOURCE
#include "virtual.h"
#include "../../../../kobox2/linux-sandbox/kobox/boot/fs_xattr.h"
#include <kobox2/filesystem.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int __pacha_file_handle(int, uint64_t *);
long __pacha_exchange(kb2_fs_request_t, const void *, size_t, void *, size_t);

enum { NAME_BYTES = 256, VALUE_BYTES = 65536 };
enum { STORAGE, TERMINAL_ATTRIBUTE };

/* x86_64 では各操作の syscall が path, lpath, fd の順に並ぶ。 */
static const unsigned operations[] = {FS_XATTR_SET, FS_XATTR_GET, FS_XATTR_LIST,
                                      FS_XATTR_REMOVE};

static int target(registers *r, kb2_fs_request_t *request, char *path,
                  struct terminal_ref *tty)
{
    switch (r->rax) {
    case SYS_flistxattr:
    case SYS_fsetxattr:
    case SYS_fgetxattr:
    case SYS_fremovexattr: {
        int native = native_file(r->rdi);
        struct description *s = description_for(r->rdi);
        if (s && s->kind == TERMINAL) {
            *tty = s->state->terminal;
            return TERMINAL_ATTRIBUTE;
        }
        if (!s && native >= 0 && native < 3 && launch_info()->terminal) {
            tty->number = 0;
            return TERMINAL_ATTRIBUTE;
        }
        if (native < 3) {
            return file_identity(r->rdi) ? -EOPNOTSUPP : -EBADF;
        }

        request->flags = AT_EMPTY_PATH;
        return __pacha_file_handle(native, &request->handle);
    }
    case SYS_llistxattr:
    case SYS_lsetxattr:
    case SYS_lgetxattr:
    case SYS_lremovexattr:
        request->flags = AT_SYMLINK_NOFOLLOW;
        break;
    }

    const char *name = (const void *)r->rdi;
    if (!name) {
        return -EFAULT;
    }
    if (!*name) {
        return -ENOENT;
    }

    int error = resolve_path(AT_FDCWD, name, path);
    if (error > 0) {
        tty->number = terminal_number(path);
        if (tty->number >= 0 || !strcmp(path, "/dev/tty")) {
            return TERMINAL_ATTRIBUTE;
        }
    }
    if (error) {
        return error < 0 ? error : -EOPNOTSUPP;
    }

    /* リンクに続く .. や末尾の / は VFS に解決させる。 */
    const char *cwd = working_directory();
    int length;
    if (*name == '/') {
        length = snprintf(path, 4096, "%s", name);
    } else {
        length = snprintf(path, 4096, "%s/%s", cwd[1] ? cwd : "", name);
    }
    if (length < 0 || length >= 4096) {
        return -ENAMETOOLONG;
    }

    request->path.offset = KB2_FILESYSTEM_REQUEST_SIZE;
    request->path.length = strlen(path) + 1;
    return 0;
}

long linux_xattr(registers *r)
{
    unsigned index = (r->rax - SYS_setxattr) / 3;
    if (index >= sizeof operations / sizeof *operations) {
        return -ENOSYS;
    }
    unsigned op = operations[index];
    bool write = op == FS_XATTR_SET || op == FS_XATTR_REMOVE;
    kb2_fs_request_t request = {
        .opcode = write ? KB2_FILESYSTEM_OP_FCHMODAT : KB2_FILESYSTEM_OP_STATX,
        .mode = op,
    };

    char path[4096];
    struct terminal_ref tty = {0};
    int destination = target(r, &request, path, &tty);
    if (destination < 0) {
        return destination;
    }

    size_t used = request.path.length;
    const char *attr = (const void *)r->rsi;
    if (op != FS_XATTR_LIST) {
        if (!attr) {
            return -EFAULT;
        }
        size_t length = strnlen(attr, NAME_BYTES);
        if (!length || length == NAME_BYTES) {
            return -ERANGE;
        }

        request.second_path.offset = KB2_FILESYSTEM_REQUEST_SIZE + used;
        request.second_path.length = length + 1;
        used += length + 1;
    }

    void *value = (void *)(op == FS_XATTR_LIST ? r->rsi : r->rdx);
    size_t size = op == FS_XATTR_LIST ? r->rdx : r->r10;
    if (op == FS_XATTR_REMOVE) {
        size = 0;
    }
    if (op == FS_XATTR_SET && (r->r8 & ~3ull)) {
        return -EINVAL;
    }
    if (size > VALUE_BYTES) {
        if (write) {
            return -E2BIG;
        }
        size = VALUE_BYTES;
    }
    if (size && !value) {
        return -EFAULT;
    }

    if (destination != STORAGE) {
        return tty_xattr(op, &tty, attr, value, size, r->r8);
    }

    request.length = size;
    unsigned char *payload = malloc(used + (write ? size : 0) + 1);
    if (!payload) {
        return -ENOMEM;
    }
    memcpy(payload, path, request.path.length);
    if (request.second_path.length) {
        memcpy(payload + request.path.length, attr, request.second_path.length);
    }
    if (op == FS_XATTR_SET) {
        request.mask = r->r8;
        if (size) {
            request.data.offset = KB2_FILESYSTEM_REQUEST_SIZE + used;
            request.data.length = size;
            memcpy(payload + used, value, size);
            used += size;
        }
    }

    void *out = !write && size ? value : NULL;
    long result = __pacha_exchange(request, payload, used, out, out ? size : 0);
    free(payload);
    return result;
}
