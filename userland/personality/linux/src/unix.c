#define _GNU_SOURCE
#include "unix.h"
#include "virtual.h"
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/un.h>
#include <unistd.h>

/* LPR の実行ロック中だけ窓を使う。待機から戻ったら名前と本文を詰め直す。 */
static struct unix_window *window;

void unix_after_fork(void)
{
    unix_unmap(window);
    window = NULL;
}

int unix_exchange(struct unix_request q, struct pacha_message *caps, struct unix_result *result,
                  struct ipc_inbox *received)
{
    q.op = LPRS_UNIX;
    struct pacha_message msg = {0};
    if (caps) msg = *caps;
    memcpy(msg.data, &q, sizeof q);
    msg.size = sizeof q;
    struct ipc_inbox local = IPC_INBOX_INIT;
    struct ipc_inbox *box = received ? received : &local;
    struct pacha_receive limit = {sizeof(struct unix_result), received ? 2 : 0, PACHA_FOREVER};
    struct unix_result out = {.result = -EIO};
    if (!ipc_call(job_port(), &msg, limit, box) && box->delivery.message.size == sizeof out)
        memcpy(&out, box->delivery.message.data, sizeof out);
    if (!received) ipc_release(box);
    if (result) *result = out;
    return out.result;
}

static int prepare(void)
{
    if (window) return 0;
    if (reserve_handles(3)) return -EMFILE;
    struct ipc_inbox box = IPC_INBOX_INIT;
    int rc = unix_exchange((struct unix_request){.cmd = U_WINDOW}, NULL, NULL, &box);
    if (!rc && box.delivery.message.count == 1)
        window = unix_map(box.delivery.message.fd[0], UNIX_WINDOW);
    ipc_release(&box);
    return rc ? rc : window ? 0 : -ENOMEM;
}

int unix_simple(int cmd, int id, int arg)
{
    return unix_exchange((struct unix_request){.cmd = cmd, .id = id, .arg = arg}, NULL, NULL, NULL);
}

void unix_close(int id) { unix_simple(U_CLOSE, id, 0); }

int unix_events(struct description *s, unsigned wanted)
{
    if (prepare()) return POLLERR;
    int ready = unix_simple(U_EVENTS, s->token, 0);
    return ready < 0 ? POLLERR : ready & (wanted | POLLERR | POLLHUP);
}

static int install(int id, int flags)
{
    int fd = install_stream(LOCAL_SOCKET, -1, O_RDWR | flags);
    if (fd < 0) unix_close(id);
    else description_for(fd)->token = id;
    return fd;
}

long unix_create(registers *r)
{
    if (r->rdi != AF_UNIX) return -EAFNOSUPPORT;
    if (r->rdx) return -EPROTONOSUPPORT;
    int flags = r->rsi & (SOCK_CLOEXEC | SOCK_NONBLOCK);
    int type = r->rsi & ~flags;
    int pair = r->rax == SYS_socketpair;
    int *fds = (void *)r->r10;
    if (pair && !fds) return -EFAULT;
    int rc = prepare();
    if (rc) return rc;
    if (reserve_handles(4)) return -EMFILE;
    struct unix_request q = {.cmd = pair ? U_PAIR : U_NEW, .arg = type};
    struct unix_result out;
    int id = unix_exchange(q, NULL, &out, NULL);
    if (id < 0) return id;
    int first = install(id, flags);
    if (!pair) return first;
    if (first < 0) { unix_close(out.other); return first; }
    int second = install(out.other, flags);
    if (second < 0) { close_stream(first); return second; }
    fds[0] = first;
    fds[1] = second;
    return 0;
}

