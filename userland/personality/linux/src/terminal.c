#define _GNU_SOURCE
#include "virtual.h"
#include "../../../termd/include/termd/client_native.h"
#include <fcntl.h>
#include <stdio.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <termios.h>

static const struct terminal_ref initial_slave;

static const struct terminal_ref *reference(const struct description *s)
{
    return s ? &s->state->terminal : &initial_slave;
}

/* キーのない要求はパス検索か、初期プロセスの標準端末の操作に限る。 */
static int control(const struct terminal_ref *tty, int op, int target, int value,
                   struct lprs_response *out, int *handle)
{
    struct lprs_tty request = {
        .op = op,
        .target = target,
        .value = value,
        .number = tty->number,
        .key = {tty->key[0], tty->key[1]},
    };
    struct pacha_message message;
    ipc_message(&message, &request, sizeof request);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct lprs_response reply = {.result = -EIO};
    struct pacha_receive limit = {sizeof reply, handle ? 1 : 0, PACHA_FOREVER};
    int error = ipc_call(job_port(), &message, limit, &box);
    const struct pacha_message *response = &box.delivery.message;
    if (!error && response->size == sizeof reply) {
        memcpy(&reply, response->data, sizeof reply);
        if (!reply.result && handle) {
            if (response->count == 1 && response->rights[0] == LPRS_TTY_HANDLE_RIGHTS) {
                *handle = ipc_detach(&box, 0);
            } else {
                reply.result = -EPROTO;
            }
        }
    }
    ipc_release(&box);
    if (out) {
        *out = reply;
    }
    return reply.result;
}

int terminal_next(int start)
{
    return control(&initial_slave, LPRS_PTY_NEXT, start, 0, NULL, NULL);
}

int terminal_metadata(int number, int op, int target, int value)
{
    struct terminal_ref path = {.number = number};
    return control(&path, op, target, value, NULL, NULL);
}

const char *terminal_name(const struct description *s)
{
    static _Thread_local char path[32];
    const struct terminal_ref *tty = reference(s);
    if (tty->master) {
        return "/dev/ptmx";
    }
    if (lprs_is_vt(tty->number))
        snprintf(path, sizeof path, "/dev/tty%d", tty->number - LPRS_VT_BASE);
    else
        snprintf(path, sizeof path, SLAVE_PREFIX "%d", tty->number);
    return path;
}

int terminal_number(const char *path)
{
    if (!strncmp(path, "/dev/tty", 8) && path[8] >= '1' && path[8] <= '9' &&
        launch_info()->terminal && launch_info()->ptmx) {
        int vt = decimal(path + 8);
        return vt > 0 && vt <= LPRS_VT_COUNT ? LPRS_VT_BASE + vt : -1;
    }
    if (strncmp(path, SLAVE_PREFIX, sizeof SLAVE_PREFIX - 1)) {
        return -1;
    }
    const char *name = path + sizeof SLAVE_PREFIX - 1;
    if (name[0] == '0' && name[1]) {
        return -1;
    }
    int number = decimal(name);
    return number < LPRS_VT_BASE ? number : -1;
}

/* 寿命用の FD は fork・exec・SCM_RIGHTS で記述と一緒に引き継ぐ。
 * 最後の参照の解放は、プロセス異常終了時も Supervisor に通知される。 */
static int open_terminal(const struct terminal_ref *source, int flags)
{
    if (reserve_handles(2)) {
        return -EMFILE;
    }
    struct lprs_response reply;
    int handle = -1;
    int error = control(source, LPRS_PTY_OPEN, flags, 0, &reply, &handle);
    if (error) {
        return error;
    }
    int fd = install_stream(TERMINAL, handle, flags);
    if (fd < 0) {
        return fd;
    }

    struct description *s = description_for(fd);
    s->state->terminal = (struct terminal_ref){
        .key = {reply.first, reply.period},
        .number = reply.status,
        .master = source->number == LPRS_PTY_MASTER,
    };
    return fd;
}

int terminal_open(int number, int flags)
{
    struct terminal_ref node = {.number = number};
    return open_terminal(&node, flags);
}

static int exchange(const struct terminal_ref *tty, struct lprs_tty_io *request,
                    struct term_reply *reply)
{
    request->operation |= LPRS_TERMINAL;
    memcpy(request->key, tty->key, sizeof request->key);
    struct pacha_message message;
    ipc_message(&message, request, sizeof *request);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof *reply, 0, PACHA_FOREVER};
    int result = -EIO;
    if (!ipc_call(job_port(), &message, limit, &box) &&
        box.delivery.message.size == sizeof *reply) {
        memcpy(reply, box.delivery.message.data, sizeof *reply);
        result = reply->result;
    }
    ipc_release(&box);
    return result;
}

