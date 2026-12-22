#define _GNU_SOURCE
#include "virtual.h"
#include <stdlib.h>
#include <fcntl.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/select.h>

static int subscribe(int set, int fd, unsigned conditions, unsigned flags, int counter)
{
    struct pacha_watch_control add = {
        .operation = PACHA_WATCH_ADD, .fd = fd, .conditions = conditions,
        .flags = flags,
    };
    int rc = pacha_sys_wait_control(set, add);
    if (rc == PACHA_BUSY) {
        /* 同じ記述の別名を統合する。Pipe は一方向なので、切断だけを
         * 見る別名によって既存の入出力条件を落とさない。 */
        if (conditions == PACHA_PEER_CLOSED) return 0;
        if (counter) add.conditions = PACHA_READABLE | PACHA_WRITABLE;
        add.operation = PACHA_WATCH_MOD;
        rc = pacha_sys_wait_control(set, add);
    }
    return rc ? -ENOMEM : 0;
}

int subscription(void)
{
    if (reserve_handles(2)) return -EMFILE;
    int set = pacha_sys_wait_bind((struct pacha_create){-1, 0, PACHA_R_CONTROL | PACHA_R_WAIT});
    if (set < 0) return -EMFILE;
    if (subscribe(set, job_notices(), PACHA_READABLE | PACHA_PEER_CLOSED, 0, 0)) {
        pacha_sys_fd_close(set);
        return -ENOMEM;
    }
    return set;
}

static int sleep_until(int set, uint64_t end)
{
    if (job_interrupted()) return -EINTR;
    struct pacha_event event;
    if (end) runtime_unlock();
    int rc = pacha_sys_wait_next(set, (struct pacha_value){end}, &event, 1);
    if (end) runtime_lock();
    if (rc == PACHA_AGAIN || rc == PACHA_TIMEOUT) return 0;
    return rc < 0 ? -EIO : 1;
}

unsigned stream_conditions(struct description *s, unsigned events)
{
    unsigned result = 0;
    if (s->kind == PIPE_IN || s->kind == PIPE_OUT) result |= PACHA_PEER_CLOSED;
    if ((events & POLLIN) && s->kind != PIPE_OUT) result |= PACHA_READABLE;
    if ((events & POLLOUT) && (s->kind == PIPE_OUT || s->kind == COUNTER)) result |= PACHA_WRITABLE;
    return result;
}

unsigned stream_events(struct description *s, unsigned conditions)
{
    unsigned events = 0;
    if (conditions & PACHA_READABLE) events |= POLLIN;
    if (conditions & PACHA_WRITABLE) events |= POLLOUT;
    if (conditions & PACHA_PEER_CLOSED) events |= s->kind == PIPE_OUT ? POLLERR : POLLHUP;
    return events;
}

int io_ready(int fd, int condition)
{
    _Alignas(8) struct pacha_watch watch = {fd, condition};
    return pacha_sys_wait_once((struct pacha_once){{(uintptr_t)&watch, 1}, 0}) > 0;
}

int sample(struct description *s, int index, unsigned events)
{
    int result = 0;
    if (!s) {
        int fd = native_file(index);
        if (fd < 0) return POLLNVAL;
        if (fd < 3 && launch_info()->terminal) {
            result = terminal_events();
            return result < 0 ? POLLERR : result & (events | POLLHUP | POLLERR);
        }
        if (!fd) {
            if (io_ready(fd, PACHA_PEER_CLOSED)) result |= POLLHUP;
            if ((events & POLLIN) && io_ready(fd, PACHA_READABLE)) result |= POLLIN;
            return result;
        }
        return events & (POLLIN | POLLOUT);
    }
    if (s->file && s->file->device == DEV_TTY) {
        int ready = terminal_events();
        return ready < 0 ? POLLERR : ready & (events | POLLHUP | POLLERR);
    }
    if (s->kind == MEMFILE || s->kind == VIRTUAL) return events & (POLLIN | POLLOUT);
    if (s->kind == LOCAL_SOCKET) return unix_events(s, events);
    if (s->kind == FIFO) return fifo_events(s, events);
    if (s->kind == SIGNALS) {
        uint64_t mask = s->state->mask;
        return (events & POLLIN) && job_call(LPRS_PENDING, mask, mask >> 32) > 0 ? POLLIN : 0;
    }
    if (s->kind == QUEUE) return POLLNVAL;
    unsigned wanted = stream_conditions(s, events);
    /* 最後の書込みを読み落とさないように、切断を確認してから残りを調べる。 */
    unsigned ready = 0;
    if ((wanted & PACHA_PEER_CLOSED) && io_ready(s->handle, PACHA_PEER_CLOSED))
        ready |= PACHA_PEER_CLOSED;
    if ((wanted & PACHA_READABLE) && io_ready(s->handle, PACHA_READABLE)) ready |= PACHA_READABLE;
    if ((wanted & PACHA_WRITABLE) && io_ready(s->handle, PACHA_WRITABLE)) ready |= PACHA_WRITABLE;
    return stream_events(s, ready);
}

int attach(int set, struct description *s, int index, unsigned events, unsigned flags)
{
    if (!s) {
        if (!launch_info()->terminal && native_file(index) == 0) {
            unsigned mask = PACHA_PEER_CLOSED;
            if (events & POLLIN) mask |= PACHA_READABLE;
            return subscribe(set, 0, mask, flags, 0);
        }
        return 0;
    }
    if (s->kind == FIFO) {
        int mode = s->state->flags & O_ACCMODE;
        if (mode != O_WRONLY && (events & POLLIN) && subscribe(set, s->handle, PACHA_READABLE, flags, 0))
            return -ENOMEM;
        if (mode != O_RDONLY && (events & POLLOUT))
            return subscribe(set, mode == O_RDWR ? s->writer : s->handle, PACHA_WRITABLE, flags, 0);
        return 0;
    }
    if (s->kind == MEMFILE || s->handle < 0 || s->kind == QUEUE) return 0;
    unsigned wanted = stream_conditions(s, events);
    return wanted ? subscribe(set, s->handle, wanted, flags, s->kind == COUNTER) : 0;
}