/* 抽象名は先頭と途中の NUL も含めたバイト列。パス名だけを cwd 基準で扱う。 */
static int pathname(const char *path, size_t length)
{
    const char *base = path[0] == '/' ? "" : working_directory();
    size_t prefix = strlen(base);
    size_t slash = prefix > 1;
    if (length + prefix + slash >= sizeof window->address) return -ENAMETOOLONG;
    memcpy(window->address, base, prefix);
    if (slash) window->address[prefix++] = '/';
    memcpy(window->address + prefix, path, length);
    window->address[prefix + length] = 0;
    return prefix + length + 1;
}

static int input_address(const struct sockaddr_un *a, socklen_t size, int cmd)
{
    if (!a) return -EFAULT;
    if (size < sizeof a->sun_family || size > sizeof *a) return -EINVAL;
    if (a->sun_family == AF_UNSPEC && cmd == U_CONNECT) return 0;
    if (a->sun_family != AF_UNIX) return -EAFNOSUPPORT;
    size_t n = size - sizeof a->sun_family;
    if (!n) return -EINVAL;
    if (a->sun_path[0]) return pathname(a->sun_path, strnlen(a->sun_path, n));
    memcpy(window->address, a->sun_path, n);
    return n;
}

static void output_address(void *address, socklen_t *length, unsigned bytes)
{
    if (!address || !length || bytes > sizeof window->address) return;
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    memcpy(a.sun_path, window->address, bytes);
    socklen_t size = sizeof a.sun_family + bytes;
    memcpy(address, &a, *length < size ? *length : size);
    *length = size;
}

long unix_path(registers *r)
{
    int n = r->rax;
    int at = n == SYS_openat || n == SYS_unlinkat || n == SYS_newfstatat;
    const char *path = (void *)(at ? r->rsi : r->rdi);
    if (!path || !*path || (*path != '/' && at && (int)r->rdi != AT_FDCWD)) return -ENOENT;
    const char *name = path;
    while (*name == '/') ++name;
    if (strnlen(name, 108) < sizeof ((struct lprs_path *)0)->path ||
        strnlen(path, 108) == 108) return -ENOENT;
    int rc = prepare();
    if (rc) return rc;
    int len = pathname(path, strlen(path));
    if (len < 0) return -ENOENT;
    int unlink = n == SYS_unlink || n == SYS_unlinkat;
    struct unix_request q = {.cmd = unlink ? U_UNLINK : U_STAT, .addrlen = len};
    struct unix_result out;
    rc = unix_exchange(q, NULL, &out, NULL);
    if (rc < 0 || unlink) return rc;
    if (n == SYS_open || n == SYS_openat) return -ENXIO;
    struct stat *st = (void *)(at ? r->rdx : r->rsi);
    if (!st) return -EFAULT;
    *st = (struct stat){.st_mode = S_IFSOCK | rc, .st_nlink = 1, .st_uid = out.uid, .st_gid = out.gid};
    return 0;
}

static int retry(struct description *s, int flags, uint64_t deadline)
{
    if ((s->state->flags & O_NONBLOCK) || (flags & MSG_DONTWAIT)) return -EAGAIN;
    if (job_interrupted()) return -EINTR;
    return job_wait(UNIX_CHANGED | SIGNAL_CHANGED, deadline);
}