static long transfer(struct description *s, unsigned op, void *data, size_t bytes)
{
    if (bytes && !data) {
        return -EFAULT;
    }

    size_t done = 0;
    while (done < bytes) {
        job_clear();
        char *cursor = (char *)data + done;
        struct lprs_tty_io request = {.operation = op};
        size_t left = bytes - done;
        request.size = left < sizeof request.data ? left : sizeof request.data;
        if (op == TERM_WRITE) {
            memcpy(request.data, cursor, request.size);
        }
        struct term_reply reply;
        int n = exchange(reference(s), &request, &reply);
        if (n == -EAGAIN && !done) {
            if (s && (s->state->flags & O_NONBLOCK)) {
                return -EAGAIN;
            }
            if (job_interrupted()) {
                return -EINTR;
            }
            if (job_wait(TTY_CHANGED | SIGNAL_CHANGED, PACHA_FOREVER)) {
                return -EIO;
            }
            continue;
        }
        if (n > request.size) {
            return -EIO;
        }
        if (n <= 0) {
            return done ? (long)done : n;
        }
        done += n;
        if (op == TERM_READ) {
            memcpy(cursor, reply.data, n);
            break;
        }
    }
    if (s && done) {
        stream_changed(s);
    }
    return done;
}

static long transfer_vector(struct description *s, unsigned op, const struct iovec *vec,
                            size_t count)
{
    if (count > 1024) {
        return -EINVAL;
    }
    if (count && !vec) {
        return -EFAULT;
    }

    long total = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!vec[i].iov_len) {
            continue;
        }
        long n = transfer(s, op, vec[i].iov_base, vec[i].iov_len);
        if (n <= 0) {
            return total ? total : n;
        }
        total += n;
        if (op == TERM_READ || (size_t)n < vec[i].iov_len) {
            break;
        }
    }
    return total;
}

/* Linux x86_64 の termios2。libc の struct termios は c_cc の長さが違う。 */
struct linux_termios2 {
    uint32_t iflag, oflag, cflag, lflag;
    unsigned char line, cc[19];
    uint32_t ispeed, ospeed;
};
_Static_assert(sizeof(struct linux_termios2) == 44, "termios2 layout");

#define LINUX_TCGETS2  _IOR('T', 0x2a, struct linux_termios2)
#define LINUX_TCSETS2  _IOW('T', 0x2b, struct linux_termios2)
#define LINUX_TCSETSW2 _IOW('T', 0x2c, struct linux_termios2)
#define LINUX_TCSETSF2 _IOW('T', 0x2d, struct linux_termios2)

static int device_ioctl(const struct terminal_ref *tty, unsigned command, void *data)
{
    struct lprs_tty_io request = {.operation = TERM_IOCTL};
    struct linux_termios2 extended;
    if (command == LINUX_TCGETS2) {
        /* termios2 は要求側の 40 バイトには収まらない。入力はなく、
         * 速度を含めた 44 バイトを termd の返信からそのまま渡せる。 */
        struct term_reply reply;
        _Static_assert(sizeof extended <= sizeof reply.data, "termios2 must fit in reply");
        if (!guest_accessible(data, sizeof extended, PACHA_VM_WRITE)) return -EFAULT;
        request.command = command;
        int rc = exchange(tty, &request, &reply);
        if (!rc) memcpy(data, reply.data, sizeof extended);
        return rc;
    }
    if (command == LINUX_TCSETS2 || command == LINUX_TCSETSW2 || command == LINUX_TCSETSF2) {
        /* 標準速度は c_cflag だけで表現できる。任意速度を切り捨てたり、
         * 監督側での前景グループ検査を迂回したりしない。 */
        if (!guest_accessible(data, sizeof extended, PACHA_VM_READ)) return -EFAULT;
        memcpy(&extended, data, sizeof extended);
        enum { other = 0x1000, input_shift = 16 };
        if ((extended.cflag & CBAUD) == other ||
            ((extended.cflag >> input_shift) & CBAUD) == other)
            return -EOPNOTSUPP;
        command = command == LINUX_TCSETS2 ? TCSETS : command == LINUX_TCSETSW2 ? TCSETSW : TCSETSF;
        data = &extended;
    }
    request.command = command;
    if (command == TIOCPKT || command == TIOCGPKT) {
        if (!tty->master) return -ENOTTY;
        unsigned access = command == TIOCPKT ? PACHA_VM_READ : PACHA_VM_WRITE;
        if (!guest_accessible(data, sizeof(int), access)) return -EFAULT;
    }
    switch (command) {
    case TCGETS:
    case TCSETS:
    case TCSETSW:
    case TCSETSF:
        request.size = offsetof(struct linux_termios2, ispeed);
        break;
    case TIOCGWINSZ:
    case TIOCSWINSZ:
        request.size = sizeof(struct winsize);
        break;
    case FIONREAD:
    case TIOCPKT:
    case TIOCGPKT:
    case TIOCGPTN:
    case TIOCGPTLCK:
    case TIOCSPTLCK:
        request.size = sizeof(int);
        break;
    default:
        return -ENOTTY;
    }
    if (!data) {
        return -EFAULT;
    }
    bool set = command == TCSETS || command == TCSETSW || command == TCSETSF ||
               command == TIOCSWINSZ || command == TIOCSPTLCK || command == TIOCPKT;
    if (set) {
        memcpy(request.data, data, request.size);
    }
    struct term_reply reply;
    int rc;
    /* 背景からの設定変更で SIGTTOU を受けた場合、再開時の前景で判定し直す。 */
    do {
        rc = exchange(tty, &request, &reply);
    } while (set && rc == -EAGAIN);
    if (!rc && !set) {
        memcpy(data, reply.data, request.size);
    }
    return rc;
}

