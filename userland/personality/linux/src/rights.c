#define _GNU_SOURCE
#include "unix.h"
#include "virtual.h"
#include <stdlib.h>
#include <fcntl.h>
#include <stdbool.h>
#include <string.h>
#include <sys/mman.h>

int __pacha_files_export(int, struct ipc_inbox *, uint64_t *);
int __pacha_files_import(struct ipc_inbox *, uint64_t, int);

/* 同じ機能の仮想デバイスだけを受信側で再構成する。端末や proc の
 * プロセス固有の参照を、受信者の同名ファイルで置き換えてはいけない。 */
static const char *const device_paths[] = {[UX_NULL] = "/dev/null",
                                           [UX_ZERO] = "/dev/zero",
                                           [UX_FULL] = "/dev/full",
                                           [UX_RANDOM] = "/dev/random",
                                           [UX_URANDOM] = "/dev/urandom"};

static int send_file(int fd, uint64_t ofd)
{
    struct ipc_inbox copy = IPC_INBOX_INIT;
    struct unix_request q = {.cmd = U_PUSH, .arg = UX_FILE, .ofd = ofd};
    int rc = __pacha_files_export(fd, &copy, &q.handle);
    if (!rc) {
        struct pacha_message caps = copy.delivery.message;
        rc = unix_exchange(q, &caps, NULL, NULL);
    }
    ipc_release(&copy);
    return rc;
}

static int send_descriptor(int fd)
{
    struct description *s = description_for(fd);
    if (!s) {
        int native = native_file(fd);
        if (native < 0) {
            return -EBADF;
        }
        return native < 3 ? -EOPNOTSUPP : send_file(native, file_identity(fd));
    }
    struct unix_request q = {.cmd = U_PUSH, .ofd = file_identity(fd)};
    unsigned rights = PACHA_R_WAIT | PACHA_R_DUP | PACHA_R_TRANSFER | PACHA_R_INSPECT;
    switch (s->kind) {
    case PIPE_IN:
        q.arg = UX_READ;
        rights |= PACHA_R_READ;
        break;
    case PIPE_OUT:
        q.arg = UX_WRITE;
        rights |= PACHA_R_WRITE;
        break;
    case COUNTER:
        q.arg = UX_EVENT;
        rights |= PACHA_R_READ | PACHA_R_WRITE;
        break;
    case MEMFILE:
        q.arg = UX_MEMORY;
        rights =
            PACHA_R_READ | PACHA_R_WRITE | PACHA_R_RESIZE | PACHA_R_TRANSFER | PACHA_R_INSPECT;
        break;
    case TIMER:
        q.arg = UX_TIMER;
        q.handle = s->clock;
        rights |= PACHA_R_READ | PACHA_R_CONFIG | PACHA_R_INSPECT;
        break;
    case SIGNALS:
        q.arg = UX_SIGNAL;
        break;
    case VIRTUAL:
        for (int i = UX_NULL; i <= UX_URANDOM; ++i) {
            if (!strcmp(s->file->path, device_paths[i])) {
                q.arg = i;
            }
        }
        if (!q.arg) {
            return -EOPNOTSUPP;
        }
        break;
    case LOCAL_SOCKET:
        q.arg = UX_SOCKET;
        q.id = s->token;
        break;
    default:
        return -EOPNOTSUPP;
    }
    struct pacha_message caps = {0};
    ipc_attach(&caps, s->state_fd,
               PACHA_R_READ | PACHA_R_WRITE | PACHA_R_TRANSFER | PACHA_R_INSPECT);
    if (s->handle >= 0) {
        ipc_attach(&caps, s->handle, rights);
    }
    return unix_exchange(q, &caps, NULL, NULL);
}

/* ヘッダーは整列されているとは限らない。検査した長さだけ進める。
 * 本文が届く前の失敗では、預けた全 FD を呼出側がまとめて取り消す。 */
int stage_rights(const struct msghdr *msg)
{
    const unsigned char *p = msg->msg_control;
    size_t left = msg->msg_controllen;
    if (!p && left) {
        return -EFAULT;
    }
    unsigned count = 0;
    while (left >= sizeof(struct cmsghdr)) {
        struct cmsghdr c;
        memcpy(&c, p, sizeof c);
        if (c.cmsg_len < CMSG_LEN(0) || c.cmsg_len > left) {
            return -EINVAL;
        }
        if (c.cmsg_level != SOL_SOCKET) {
            return -EINVAL;
        }
        size_t bytes = c.cmsg_len - CMSG_LEN(0);
        if (c.cmsg_type == SCM_CREDENTIALS) {
            struct ucred cred;
            if (bytes != sizeof cred) {
                return -EINVAL;
            }
            memcpy(&cred, p + CMSG_LEN(0), sizeof cred);
            if (cred.pid != process_id() || cred.uid != current_credentials()->user.real ||
                cred.gid != current_credentials()->group.real) {
                return -EPERM;
            }
        } else if (c.cmsg_type == SCM_RIGHTS) {
            if (bytes % sizeof(int) || bytes / sizeof(int) > UNIX_RIGHTS - count) {
                return -EINVAL;
            }
            for (size_t i = 0; i < bytes; i += sizeof(int)) {
                int fd;
                memcpy(&fd, p + CMSG_LEN(0) + i, sizeof fd);
                int rc = send_descriptor(fd);
                if (rc < 0) {
                    return rc;
                }
                ++count;
            }
        } else {
            return -EINVAL;
        }
        size_t step = CMSG_SPACE(bytes);
        if (step >= left) {
            break;
        }
        p += step;
        left -= step;
    }
    return count;
}

