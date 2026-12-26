#define _GNU_SOURCE
#include "descriptors.h"
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/uio.h>

static int make_pipe(int *out, int flags)
{
    if (!out) {
        return -EFAULT;
    }
    if (flags & ~(O_NONBLOCK | O_CLOEXEC)) {
        return -EINVAL;
    }
    struct pacha_pair pair;
    struct pacha_pair_create req = {
        {{PACHA_NO_FD, 0,
          PACHA_R_READ | PACHA_R_WAIT | PACHA_R_DUP | PACHA_R_TRANSFER | PACHA_R_INSPECT},
         PACHA_IO_BYTES},
        PACHA_R_WRITE | PACHA_R_WAIT | PACHA_R_DUP | PACHA_R_TRANSFER | PACHA_R_INSPECT};
    if (pacha_sys_io_pipe(req, &pair)) {
        return -EMFILE;
    }
    int first = install_stream(PIPE_IN, pair.first, flags);
    if (first < 0) {
        pacha_sys_fd_close(pair.second);
        return first;
    }
    int second = install_stream(PIPE_OUT, pair.second, flags | O_WRONLY);
    if (second < 0) {
        close_stream(first);
        return second;
    }
    out[0] = first;
    out[1] = second;
    return 0;
}

static int signal_fd(int fd, const uint64_t *mask, int flags)
{
    if (!mask) {
        return -EFAULT;
    }
    if (fd == -1) {
        fd = install_stream(SIGNALS, -1, flags | O_RDWR);
        if (fd < 0) {
            return fd;
        }
    }
    struct description *s = description_for(fd);
    if (!s) {
        return native_file(fd) < 0 ? -EBADF : -EINVAL;
    }
    if (s->kind != SIGNALS) {
        return -EINVAL;
    }
    s->state->mask = *mask;
    return fd;
}

long stream_create(registers *r)
{
    int a = r->rdi, flags = r->rsi;
    const unsigned stream_rights =
        PACHA_R_READ | PACHA_R_WAIT | PACHA_R_DUP | PACHA_R_TRANSFER | PACHA_R_INSPECT;
    int fd, handle;
    switch (r->rax) {
    case SYS_pipe:
    case SYS_pipe2:
        return make_pipe((void *)r->rdi, r->rax == SYS_pipe ? 0 : flags);
    case SYS_epoll_create:
    case SYS_epoll_create1:
        if (r->rax == SYS_epoll_create && a < 1) {
            return -EINVAL;
        }
        flags = r->rax == SYS_epoll_create ? 0 : a;
        if (flags & ~O_CLOEXEC) {
            return -EINVAL;
        }
        return install_stream(QUEUE, -1, flags | O_RDWR);
    case SYS_signalfd:
    case SYS_signalfd4:
        flags = r->rax == SYS_signalfd ? 0 : r->r10;
        if (r->rdx != 8 || flags & ~(O_NONBLOCK | O_CLOEXEC)) {
            return -EINVAL;
        }
        return signal_fd(a, (void *)r->rsi, flags);
    case SYS_eventfd:
    case SYS_eventfd2: {
        if (r->rax == SYS_eventfd) {
            flags = 0;
        }
        if (flags & ~(O_NONBLOCK | O_CLOEXEC | EFD_SEMAPHORE)) {
            return -EINVAL;
        }
        struct pacha_event_create event = {
            .create = {PACHA_NO_FD, 0, stream_rights | PACHA_R_WRITE},
            .initial = (unsigned)a,
            .mode = flags & EFD_SEMAPHORE ? PACHA_EVENT_SEMAPHORE : PACHA_EVENT_DRAIN,
        };
        handle = pacha_sys_io_event(event);
        if (handle < 0) {
            return -EMFILE;
        }
        return install_stream(COUNTER, handle, (flags & ~EFD_SEMAPHORE) | O_RDWR);
    }
    case SYS_timerfd_create: {
        struct pacha_alloc req = {.create = {PACHA_NO_FD, 0, stream_rights}};
        if (flags & ~(O_NONBLOCK | O_CLOEXEC)) {
            return -EINVAL;
        }
        if (a != CLOCK_REALTIME && a != CLOCK_MONOTONIC && a != CLOCK_BOOTTIME) {
            return -EINVAL;
        }
        req.create.rights |= PACHA_R_CONFIG | PACHA_R_INSPECT;
        req.amount = a == CLOCK_REALTIME ? PACHA_REALTIME : PACHA_MONOTONIC;
        handle = pacha_sys_time_timer(req);
        if (handle < 0) {
            return -EMFILE;
        }
        fd = install_stream(TIMER, handle, flags | O_RDWR);
        if (fd >= 0) {
            description_for(fd)->clock = req.amount;
        }
        return fd;
    }
    default:
        return -ENOSYS;
    }
}

