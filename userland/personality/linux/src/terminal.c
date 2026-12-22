#include "runtime.h"
#include "../../../termd/include/termd/client_native.h"
#include <sys/stat.h>
#include <sys/uio.h>
#include <termios.h>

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
    if (bytes && !data) {
        return -EFAULT;
    }

    size_t done = 0;
    while (done < bytes) {
        job_clear();
        int error = check_access(op == TERM_READ ? LPRS_READ : LPRS_TTY_WRITE, 0);
        if (error) {
            return done ? (long)done : error;
        }

        char *cursor = (char *)data + done;
        int n = term_io_via(job_port(), LPRS_TERMINAL, op, cursor, bytes - done);
        if (n == -EAGAIN && !done) {
            if (job_interrupted()) {
                return -EINTR;
            }
            if (job_wait(TTY_CHANGED | SIGNAL_CHANGED, PACHA_FOREVER)) {
                return -EIO;
            }
            continue;
        }
        if (n <= 0) {
            return done ? (long)done : n;
        }
        done += n;
        if (op == TERM_READ) {
            break;
        }
    }
    return done;
}

static long transfer_vector(unsigned op, const struct iovec *vec, size_t count)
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
        long n = transfer(op, vec[i].iov_base, vec[i].iov_len);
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

static int terminal_ioctl(unsigned command, void *data)
{
    switch (command) {
    case TIOCSCTTY:
        return job_call(LPRS_TTY_ATTACH, (int)(uintptr_t)data, 0);
    case TIOCGSID:
    case TIOCGPGRP: {
        if (!data) {
            return -EFAULT;
        }
        int operation = command == TIOCGSID ? LPRS_TTY_SID : LPRS_GETFG;
        int id = job_call(operation, 0, 0);
        if (id < 0) {
            return id;
        }
        *(int *)data = id;
        return 0;
    }
    case TIOCSPGRP:
        return data ? check_access(LPRS_SETFG, *(int *)data) : -EFAULT;
    case TCSETS:
    case TCSETSW:
    case TCSETSF:
    case TIOCSWINSZ: {
        int error = check_access(LPRS_TTY_CONFIGURE, 0);
        if (error) {
            return error;
        }
        break;
    }
    }

    return term_ioctl_via(job_port(), LPRS_TERMINAL, command, data);
}

static int terminal_stat(struct stat *info)
{
    if (!info) {
        return -EFAULT;
    }
    struct lprs_response reply;
    int error = job_query(LPRS_TTY_STAT, 0, 0, &reply);
    if (error) {
        return error;
    }
    /* ttyname は FD と /proc/self/fd のリンク先のデバイスと inode を照合する。 */
    *info = (struct stat){
        .st_mode = S_IFCHR | reply.status,
        .st_uid = reply.uid,
        .st_gid = reply.gid,
        .st_rdev = 136 * 256,
        .st_ino = 1,
        .st_nlink = 1,
        .st_blksize = 4096,
    };
    return 0;
}

long terminal_call(registers *r)
{
    void *data = (void *)r->rsi;
    size_t size = r->rdx;
    switch (r->rax) {
    case SYS_ioctl:
        return terminal_ioctl(r->rsi, (void *)r->rdx);
    case SYS_lseek:
        return -ESPIPE;
    case SYS_fchown:
        return job_call(LPRS_TTY_CHOWN, r->rsi, r->rdx);
    case SYS_fchmod:
        return job_call(LPRS_TTY_CHMOD, r->rsi, 0);
    case SYS_fstat:
        return terminal_stat(data);
    case SYS_read:
        return transfer(TERM_READ, data, size);
    case SYS_write:
        return transfer(TERM_WRITE, data, size);
    case SYS_readv:
        return transfer_vector(TERM_READ, data, size);
    case SYS_writev:
        return transfer_vector(TERM_WRITE, data, size);
    default:
        return -EINVAL;
    }
}

int terminal_events(void)
{
    struct term_request req = {.operation = LPRS_TERMINAL | TERM_POLL};
    struct term_reply reply;
    return term_exchange(job_port(), &req, &reply, NULL);
}
