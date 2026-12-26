#define _GNU_SOURCE
#include "descriptors.h"
#include <fcntl.h>
#include <pacha/channel.h>
#include <string.h>
#include <sys/stat.h>

static int connect_fifo(int token, int flags, struct ipc_inbox *box)
{
    int both = (flags & O_ACCMODE) == O_RDWR;
    if (box->delivery.message.count != 1u + both) return -EIO;
    int fd = install_stream(FIFO, ipc_detach(box, 0), flags & (O_CLOEXEC | O_NONBLOCK | O_ACCMODE));
    if (fd < 0) return fd;
    struct description *s = description_for(fd);
    s->token = token;
    s->writer = both ? ipc_detach(box, 1) : -1;
    if (flags & O_NONBLOCK) return fd;
    for (;;) {
        job_clear();
        int state = job_call(LPRS_FIFO_STATE, token, 0);
        if (state < 0) break;
        if (state & FIFO_CONNECTED) return fd;
        if (job_interrupted() || job_wait(FIFO_CHANGED | SIGNAL_CHANGED, PACHA_FOREVER)) break;
    }
    close_stream(fd);
    return -EINTR;
}

static long request(int op, const char *path, int flags, struct stat *st)
{
    if (!path) return -EFAULT;
    struct lprs_path req = {.request = {.op = op, .value = flags}};
    while (*path == '/') ++path;
    while (path[0] == '.' && path[1] == '/') path += 2;
    if (!*path) return -ENOENT;
    size_t length = strnlen(path, sizeof req.path);
    if (length == sizeof req.path) return op == LPRS_FIFO_CREATE ? -ENAMETOOLONG : -ENOENT;
    /* unix_named と同じ正規化済みの名前で調べる。作成時には省略しない。 */
    if (op != LPRS_FIFO_CREATE &&
        (!lpr_possible_length(length + 2) || !lpr_possible_path(path, length)))
        return -ENOENT;
    memcpy(req.path, path, length + 1);
    struct pacha_message msg;
    ipc_message(&msg, &req, sizeof req);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct lprs_response reply = {.result = -EIO};
    struct pacha_receive limit = {sizeof reply, 2, PACHA_FOREVER};
    if (!ipc_call(job_port(), &msg, limit, &box) && box.delivery.message.size == sizeof reply)
        memcpy(&reply, box.delivery.message.data, sizeof reply);
    int rc = reply.result;
    if (rc >= 0 && op == LPRS_FIFO_OPEN) {
        rc = connect_fifo(reply.result, flags, &box);
        if (rc < 0 && rc != -EINTR) job_call(LPRS_FIFO_CLOSE, reply.result, 0);
    } else if (rc >= 0 && op == LPRS_FIFO_STAT) {
        if (!st) rc = -EFAULT;
        else {
            *st = (struct stat){.st_mode = (reply.status ? S_IFSOCK : S_IFIFO) | rc, .st_nlink = 1, .st_uid = reply.uid, .st_gid = reply.gid};
            rc = 0;
        }
    }
    ipc_release(&box);
    return rc;
}

long fifo_path(registers *r)
{
    int at = r->rax == SYS_openat || r->rax == SYS_mknodat || r->rax == SYS_newfstatat ||
             r->rax == SYS_unlinkat;
    const char *path = (void *)(at ? r->rsi : r->rdi);
    long arg = at ? r->rdx : r->rsi;
    if (at && path && path[0] != '/' && (int)r->rdi != AT_FDCWD) return -ENOENT;
    switch (r->rax) {
    case SYS_mknod: case SYS_mknodat: {
        if (!S_ISFIFO(arg)) return -EOPNOTSUPP;
        struct stat st;
        long rc = __pachaos_native_syscall(SYS_lstat, (long)path, (long)&st, 0, 0, 0, 0);
        if (!rc) return -EEXIST;
        if (rc != -ENOENT) return rc;
        return request(LPRS_FIFO_CREATE, path, arg, NULL);
    }
    case SYS_open: case SYS_openat:
        if (!lpr_named_active()) return -ENOENT;
        return request(LPRS_FIFO_OPEN, path, arg, NULL);
    case SYS_stat: case SYS_lstat: case SYS_newfstatat:
        if (!lpr_named_active()) return -ENOENT;
        return request(LPRS_FIFO_STAT, path, 0, (void *)arg);
    case SYS_unlink: case SYS_unlinkat:
        if (!lpr_named_active()) return -ENOENT;
        return request(LPRS_FIFO_UNLINK, path, 0, NULL);
    default: return -ENOENT;
    }
}

int fifo_events(struct description *s, unsigned wanted)
{
    int state = job_call(LPRS_FIFO_STATE, s->token, 0);
    if (state < 0) return POLLERR;
    int result = 0;
    int mode = s->state->flags & O_ACCMODE;
    if (mode != O_WRONLY) {
        if ((wanted & POLLIN) && io_ready(s->handle, PACHA_READABLE)) result |= POLLIN;
        if (!(state & FIFO_WRITERS) && (state & FIFO_CONNECTED)) result |= POLLHUP;
    }
    if (mode != O_RDONLY) {
        if (!(state & FIFO_READERS)) result |= POLLERR;
        int fd = mode == O_RDWR ? s->writer : s->handle;
        if ((wanted & POLLOUT) && io_ready(fd, PACHA_WRITABLE)) result |= POLLOUT;
    }
    return result;
}