static struct timespec split_ns(uint64_t ns)
{
    return (struct timespec){ns / 1000000000, ns % 1000000000};
}

int to_ns(struct timespec ts, uint64_t *out)
{
    if (ts.tv_sec < 0 || (unsigned long)ts.tv_nsec >= 1000000000 ||
        (uint64_t)ts.tv_sec > (UINT64_MAX - ts.tv_nsec) / 1000000000) {
        return -EINVAL;
    }
    *out = ts.tv_sec * 1000000000ull + ts.tv_nsec;
    return 0;
}

/* Linux の timerfd は正の期限を符号付きナノ秒の上限で飽和させる。
 * 時刻変更だけを待つ利用者は time_t の最大値を渡すことがある。 */
static int timer_ns(struct timespec ts, uint64_t *out)
{
    if (ts.tv_sec < 0 || (unsigned long)ts.tv_nsec >= 1000000000) return -EINVAL;
    if (to_ns(ts, out) || *out > INT64_MAX) *out = INT64_MAX;
    return 0;
}

static int timer_call(struct description *s, registers *r)
{
    if (s->kind != TIMER) {
        return -EINVAL;
    }
    struct pacha_time now;
    if (pacha_sys_time_read((struct pacha_value){s->clock}, &now)) {
        return -EIO;
    }
    struct pacha_timer old;
    struct itimerspec *out;
    if (r->rax == SYS_timerfd_settime) {
        struct itimerspec *value = (void *)r->rdx;
        if (!value) {
            return -EFAULT;
        }
        struct pacha_timer next;
        /* REALTIME の epoch は起動時に確定し clock_settime は EPERM。
         * 現在は CANCEL_ON_SET が発火する不連続な時刻変更はない。 */
        if (r->rsi & ~(TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET) ||
            timer_ns(value->it_interval, &next.period) || timer_ns(value->it_value, &next.first)) {
            return -EINVAL;
        }
        if (next.first && !(r->rsi & TFD_TIMER_ABSTIME)) {
            next.first = now.ns > INT64_MAX - next.first ? INT64_MAX : now.ns + next.first;
        }
        if (pacha_sys_time_arm(s->handle, next, &old)) {
            return -EINVAL;
        }
        out = (void *)r->r10;
        stream_changed(s);
    } else {
        out = (void *)r->rsi;
        if (!out) {
            return -EFAULT;
        }
        if (pacha_sys_time_query(s->handle, &old)) {
            return -EIO;
        }
    }
    if (out) {
        out->it_interval = split_ns(old.period);
        out->it_value = split_ns(old.first > now.ns ? old.first - now.ns : 0);
    }
    return 0;
}

static long read_signals(struct description *s, struct signalfd_siginfo *out, size_t size)
{
    if (size < sizeof *out) {
        return -EINVAL;
    }
    uint64_t mask = s->state->mask;
    size_t done = 0;
    while (size - done >= sizeof *out) {
        int sender;
        int sig = consume_signal(mask, &sender);
        if (sig <= 0) {
            if (done) {
                return done;
            }
            return sig ? sig : -EAGAIN;
        }
        *out++ = (struct signalfd_siginfo){
            .ssi_signo = sig, .ssi_pid = sender, .ssi_uid = current_credentials()->user.real};
        done += sizeof *out;
    }
    return done;
}