static int address_call(struct description *s, registers *r)
{
    int n = r->rax;
    int cmd = n == SYS_bind ? U_BIND : n == SYS_connect ? U_CONNECT :
              n == SYS_getsockname ? U_NAME : n == SYS_getpeername ? U_PEER : U_ACCEPT;
    void *addr = (void *)r->rsi;
    socklen_t *len = (void *)r->rdx;
    int flags = n == SYS_accept4 ? r->r10 : 0;
    if (flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) return -EINVAL;
    if (cmd == U_ACCEPT && reserve_handles(2)) return -EMFILE;
    for (;;) {
        if (cmd == U_ACCEPT || cmd == U_CONNECT) job_clear();
        struct unix_request q = {.cmd = cmd, .id = s->token};
        if (cmd == U_BIND || cmd == U_CONNECT) {
            int size = input_address(addr, r->rdx, cmd);
            if (size < 0) return size;
            q.addrlen = size;
            if (cmd == U_BIND && window->address[0]) {
                char path[108];
                memcpy(path, window->address, size);
                struct stat st;
                registers check = {.rax = SYS_lstat, .rdi = (uintptr_t)path,
                                   .rsi = (uintptr_t)&st};
                int rc = file_call_linux(&check);
                if (!rc) return -EADDRINUSE;
                if (rc != -ENOENT) return rc;
                memcpy(window->address, path, size);
                char *slash = strrchr(path, '/');
                if (!slash) return -EINVAL;
                if (slash == path) path[1] = 0;
                else *slash = 0;
                registers access = {.rax = SYS_access, .rdi = (uintptr_t)path, .rsi = W_OK | X_OK};
                rc = file_call_linux(&access);
                if (rc) return rc;
            }
        } else if ((!addr && cmd != U_ACCEPT) || (addr && !len)) return -EFAULT;
        struct unix_result out;
        int rc = unix_exchange(q, NULL, &out, NULL);
        if (rc == -EAGAIN) {
            rc = retry(s, 0, PACHA_FOREVER);
            if (!rc) continue;
        }
        if (rc < 0 || cmd == U_BIND || cmd == U_CONNECT) return rc;
        output_address(addr, len, out.addrlen);
        return cmd == U_ACCEPT ? install(rc, flags) : rc;
    }
}

static int options(struct description *s, registers *r)
{
    if (r->rsi != SOL_SOCKET) return -ENOPROTOOPT;
    void *value = (void *)r->r10;
    if (!value) return -EFAULT;
    if (r->rax == SYS_setsockopt) {
        if (r->rdx != SO_PASSCRED) return -ENOPROTOOPT;
        if (r->r8 < sizeof(int)) return -EINVAL;
        int on;
        memcpy(&on, value, sizeof on);
        return unix_simple(U_PASSCRED, s->token, on);
    }
    socklen_t *len = (void *)r->r8;
    if (!len) return -EFAULT;
    struct unix_result out;
    if (r->rdx == SO_PEERSEC) {
        struct unix_request q = {.cmd = U_PEERSEC, .id = s->token};
        int error = unix_exchange(q, NULL, &out, NULL);
        if (error) {
            return error;
        }
        socklen_t room = *len;
        *len = out.length;
        if (room < out.length) {
            return -ERANGE;
        }
        memcpy(value, window->data, out.length);
        return 0;
    }
    int rc = unix_exchange((struct unix_request){.cmd = U_INFO, .id = s->token}, NULL, &out, NULL);
    if (rc < 0) return rc;
    int number;
    struct ucred cred = {out.pid, out.uid, out.gid};
    void *src = &number;
    size_t size = sizeof number;
    switch (r->rdx) {
    case SO_PEERCRED: src = &cred; size = sizeof cred; break;
    case SO_TYPE: number = out.type; break;
    case SO_DOMAIN: number = AF_UNIX; break;
    case SO_PROTOCOL: case SO_ERROR: number = 0; break;
    case SO_ACCEPTCONN: number = out.listening; break;
    case SO_PASSCRED: number = out.passcred; break;
    case SO_SNDBUF: case SO_RCVBUF: number = UNIX_BYTES; break;
    default: return -ENOPROTOOPT;
    }
    if (*len > size) *len = size;
    memcpy(value, src, *len);
    return 0;
}

static void copy_vectors(const struct msghdr *msg, size_t bytes, int sending)
{
    unsigned char *p = window->data;
    for (int i = 0; i < msg->msg_iovlen && bytes; ++i) {
        struct iovec v = msg->msg_iov[i];
        size_t n = v.iov_len < bytes ? v.iov_len : bytes;
        if (!n) continue;
        if (sending) memcpy(p, v.iov_base, n);
        else memcpy(v.iov_base, p, n);
        p += n;
        bytes -= n;
    }
}