static int receive_stream(struct ipc_inbox *box, const struct unix_result *out, int flags)
{
    static const enum kind kind[] = {
        [UX_READ] = PIPE_IN,  [UX_WRITE] = PIPE_OUT,      [UX_MEMORY] = MEMFILE,
        [UX_EVENT] = COUNTER, [UX_SOCKET] = LOCAL_SOCKET, [UX_TIMER] = TIMER,
        [UX_SIGNAL] = SIGNALS};
    int type = out->result;
    unsigned count = unix_cap_count(type);
    if ((unsigned)type > UX_URANDOM || box->delivery.message.count != count) {
        return -EPROTO;
    }
    struct virtual_file *v = NULL;
    if (type >= UX_NULL) {
        v = calloc(1, sizeof *v);
        if (!v) {
            return -ENOMEM;
        }
        v->alias = -1;
        strcpy(v->path, device_paths[type]);
        int rc = lookup_node(v, 1);
        if (rc) {
            virtual_close(v);
            return rc;
        }
    }
    int handle = count == 2 ? ipc_detach(box, 1) : -1;
    int fd = import_stream(v ? VIRTUAL : kind[type], handle, flags, ipc_detach(box, 0));
    if (fd < 0) {
        virtual_close(v);
        return fd;
    }
    struct description *s = description_for(fd);
    s->file = v;
    if (unix_tracks_description(type)) {
        s->origin = out->ofd;
    }
    s->token = out->other;
    s->clock = out->handle;
    return fd;
}

static int receive_descriptor(int flags, int peek)
{
    if (reserve_handles(4)) {
        return -EMFILE;
    }
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct unix_result out;
    int rc = unix_exchange((struct unix_request){.cmd = U_POP}, NULL, &out, &box);
    if (rc == UX_FILE) {
        rc = __pacha_files_import(&box, out.handle, peek);
        if (rc >= 0) {
            rc = install_file(rc, flags);
        }
    } else if (rc > 0) {
        rc = receive_stream(&box, &out, flags);
        if (rc < 0 && unix_tracks_description(out.result)) {
            unregister_origin(out.ofd);
        }
        if (rc < 0 && out.result == UX_SOCKET) {
            unix_close(out.other);
        }
    }
    if (rc >= 0 && out.result > 0) {
        inherit_identity(rc, out.ofd);
    }
    ipc_release(&box);
    return rc;
}

static size_t control(void *dest, size_t room, int type, const void *data, size_t bytes)
{
    struct cmsghdr c = {
        .cmsg_level = SOL_SOCKET, .cmsg_type = type, .cmsg_len = CMSG_LEN(bytes)};
    size_t span = CMSG_SPACE(bytes);
    if (span > room) {
        span = room;
    }
    memset(dest, 0, span);
    memcpy(dest, &c, sizeof c);
    memcpy((char *)dest + CMSG_LEN(0), data, bytes);
    return span;
}

void receive_rights(struct msghdr *msg, const struct unix_result *out, int flags)
{
    unsigned char *p = msg->msg_control;
    size_t room = p ? msg->msg_controllen : 0;
    msg->msg_controllen = 0;
    if (out->passcred) {
        struct ucred cred = {out->pid, out->uid, out->gid};
        if (room >= CMSG_LEN(sizeof cred)) {
            size_t n = control(p, room, SCM_CREDENTIALS, &cred, sizeof cred);
            msg->msg_controllen += n;
            p += n;
            room -= n;
        } else {
            msg->msg_flags |= MSG_CTRUNC;
        }
    }
    if (!out->count) {
        return;
    }
    int received[UNIX_RIGHTS];
    unsigned count = 0;
    int mode = flags & MSG_CMSG_CLOEXEC ? O_CLOEXEC : 0;
    while (count < out->count && count < UNIX_RIGHTS &&
           room >= CMSG_LEN((count + 1) * sizeof(int))) {
        int fd = receive_descriptor(mode, flags & MSG_PEEK);
        if (fd < 0) {
            break;
        }
        received[count++] = fd;
    }
    if (count) {
        msg->msg_controllen += control(p, room, SCM_RIGHTS, received, count * sizeof(int));
    }
    if (count < out->count) {
        msg->msg_flags |= MSG_CTRUNC;
        unix_simple(U_DISCARD, 0, 0);
    }
}