static long transfer(struct description *s, int writing, void *buf, size_t size)
{
    if (s->kind == QUEUE || (writing && (s->kind == SIGNALS || s->kind == TIMER))) {
        return -EINVAL;
    }
    if (writing ? s->kind == PIPE_IN : s->kind == PIPE_OUT) {
        return -EBADF;
    }
    if (s->kind == SIGNALS) {
        return read_signals(s, buf, size);
    }
    if (s->kind == COUNTER || s->kind == TIMER) {
        if (size < 8) {
            return -EINVAL;
        }
        size = 8;
    }
    if (!size) {
        return 0;
    }
    if (!buf) {
        return -EFAULT;
    }
    if (size > PACHA_IO_BYTES) {
        size = PACHA_IO_BYTES;
    }
    struct pacha_range range = {(uintptr_t)buf, size};
    struct pacha_list list = {(uintptr_t)&range, 1};
    int fd = s->handle;
    int state = 0;
    if (s->kind == FIFO) {
        int mode = s->state->flags & O_ACCMODE;
        if (writing ? mode == O_RDONLY : mode == O_WRONLY) {
            return -EBADF;
        }
        if (writing && mode == O_RDWR) {
            fd = s->writer;
        }
        state = job_call(LPRS_FIFO_STATE, s->token, 0);
        if (state < 0) {
            return state;
        }
        if (writing && !(state & FIFO_READERS)) {
            return -EPIPE;
        }
    }
    long n = writing ? pacha_sys_io_write(fd, list) : pacha_sys_io_read(fd, list);
    if (n == PACHA_AGAIN && s->kind == FIFO && !writing && !(state & FIFO_WRITERS)) {
        return 0;
    }
    if (n == PACHA_AGAIN) {
        return -EAGAIN;
    }
    if (n == PACHA_CLOSED) {
        return writing ? -EPIPE : 0;
    }
    if (n < 0) {
        return n == PACHA_FAULT ? -EFAULT : -EINVAL;
    }
    return n;
}

static long stream_io(struct description *s, int writing, void *data, size_t size)
{
    for (;;) {
        long n = transfer(s, writing, data, size);
        if (n == -EPIPE) {
            job_call(LPRS_KILL, process_id(), SIGPIPE);
        }
        if (n != -EAGAIN || (s->state->flags & O_NONBLOCK)) {
            stream_changed(s);
            return n;
        }
        int rc = wait_stream(s, writing);
        if (rc) {
            return rc;
        }
    }
}

/* 短い writev を複数の書込みに分けると、途中に別の書き手が入る。 */
static long vector_io(struct description *s, int writing, struct iovec *v, size_t count)
{
    if (count > 1024) {
        return -EINVAL;
    }
    size_t size = 0;
    for (size_t i = 0; i < count; ++i) {
        if (v[i].iov_len >= PACHA_IO_BYTES - size) {
            size = PACHA_IO_BYTES;
            break;
        }
        size += v[i].iov_len;
    }
    if (!size) {
        return 0;
    }
    char *buf = malloc(size);
    if (!buf) {
        return -ENOMEM;
    }
    long n = writing ? (long)size : stream_io(s, 0, buf, size);
    for (size_t off = 0, i = 0; (long)off < n && i < count; ++i) {
        size_t len = v[i].iov_len < n - off ? v[i].iov_len : n - off;
        if (writing) {
            memcpy(buf + off, v[i].iov_base, len);
        } else {
            memcpy(v[i].iov_base, buf + off, len);
        }
        off += len;
    }
    if (writing) {
        n = stream_io(s, 1, buf, size);
    }
    free(buf);
    return n;
}

/* Linux x86_64 PIDFD_GET_INFO。呼出側が確保した領域の範囲内で、
 * Supervisor が同時に観測できた項目だけを mask に含める。 */