/* 先に購読してから状態を確認する。重複した FD や一つの通知にまとめられた
 * 複数の変化も、各呼出元のマスクで確認し直す。 */
static int poll_files(struct pollfd *fds, size_t count, uint64_t end)
{
    if (count > 1u << 20) return -EINVAL;
    int set = -1, rc;
    if (end) {
        set = subscription();
        if (set < 0) return set;
        for (size_t i = 0; i < count; ++i) {
            int fd = fds[i].fd;
            rc = attach(set, description_for(fd), fd, fds[i].events, PACHA_EDGE);
            if (rc) goto done;
        }
    }
    for (;;) {
        job_clear();
        rc = 0;
        for (size_t i = 0; i < count; ++i) {
            struct pollfd *p = &fds[i];
            p->revents = p->fd < 0 ? 0 : sample(description_for(p->fd), p->fd, p->events);
            if (p->revents) ++rc;
        }
        if (rc || !end) break;
        rc = sleep_until(set, end);
        if (rc <= 0) break;
    }
done:
    if (set >= 0) pacha_sys_fd_close(set);
    return rc;
}

int wait_stream(struct description *s, int writing)
{
    int events = writing ? POLLOUT : POLLIN;
    int set = subscription();
    if (set < 0) return set;
    int rc = attach(set, s, -1, events, 0);
    while (!rc) {
        job_clear();
        if (sample(s, -1, events)) break;
        rc = sleep_until(set, PACHA_FOREVER);
        if (rc > 0) rc = 0;
    }
    pacha_sys_fd_close(set);
    return rc;
}

static int select_files(int n, fd_set *in, fd_set *out, fd_set *ex, uint64_t end)
{
    if (n < 0 || n > FD_SETSIZE) return -EINVAL;
    struct pollfd *fds = calloc(n ? n : 1, sizeof *fds);
    if (!fds) return -ENOMEM;
    int total = 0;
    for (int i = 0; i < n; ++i) {
        int mask = 0;
        if (in && FD_ISSET(i, in)) mask |= POLLIN;
        if (out && FD_ISSET(i, out)) mask |= POLLOUT;
        if (ex && FD_ISSET(i, ex)) mask |= POLLPRI;
        if (mask) fds[total++] = (struct pollfd){i, mask, 0};
    }
    int rc = poll_files(fds, total, end);
    if (rc >= 0) {
        rc = 0;
        for (int i = 0; i < total; ++i) {
            int fd = fds[i].fd, got = fds[i].revents;
            if (got & POLLNVAL) { rc = -EBADF; break; }
            if (in && FD_ISSET(fd, in)) {
                if (got & (POLLIN | POLLHUP | POLLERR)) ++rc;
                else FD_CLR(fd, in);
            }
            if (out && FD_ISSET(fd, out)) {
                if (got & (POLLOUT | POLLERR)) ++rc;
                else FD_CLR(fd, out);
            }
            if (ex) FD_CLR(fd, ex);
        }
    }
    free(fds);
    return rc;
}

static uint64_t deadline(int ms)
{
    if (ms < 0) return PACHA_FOREVER;
    return ms ? monotonic_ns() + (uint64_t)ms * 1000000 : 0;
}

static long do_wait(registers *r)
{
    int a = r->rdi;
    void *b = (void *)r->rsi;
    if (r->rax == SYS_poll) return poll_files((void *)r->rdi, r->rsi, deadline(r->rdx));
    if (r->rax == SYS_epoll_wait || r->rax == SYS_epoll_pwait || r->rax == SYS_epoll_ctl)
        return epoll_call(r, deadline(r->r10));
    struct timespec *timeout = (void *)(r->rax == SYS_ppoll ? r->rdx : r->r8);
    struct timespec converted;
    if (r->rax == SYS_select && timeout) {
        struct timeval *tv = (void *)timeout;
        if ((unsigned long)tv->tv_usec >= 1000000) return -EINVAL;
        converted = (struct timespec){tv->tv_sec, tv->tv_usec * 1000};
        timeout = &converted;
    }
    uint64_t end = PACHA_FOREVER;
    if (timeout) {
        if (to_ns(*timeout, &end)) return -EINVAL;
        if (end) {
            uint64_t now = monotonic_ns();
            end = end > UINT64_MAX - now ? PACHA_FOREVER : now + end;
        }
    }
    if (r->rax == SYS_ppoll) return poll_files((void *)r->rdi, r->rsi, end);
    return select_files(a, b, (void *)r->rdx, (void *)r->r10, end);
}

long multiplex(registers *r)
{
    uint64_t *mask = NULL, bytes = 0, old;
    if (r->rax == SYS_ppoll) {
        mask = (void *)r->r10;
        bytes = r->r8;
    } else if (r->rax == SYS_epoll_pwait) {
        mask = (void *)r->r8;
        bytes = r->r9;
    } else if (r->rax == SYS_pselect6 && r->r9) {
        const uint64_t *pair = (void *)r->r9;
        mask = (void *)pair[0];
        bytes = pair[1];
    }
    if (!mask) return do_wait(r);
    if (bytes != 8) return -EINVAL;
    int rc = signal_swap(*mask, &old);
    if (rc) return rc;
    long result = do_wait(r);
    signal_swap(old, NULL);
    return result;
}