static long message(struct description *s, struct msghdr *msg, int flags, int sending, uint64_t deadline)
{
    if (!msg || (msg->msg_iovlen && !msg->msg_iov) || (msg->msg_controllen && !msg->msg_control))
        return -EFAULT;
    if (msg->msg_controllen > 65536) return -ENOBUFS;
    if ((unsigned)msg->msg_iovlen > 1024) return -EMSGSIZE;
    if (flags & ~(MSG_DONTWAIT | MSG_NOSIGNAL | MSG_PEEK | MSG_TRUNC | MSG_CMSG_CLOEXEC |
                  MSG_WAITALL | MSG_MORE | MSG_EOR)) return -EOPNOTSUPP;
    size_t bytes = 0;
    for (int i = 0; i < msg->msg_iovlen; ++i) {
        struct iovec v = msg->msg_iov[i];
        if (v.iov_len && !v.iov_base) return -EFAULT;
        if (v.iov_len > INT64_MAX - bytes) return -EINVAL;
        bytes += v.iov_len;
    }
    if (bytes > UNIX_BYTES) {
        struct unix_result info;
        int rc = unix_exchange((struct unix_request){.cmd = U_INFO, .id = s->token}, NULL, &info, NULL);
        if (rc < 0) return rc;
        if (sending && info.type != SOCK_STREAM) return -EMSGSIZE;
        bytes = UNIX_BYTES;
    }
    for (;;) {
        job_clear();
        struct unix_request q = {.cmd = sending ? U_SEND : U_RECV, .id = s->token,
                                 .arg = flags, .length = bytes};
        if (s->state->flags & O_NONBLOCK) q.arg |= MSG_DONTWAIT;
        int staged = 0;
        if (sending) {
            if (msg->msg_name) {
                int n = input_address(msg->msg_name, msg->msg_namelen, U_SEND);
                if (n < 0) return n;
                q.addrlen = n;
            }
            copy_vectors(msg, bytes, 1);
            staged = stage_rights(msg);
            if (staged < 0) { unix_simple(U_DISCARD, 0, 0); return staged; }
        }
        struct unix_result out;
        int rc = unix_exchange(q, NULL, &out, NULL);
        if (staged && rc <= 0) unix_simple(U_DISCARD, 0, 0);
        if (rc == -EAGAIN) {
            rc = retry(s, flags, deadline);
            if (rc) return rc;
            continue;
        }
        if (rc == -EPIPE && !(flags & MSG_NOSIGNAL)) job_call(LPRS_KILL, process_id(), SIGPIPE);
        if (rc < 0) return rc;
        if (!sending) {
            if ((size_t)rc > bytes) return -EPROTO;
            copy_vectors(msg, rc, 0);
            if (msg->msg_name) output_address(msg->msg_name, &msg->msg_namelen, out.addrlen);
            else msg->msg_namelen = 0;
            msg->msg_flags = flags & MSG_CMSG_CLOEXEC;
            receive_rights(msg, &out, flags);
            if (out.length > (unsigned)rc) {
                msg->msg_flags |= MSG_TRUNC;
                if (flags & MSG_TRUNC) rc = out.length;
            }
        }
        stream_changed(s);
        return rc;
    }
}

/* 通知で再開するたびに待ち時間を延長しないよう、バッチ全体に一つの
 * 絶対期限を使う。途中の失敗では確定済みの件数を返す。 */