static long pidfd_info(int pid, unsigned command, void *out)
{
    struct info {
        uint64_t mask, cgroupid;
        uint32_t pid, tgid, ppid, ruid, rgid, euid, egid, suid, sgid, fsuid, fsgid;
        int32_t exit_code;
    };
    _Static_assert(sizeof(struct info) == 64, "pidfd_info layout");
    if ((command & 0xc000ffff) != 0xc000ff0b) return -ENOTTY;
    unsigned size = (command >> 16) & 0x3fff;
    if (size < sizeof(struct info)) return -EINVAL;
    if (size > 4096) return -E2BIG;
    if (!guest_accessible(out, size, PACHA_VM_WRITE) ||
        !guest_accessible(out, sizeof(uint64_t), PACHA_VM_READ)) return -EFAULT;
    uint64_t requested;
    memcpy(&requested, out, sizeof requested);
    struct lprs_request request = {LPRS_PIDFD_INFO, pid, 0};
    struct pacha_message msg;
    ipc_message(&msg, &request, sizeof request);
    struct lprs_pidfd_info p = {.pid = -EIO};
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof p, 0, PACHA_FOREVER};
    if (!ipc_call(job_port(), &msg, limit, &box) && box.delivery.message.size == sizeof p)
        memcpy(&p, box.delivery.message.data, sizeof p);
    ipc_release(&box);
    if (p.pid < 0) return p.pid;
    enum { PID = 1, CREDS = 2, CGROUP_ID = 4, EXIT_STATUS = 8 };
    struct info result = {
        .mask = PID | CREDS | CGROUP_ID, .cgroupid = p.cgroup_inode,
        .pid = p.pid, .tgid = p.pid, .ppid = p.parent,
        .ruid = p.user.real, .rgid = p.group.real, .euid = p.user.effective,
        .egid = p.group.effective, .suid = p.user.saved, .sgid = p.group.saved,
        .fsuid = p.user.fs, .fsgid = p.group.fs,
    };
    if ((requested & EXIT_STATUS) && p.exited) {
        result.mask |= EXIT_STATUS;
        result.exit_code = p.status;
    }
    memset(out, 0, size);
    memcpy(out, &result, sizeof result);
    return 0;
}

long stream_call(struct description *s, registers *r)
{
    if (s->kind == NOTIFY && r->rax != SYS_fcntl && r->rax != SYS_fstat) {
        return monitor_io(s, r);
    }
    if (s->kind == PIDFD && r->rax == SYS_ioctl)
        return pidfd_info(s->token, r->rsi, (void *)r->rdx);
    if (s->kind == PIDFD && r->rax != SYS_fcntl && r->rax != SYS_fstat) {
        return -EINVAL;
    }
    void *buf = (void *)r->rsi;
    switch (r->rax) {
    case SYS_ioctl: {
        if (r->rsi != FIONBIO ||
            (s->kind != PIPE_IN && s->kind != PIPE_OUT && s->kind != FIFO)) return -ENOTTY;
        int enabled;
        if (!guest_accessible((void *)r->rdx, sizeof enabled, PACHA_VM_READ)) return -EFAULT;
        memcpy(&enabled, (void *)r->rdx, sizeof enabled);
        s->state->flags = (s->state->flags & ~O_NONBLOCK) | (enabled ? O_NONBLOCK : 0);
        return 0;
    }
    case SYS_fcntl:
        if (r->rsi == F_GETFL) {
            return s->state->flags;
        }
        if (r->rsi != F_SETFL) {
            return -EINVAL;
        }
        s->state->flags = (s->state->flags & ~O_NONBLOCK) | (r->rdx & O_NONBLOCK);
        return 0;
    case SYS_timerfd_gettime:
    case SYS_timerfd_settime:
        return timer_call(s, r);
    case SYS_read:
    case SYS_write:
        return stream_io(s, r->rax == SYS_write, buf, r->rdx);
    case SYS_readv:
    case SYS_writev:
        return vector_io(s, r->rax == SYS_writev, buf, r->rdx);
    case SYS_lseek:
        return -ESPIPE;
    case SYS_fstat: {
        int pipe = s->kind == PIPE_IN || s->kind == PIPE_OUT || s->kind == FIFO;
        *(struct stat *)buf =
            (struct stat){.st_mode = (pipe ? S_IFIFO : 0) | 0600, .st_nlink = 1};
        return 0;
    }
    default:
        return -EINVAL;
    }
}
