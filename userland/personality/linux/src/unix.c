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
    struct pacha_receive limit = {sizeof(struct unix_result), received ? UNIX_RIGHT_CAPS : 0, PACHA_FOREVER};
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
    return unix_mask(unix_simple(U_EVENTS, s->token, 0), wanted);
}

void unix_poll(const int32_t *ids, unsigned count, int16_t *ready)
{
    struct unix_request q = {.cmd = U_POLL};
    struct unix_result out;
    int error = prepare();
    if (!error && count > 1 && count <= UNIX_POLL_MAX) {
        memcpy(q.poll_ids, ids, count * sizeof *ids);
        if (unix_exchange(q, NULL, &out, NULL) == (int)count) {
            memcpy(ready, out.revents, count * sizeof *ready);
            return;
        }
    }
    /* 単独の照会や一括照会に対応していない Supervisor。 */
    for (unsigned i = 0; i < count; ++i)
        ready[i] = error ? POLLERR : unix_simple(U_EVENTS, ids[i], 0);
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
    bool netlink = r->rax == SYS_socket && r->rdi == AF_NETLINK;
    if (netlink && r->rdx != LPRS_KOBJECT_UEVENT &&
        r->rdx != LPRS_ROUTE) return -EPROTONOSUPPORT;
    if (!netlink && r->rdi != AF_UNIX) return -EAFNOSUPPORT;
    if (!netlink && r->rdx) return -EPROTONOSUPPORT;
    int flags = r->rsi & (SOCK_CLOEXEC | SOCK_NONBLOCK);
    int type = r->rsi & ~flags;
    int pair = r->rax == SYS_socketpair;
    int *fds = (void *)r->r10;
    if (pair && !fds) return -EFAULT;
    int rc = prepare();
    if (rc) return rc;
    if (reserve_handles(4)) return -EMFILE;
    struct unix_request q = {.cmd = netlink ? U_NETLINK : pair ? U_PAIR : U_NEW,
                             .arg = type, .id = netlink ? (int)r->rdx : 0};
    struct unix_result out;
    int id = unix_exchange(q, NULL, &out, NULL);
    if (id < 0) return id;
    int first = install(id, flags);
    if (first >= 0 && netlink) {
        description_for(first)->state->netlink = true;
        description_for(first)->state->netlink_protocol = r->rdx;
    }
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

/* /dev/log は FileD のリンクで、接続先のソケットは Supervisor が管理する。
 * リンクの作り直しを反映するため、接続時に実際の宛先を読む。 */
static int log_destination(int size)
{
    char path[sizeof window->address + sizeof "/dev/"] = "/dev/";
    char *target = path + sizeof "/dev/" - 1;
    long n = __pachaos_native_syscall(SYS_readlink, (long)"/dev/log", (long)target,
                                      sizeof window->address, 0, 0, 0);
    if (n == -EINVAL || n == -ENOENT) return size;
    if (n < 0) return n;
    if ((size_t)n >= sizeof window->address) return -ENAMETOOLONG;
    target[n] = 0;
    char full[4096];
    int rc = resolve_path(AT_FDCWD, *target == '/' ? target : path, full);
    if (rc < 0) return rc;
    return pathname(full, strlen(full));
}

static int input_address(const struct description *s, const struct sockaddr_un *a,
                         socklen_t size, int cmd)
{
    if (s->state->netlink) {
        if (size < sizeof(struct lprs_nl_address)) return -EINVAL;
        if (!guest_accessible(a, sizeof(struct lprs_nl_address), PACHA_VM_READ)) return -EFAULT;
        memcpy(window->address, a, sizeof(struct lprs_nl_address));
        return sizeof(struct lprs_nl_address);
    }
    if (!a) return -EFAULT;
    if (size < sizeof a->sun_family || size > sizeof *a) return -EINVAL;
    if (a->sun_family == AF_UNSPEC && cmd == U_CONNECT) return 0;
    if (a->sun_family != AF_UNIX) return -EAFNOSUPPORT;
    size_t n = size - sizeof a->sun_family;
    if (!n) return -EINVAL;
    if (a->sun_path[0]) {
        int len = pathname(a->sun_path, strnlen(a->sun_path, n));
        if (cmd != U_BIND && len == sizeof "/dev/log" &&
            !memcmp(window->address, "/dev/log", sizeof "/dev/log"))
            return log_destination(len);
        return len;
    }
    memcpy(window->address, a->sun_path, n);
    return n;
}

static void output_address(const struct description *s, void *address,
                           socklen_t *length, unsigned bytes)
{
    if (!address || !length || bytes > sizeof window->address) return;
    if (s->state->netlink) {
        memcpy(address, window->address, *length < bytes ? *length : bytes);
        *length = bytes;
        return;
    }
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    memcpy(a.sun_path, window->address, bytes);
    socklen_t size = sizeof a.sun_family + bytes;
    memcpy(address, &a, *length < size ? *length : size);
    *length = size;
}

/* ソケットのパスとモードは Supervisor の名前表にある。FileD に同名の
 * ファイルが存在しても、バインド済みならそちらを変更しない。 */
int unix_chmod(const char *path, unsigned mode)
{
    size_t length = strnlen(path, 108);
    if (!length || length == 108) {
        return -ENOENT;
    }
    int rc = prepare();
    if (rc) {
        return rc;
    }
    int size = pathname(path, length);
    if (size < 0) {
        return -ENOENT;
    }
    struct unix_request request = {.cmd = U_CHMOD, .addrlen = size, .arg = mode};
    struct unix_result reply;
    return unix_exchange(request, NULL, &reply, NULL);
}

long unix_path(registers *r)
{
    if (!lpr_named_active()) return -ENOENT;
    int n = r->rax;
    int at = n == SYS_openat || n == SYS_unlinkat || n == SYS_newfstatat;
    const char *path = (void *)(at ? r->rsi : r->rdi);
    if (!path || !*path || (*path != '/' && at && (int)r->rdi != AT_FDCWD)) return -ENOENT;
    const char *name = path;
    while (*name == '/') ++name;
    size_t length = strnlen(path, 108);
    if (length == 108 || length - (size_t)(name - path) < sizeof ((struct lprs_path *)0)->path)
        return -ENOENT;
    if (*path == '/' && (!lpr_possible_length(length + 1) || !lpr_possible_path(path, length)))
        return -ENOENT;
    int rc = prepare();
    if (rc) return rc;
    int len = pathname(path, length);
    if (len < 0) return -ENOENT;
    if (*path != '/' && (!lpr_possible_length(len) || !lpr_possible_path(window->address, len - 1)))
        return -ENOENT;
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
            int size = input_address(s, addr, r->rdx, cmd);
            if (size < 0) return size;
            q.addrlen = size;
            if (cmd == U_BIND && !s->state->netlink && window->address[0]) {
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
        output_address(s, addr, len, out.addrlen);
        return cmd == U_ACCEPT ? install(rc, flags) : rc;
    }
}

enum { NL_PKTINFO = 3, NL_LIST_MEMBERSHIPS = 9 };

static int options(struct description *s, registers *r)
{
    if (s->state->netlink && r->rsi == SOL_NETLINK && r->rax == SYS_setsockopt) {
        if (r->rdx != 1 && r->rdx != 2 && r->rdx != NL_PKTINFO) return -ENOPROTOOPT;
        if (r->r8 < sizeof(int)) return -EINVAL;
        int group;
        if (!guest_accessible((void *)r->r10, sizeof group, PACHA_VM_READ)) return -EFAULT;
        memcpy(&group, (void *)r->r10, sizeof group);
        if (r->rdx == NL_PKTINFO) {
            s->state->netlink_pktinfo = !!group;
            return 0;
        }
        return unix_simple(r->rdx == 1 ? U_JOIN_GROUP : U_LEAVE_GROUP, s->token, group);
    }
    if (s->state->netlink && r->rsi == SOL_NETLINK && r->rdx == NL_LIST_MEMBERSHIPS) {
        socklen_t *size = (void *)r->r8;
        if (!guest_accessible(size, sizeof *size, PACHA_VM_READ | PACHA_VM_WRITE)) return -EFAULT;
        struct unix_result info;
        int rc = unix_exchange((struct unix_request){.cmd = U_INFO, .id = s->token}, NULL, &info, NULL);
        if (rc < 0) return rc;
        if (*size >= sizeof(uint32_t)) {
            if (!guest_accessible((void *)r->r10, sizeof(uint32_t), PACHA_VM_WRITE)) return -EFAULT;
            memcpy((void *)r->r10, &info.groups, sizeof(uint32_t));
        }
        *size = sizeof(uint32_t);
        return 0;
    }
    bool pktinfo = s->state->netlink && r->rsi == SOL_NETLINK && r->rdx == NL_PKTINFO;
    if (!pktinfo && r->rsi != SOL_SOCKET) return -ENOPROTOOPT;
    void *value = (void *)r->r10;
    if (!value) return -EFAULT;
    if (s->state->netlink && r->rax == SYS_setsockopt && r->rdx == SO_ATTACH_FILTER) {
        struct { uint16_t len; const struct lprs_filter_insn *code; } program;
        if (r->r8 != sizeof program) return -EINVAL;
        if (!guest_accessible(value, sizeof program, PACHA_VM_READ)) return -EFAULT;
        memcpy(&program, value, sizeof program);
        if (!program.len || program.len > LPRS_FILTER_MAX) return -EINVAL;
        size_t length = program.len * sizeof *program.code;
        if (!guest_accessible(program.code, length, PACHA_VM_READ)) return -EFAULT;
        memcpy(window->data, program.code, length);
        struct unix_request q = {.cmd = U_ATTACH_FILTER, .id = s->token, .length = length};
        return unix_exchange(q, NULL, NULL, NULL);
    }
    if (s->state->netlink && r->rax == SYS_setsockopt && r->rdx == SO_DETACH_FILTER)
        return unix_simple(U_DETACH_FILTER, s->token, 0);
    if (r->rax == SYS_setsockopt) {
        int cmd;
        switch (r->rdx) {
        case SO_PASSCRED: cmd = U_PASSCRED; break;
        case SO_PASSRIGHTS: cmd = U_PASSRIGHTS; break;
        case SO_PASSPIDFD: cmd = U_PASSPIDFD; break;
        case SO_REUSEADDR: cmd = U_REUSEADDR; break;
        case SO_TIMESTAMP: cmd = U_TIMESTAMP; break;
        case SO_RCVBUFFORCE: cmd = U_RCVBUFFORCE; break;
        case SO_SNDBUF: cmd = U_SNDBUF; break;
        case SO_RCVBUF: cmd = U_RCVBUF; break;
        default: return -ENOPROTOOPT;
        }
        if (r->r8 < sizeof(int)) return -EINVAL;
        if (!guest_accessible(value, sizeof(int), PACHA_VM_READ)) return -EFAULT;
        int number;
        memcpy(&number, value, sizeof number);
        return unix_simple(cmd, s->token, number);
    }
    socklen_t *len = (void *)r->r8;
    if (!guest_accessible(len, sizeof *len, PACHA_VM_READ | PACHA_VM_WRITE)) return -EFAULT;
    socklen_t capacity = *len;
    if (!guest_accessible(value, capacity, PACHA_VM_WRITE)) return -EFAULT;
    struct unix_result out;
    if (r->rdx == SO_PEERSEC) {
        struct unix_request q = {.cmd = U_PEERSEC, .id = s->token};
        int error = unix_exchange(q, NULL, &out, NULL);
        if (error) {
            return error;
        }
        *len = out.length;
        if (capacity < out.length) {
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
    if (pktinfo) number = s->state->netlink_pktinfo;
    else switch (r->rdx) {
    case SO_PEERCRED: src = &cred; size = sizeof cred; break;
    case SO_TYPE: number = out.type; break;
    case SO_DOMAIN: number = s->state->netlink ? AF_NETLINK : AF_UNIX; break;
    case SO_PROTOCOL: number = s->state->netlink ? s->state->netlink_protocol : 0; break;
    case SO_ERROR: number = 0; break;
    case SO_ACCEPTCONN: number = out.listening; break;
    case SO_PASSCRED: number = out.passcred; break;
    case SO_PASSRIGHTS: number = out.passrights; break;
    case SO_PASSPIDFD: number = out.passpidfd; break;
    case SO_REUSEADDR: number = out.reuseaddr; break;
    case SO_TIMESTAMP: number = out.timestamp; break;
    case SO_RCVBUF: number = out.rcvbuf; break;
    case SO_SNDBUF: number = out.sndbuf; break;
    default: return -ENOPROTOOPT;
    }
    if (capacity > size) capacity = size;
    *len = capacity;
    memcpy(value, src, capacity);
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

long unix_message(struct description *s, struct msghdr *msg, int flags, int sending, uint64_t deadline)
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
                int n = input_address(s, msg->msg_name, msg->msg_namelen, U_SEND);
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
            if (msg->msg_name) output_address(s, msg->msg_name, &msg->msg_namelen, out.addrlen);
            else msg->msg_namelen = 0;
            msg->msg_flags = flags & MSG_CMSG_CLOEXEC;
            size_t capacity = msg->msg_controllen;
            receive_rights(msg, &out, flags);
            if (s->state->netlink && s->state->netlink_pktinfo) {
                struct lprs_nl_address addr;
                memcpy(&addr, window->address, sizeof addr);
                unsigned group = addr.groups ? __builtin_ctz(addr.groups) + 1 : 0;
                struct cmsghdr header = {.cmsg_level = SOL_NETLINK, .cmsg_type = NL_PKTINFO,
                                         .cmsg_len = CMSG_LEN(sizeof group)};
                size_t room = capacity - msg->msg_controllen;
                if (room < header.cmsg_len) {
                    msg->msg_flags |= MSG_CTRUNC;
                } else {
                    char *dst = (char *)msg->msg_control + msg->msg_controllen;
                    size_t span = CMSG_SPACE(sizeof group);
                    if (span > room) span = room;
                    memset(dst, 0, span);
                    memcpy(dst, &header, sizeof header);
                    memcpy(dst + CMSG_LEN(0), &group, sizeof group);
                    msg->msg_controllen += span;
                }
            }
            if (out.length > (unsigned)rc) {
                msg->msg_flags |= MSG_TRUNC;
                if (flags & MSG_TRUNC) rc = out.length;
            }
        }
        stream_changed(s);
        return rc;
    }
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
        if (r->rsi != FIONREAD) {
            return network_interface(r->rsi, p);
        }
        struct unix_result out;
        rc = unix_exchange((struct unix_request){.cmd = U_INFO, .id = s->token}, NULL, &out, NULL);
        if (!rc) *p = out.length;
        return rc;
    }
    case SYS_sendmmsg: case SYS_recvmmsg: return socket_batch(s, r);
    case SYS_listen: return unix_simple(U_LISTEN, s->token, r->rsi);
    case SYS_shutdown: return unix_simple(U_SHUT, s->token, r->rsi);
    case SYS_getsockopt: case SYS_setsockopt: return options(s, r);
    case SYS_getpeername: case SYS_getsockname: case SYS_bind: case SYS_connect:
    case SYS_accept: case SYS_accept4: return address_call(s, r);
    case SYS_read: case SYS_write: case SYS_readv: case SYS_writev:
    case SYS_sendmsg: case SYS_recvmsg: case SYS_sendto: case SYS_recvfrom: return socket_transfer(s, r);
    default: return -EOPNOTSUPP;
    }
}
