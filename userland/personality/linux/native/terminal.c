#include "runtime.h"
#include "../../../termd/include/termd/client_native.h"
#include <sys/stat.h>
#include <termios.h>
#include <sys/uio.h>

/* SIGTTIN / SIGTTOU で停止した後は、再開時の前景グループで判定し直す。 */
static int check_access(int op, int value)
{
    int rc;
    do {
        rc = job_call(op, value, 0);
    } while (rc == -EAGAIN);
    return rc;
}

static long transfer(unsigned op, void *data, size_t bytes)
{
    size_t done = 0;
    unsigned settings[9] = {0};
    if (op == TERM_WRITE) term_ioctl(0, TCGETS, settings);
    while (done < bytes) {
        job_clear();
        if (op == TERM_READ || (settings[3] & TOSTOP)) {
            int rc = check_access(op == TERM_READ ? LPRS_READ : LPRS_TTY_WRITE, 0);
            if (rc) return done ? (long)done : rc;
        }
        int n = term_io(0, op, (char *)data + done, bytes - done);
        if (n == -EAGAIN && !done) {
            if (job_interrupted()) return -EINTR;
            if (job_wait(TTY_CHANGED | SIGNAL_CHANGED, PACHA_FOREVER)) return -EIO;
            continue;
        }
        if (n <= 0) return done ? (long)done : n;
        done += n;
        if (op == TERM_READ) break;
    }
    return done;
}

long terminal_call(registers *r)
{
    void *data = (void *)r->rsi;
    size_t size = r->rdx;
    switch (r->rax) {
    case SYS_ioctl:
        if (r->rsi == TIOCGSID) {
            if (!r->rdx) return -EFAULT;
            if (job_call(LPRS_CTTY, 0, 0)) return -ENOTTY;
            int sid = job_call(LPRS_GETSID, 0, 0);
            if (sid < 0) return sid;
            *(int *)r->rdx = sid;
            return 0;
        }
        if (r->rsi == TIOCGPGRP || r->rsi == TIOCSPGRP) {
            int *group = (int *)r->rdx;
            if (!group) return -EFAULT;
            if (r->rsi == TIOCSPGRP) return check_access(LPRS_SETFG, *group);
            int fg = job_call(LPRS_GETFG, 0, 0);
            if (fg < 0) return fg;
            *group = fg;
            return 0;
        }
        if (r->rsi == TCSETS || r->rsi == TCSETSW || r->rsi == TCSETSF || r->rsi == TIOCSWINSZ) {
            int rc = check_access(LPRS_TTY_WRITE, 0);
            if (rc) return rc;
        }
        return term_ioctl(0, r->rsi, (void *)r->rdx);
    case SYS_lseek: return -ESPIPE;
    case SYS_fstat:
        *(struct stat *)data = (struct stat){.st_mode = S_IFCHR | 0620, .st_nlink = 1};
        return 0;
    case SYS_read: return transfer(TERM_READ, data, size);
    case SYS_write: return transfer(TERM_WRITE, data, size);
    case SYS_readv: case SYS_writev: {
        if (size > 1024) return -EINVAL;
        struct iovec *v = data;
        long total = 0;
        for (size_t i = 0; i < size; ++i) {
            if (!v[i].iov_len) continue;
            long n = transfer(r->rax == SYS_readv ? TERM_READ : TERM_WRITE, v[i].iov_base, v[i].iov_len);
            if (n <= 0) return total ? total : n;
            total += n;
            if (r->rax == SYS_readv || (size_t)n < v[i].iov_len) break;
        }
        return total;
    }
    default: return -EINVAL;
    }
}

int terminal_events(void)
{
    struct term_request req = {.operation = TERM_POLL};
    struct term_reply reply;
    return term_exchange(0, &req, &reply, NULL);
}
