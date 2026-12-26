#define _GNU_SOURCE
#include "descriptors.h"
#include <sys/socket.h>
#include <sys/uio.h>

/* UNIX とネットワークで同じ引数変換、部分成功、待機期限の規則を使う。 */
static long message(struct description *s, struct msghdr *msg, int flags,
                    int sending, uint64_t deadline)
{
    if (s->kind == NETWORK_SOCKET || s->kind == NETWORK_TUN) {
        return network_message(s, msg, flags, sending, deadline);
    }
    return unix_message(s, msg, flags, sending, deadline);
}

/* 通知で再開するたびに待ち時間を延長しないよう、バッチ全体に一つの
 * 絶対期限を使う。途中の失敗では確定済みの件数を返す。 */
long socket_batch(struct description *s, registers *r)
{
    int sending = r->rax == SYS_sendmmsg;
    struct mmsghdr *list = (void *)r->rsi;
    unsigned limit = r->rdx, flags = r->r10;
    if (limit > 1024) {
        limit = 1024;
    }
    if (limit && !list) {
        return -EFAULT;
    }
    struct timespec *timeout = sending ? NULL : (void *)r->r8;
    uint64_t deadline = PACHA_FOREVER;
    if (timeout) {
        uint64_t ns, now = monotonic_ns();
        if (to_ns(*timeout, &ns) || ns > UINT64_MAX - now) {
            return -EINVAL;
        }
        deadline = now + ns;
    }
    unsigned done = 0;
    for (; done < limit; ++done) {
        int mode = flags & ~MSG_WAITFORONE;
        if (done && (flags & MSG_WAITFORONE)) {
            mode |= MSG_DONTWAIT;
        }
        long n = message(s, &list[done].msg_hdr, mode, sending, deadline);
        if (n < 0) {
            if (!done && n != -ETIMEDOUT) {
                return n;
            }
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

long socket_transfer(struct description *s, registers *r)
{
    int n = r->rax;
    if (n == SYS_sendmsg || n == SYS_recvmsg) {
        return message(s, (void *)r->rsi, r->rdx, n == SYS_sendmsg, PACHA_FOREVER);
    }

    struct iovec single = {(void *)r->rsi, r->rdx};
    struct msghdr msg = {.msg_iov = &single, .msg_iovlen = 1};
    int flags = 0;
    socklen_t *length = NULL;
    if (n == SYS_writev || n == SYS_readv) {
        if (r->rdx > 1024) {
            return -EINVAL;
        }
        msg.msg_iov = (void *)r->rsi;
        msg.msg_iovlen = r->rdx;
    } else if (n == SYS_sendto || n == SYS_recvfrom) {
        flags = r->r10;
        msg.msg_name = (void *)r->r8;
        if (n == SYS_sendto) {
            msg.msg_namelen = r->r9;
        } else if (msg.msg_name) {
            length = (void *)r->r9;
            if (!length) {
                return -EFAULT;
            }
            msg.msg_namelen = *length;
        }
    }

    int sending = n == SYS_sendto || n == SYS_write || n == SYS_writev;
    long rc = message(s, &msg, flags, sending, PACHA_FOREVER);
    if (rc >= 0 && length) {
        *length = msg.msg_namelen;
    }
    return rc;
}