static long batch(struct description *s, registers *r)
{
    int sending = r->rax == SYS_sendmmsg;
    struct mmsghdr *list = (void *)r->rsi;
    unsigned limit = r->rdx, flags = r->r10;
    if (limit > 1024) limit = 1024;
    if (limit && !list) return -EFAULT;
    struct timespec *timeout = sending ? NULL : (void *)r->r8;
    uint64_t deadline = PACHA_FOREVER;
    if (timeout) {
        uint64_t ns, now = monotonic_ns();
        if (to_ns(*timeout, &ns) || ns > UINT64_MAX - now) return -EINVAL;
        deadline = now + ns;
    }
    unsigned done = 0;
    for (; done < limit; ++done) {
        int mode = flags & ~MSG_WAITFORONE;
        if (done && (flags & MSG_WAITFORONE)) mode |= MSG_DONTWAIT;
        long n = message(s, &list[done].msg_hdr, mode, sending, deadline);
        if (n < 0) {
            if (!done && n != -ETIMEDOUT) return n;
            break;
        }
        list[done].msg_len = n;
    }
    if (timeout) {
        uint64_t now = monotonic_ns();
        uint64_t left = now < deadline ? deadline - now : 0;
        *timeout = (struct timespec){left / 1000000000, left % 1000000000};
    }
    return done;
}

static long transfer(struct description *s, registers *r)
{
    int n = r->rax;
    if (n == SYS_sendmsg || n == SYS_recvmsg)
        return message(s, (void *)r->rsi, r->rdx, n == SYS_sendmsg, PACHA_FOREVER);
    struct iovec single = {(void *)r->rsi, r->rdx};
    struct msghdr msg = {.msg_iov = &single, .msg_iovlen = 1};
    int flags = 0;
    socklen_t *length = NULL;
    if (n == SYS_writev || n == SYS_readv) {
        if (r->rdx > 1024) return -EINVAL;
        msg.msg_iov = (void *)r->rsi;
        msg.msg_iovlen = r->rdx;
    } else if (n == SYS_sendto || n == SYS_recvfrom) {
        flags = r->r10;
        msg.msg_name = (void *)r->r8;
        if (n == SYS_sendto) msg.msg_namelen = r->r9;
        else if (msg.msg_name) {
            length = (void *)r->r9;
            if (!length) return -EFAULT;
            msg.msg_namelen = *length;
        }
    }
    long rc = message(s, &msg, flags, n == SYS_sendto || n == SYS_write || n == SYS_writev, PACHA_FOREVER);
    if (rc >= 0 && length) *length = msg.msg_namelen;
    return rc;
}

long unix_call(struct description *s, registers *r)
{
    int rc = prepare();
    if (rc) return rc;
    switch (r->rax) {
    case SYS_fcntl: case SYS_lseek: return stream_call(s, r);
    case SYS_fstat:
        if (!r->rsi) return -EFAULT;
        *(struct stat *)r->rsi = (struct stat){.st_mode = S_IFSOCK | 0777, .st_ino = s->token, .st_nlink = 1};
        return 0;
    case SYS_ioctl: {
        int *p = (void *)r->rdx;
        if (!p) return -EFAULT;
        if (r->rsi == FIONBIO) {
            s->state->flags = O_RDWR | (*p ? O_NONBLOCK : 0);
            return 0;
        }
        if (r->rsi != FIONREAD) return -ENOTTY;
        struct unix_result out;
        rc = unix_exchange((struct unix_request){.cmd = U_INFO, .id = s->token}, NULL, &out, NULL);
        if (!rc) *p = out.length;
        return rc;
    }
    case SYS_sendmmsg: case SYS_recvmmsg: return batch(s, r);
    case SYS_listen: return unix_simple(U_LISTEN, s->token, r->rsi);
    case SYS_shutdown: return unix_simple(U_SHUT, s->token, r->rsi);
    case SYS_getsockopt: case SYS_setsockopt: return options(s, r);
    case SYS_getpeername: case SYS_getsockname: case SYS_bind: case SYS_connect:
    case SYS_accept: case SYS_accept4: return address_call(s, r);
    case SYS_read: case SYS_write: case SYS_readv: case SYS_writev:
    case SYS_sendmsg: case SYS_recvmsg: case SYS_sendto: case SYS_recvfrom: return transfer(s, r);
    default: return -EOPNOTSUPP;
    }
}