static int terminal_ioctl(struct description *s, unsigned command, void *data)
{
    const struct terminal_ref *tty = reference(s);
    switch (command) {
    case TIOCGPTPEER:
        return tty->master ? open_terminal(tty, (int)(uintptr_t)data) : -EIO;
    case TIOCSCTTY:
        return control(tty, LPRS_TTY_ATTACH, (int)(uintptr_t)data, 0, NULL, NULL);
    case TIOCNOTTY:
        return control(tty, LPRS_TTY_DETACH, 0, 0, NULL, NULL);
    case TIOCGSID:
    case TIOCGPGRP: {
        if (!data) {
            return -EFAULT;
        }
        int operation = command == TIOCGSID ? LPRS_TTY_SID : LPRS_GETFG;
        int id = control(tty, operation, 0, 0, NULL, NULL);
        if (id < 0) {
            return id;
        }
        *(int *)data = id;
        return 0;
    }
    case TIOCSPGRP: {
        if (!data) {
            return -EFAULT;
        }
        int rc;
        do {
            rc = control(tty, LPRS_SETFG, *(int *)data, 0, NULL, NULL);
        } while (rc == -EAGAIN);
        return rc;
    }
    case FIONBIO:
        if (!data) {
            return -EFAULT;
        }
        if (s) {
            if (*(int *)data) {
                s->state->flags |= O_NONBLOCK;
            } else {
                s->state->flags &= ~O_NONBLOCK;
            }
        }
        return 0;
    default:
        return device_ioctl(tty, command, data);
    }
}

int terminal_stat(const struct terminal_ref *tty, struct stat *info)
{
    if (!info) {
        return -EFAULT;
    }
    struct lprs_response reply;
    int error = control(tty, LPRS_TTY_STAT, 0, 0, &reply, NULL);
    if (error) {
        return error;
    }
    /* ttyname は FD と /proc/self/fd のリンク先のデバイスと inode を照合する。 */
    *info = (struct stat){
        .st_mode = S_IFCHR | reply.status,
        .st_uid = reply.uid,
        .st_gid = reply.gid,
        .st_rdev = tty->master ? makedev(5, 2) :
                   lprs_is_vt(tty->number) ? makedev(4, tty->number - LPRS_VT_BASE) :
                   makedev(136, tty->number),
        .st_ino = tty->master ? 1 : 3u + tty->number,
        .st_nlink = 1,
        .st_blksize = 4096,
    };
    return 0;
}

long terminal_call(struct description *s, registers *r)
{
    const struct terminal_ref *tty = reference(s);
    void *data = (void *)r->rsi;
    size_t size = r->rdx;
    int flags = s ? s->state->flags : O_RDWR;
    switch (r->rax) {
    case SYS_fcntl:
        if (r->rsi == F_GETFL) {
            return flags;
        }
        if (s && r->rsi == F_SETFL) {
            s->state->flags = (flags & ~O_NONBLOCK) | (r->rdx & O_NONBLOCK);
            return 0;
        }
        return -EINVAL;
    case SYS_ioctl:
        return terminal_ioctl(s, r->rsi, (void *)r->rdx);
    case SYS_lseek:
        return -ESPIPE;
    case SYS_fchown:
        return control(tty, LPRS_TTY_CHOWN, r->rsi, r->rdx, NULL, NULL);
    case SYS_fchmod:
        return control(tty, LPRS_TTY_CHMOD, r->rsi, 0, NULL, NULL);
    case SYS_fstat:
        return terminal_stat(tty, data);
    case SYS_read:
    case SYS_readv:
        if ((flags & O_ACCMODE) == O_WRONLY) {
            return -EBADF;
        }
        return r->rax == SYS_read ? transfer(s, TERM_READ, data, size)
                                  : transfer_vector(s, TERM_READ, data, size);
    case SYS_write:
    case SYS_writev:
        if ((flags & O_ACCMODE) == O_RDONLY) {
            return -EBADF;
        }
        return r->rax == SYS_write ? transfer(s, TERM_WRITE, data, size)
                                   : transfer_vector(s, TERM_WRITE, data, size);
    default:
        return -EINVAL;
    }
}

int terminal_events(struct description *s)
{
    struct lprs_tty_io request = {.operation = TERM_POLL};
    struct term_reply reply;
    return exchange(reference(s), &request, &reply);
}
