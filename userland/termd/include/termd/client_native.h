#pragma once
#include "../../../../kobox2/linux-sandbox/kobox/boot/pty_service.h"
#include <pacha/channel.h>
#include <errno.h>
#include <string.h>
#include <sys/ioctl.h>

static inline int term_exchange(int fd, struct term_request *req, struct term_reply *result, int *pair)
{
    struct pacha_message m;
    ipc_message(&m, req, sizeof *req);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof *result, pair ? 2 : 0, PACHA_FOREVER};
    int rc = ipc_call(fd, &m, limit, &box);
    const struct pacha_message *reply = &box.delivery.message;
    if (rc || reply->size != sizeof *result) rc = -EIO;
    else {
        memcpy(result, reply->data, sizeof *result);
        rc = result->result;
        if (!rc && pair) {
            if (reply->count != 2) rc = -EIO;
            else {
                pair[0] = ipc_detach(&box, 0);
                pair[1] = ipc_detach(&box, 1);
            }
        }
    }
    ipc_release(&box);
    return rc;
}

static inline int term_open(int port, int pair[2])
{
    struct term_request req = {.operation = TERM_OPEN};
    struct term_reply reply;
    return term_exchange(port, &req, &reply, pair);
}

/* 端末番号は渡さない。どちら側を操作できるかは呼出端で決まる。 */
static inline int term_io_via(int fd, unsigned tag, unsigned op, void *data, size_t size)
{
    struct term_request req = {.operation = tag | op};
    struct term_reply reply;
    if (!size) return 0;
    req.size = size < sizeof req.data ? size : sizeof req.data;
    if (op == TERM_WRITE) memcpy(req.data, data, req.size);
    int n = term_exchange(fd, &req, &reply, NULL);
    if (n > req.size) return -EIO;
    if (n > 0 && op == TERM_READ) memcpy(data, reply.data, n);
    return n;
}

static inline int term_io(int fd, unsigned op, void *data, size_t size)
{
    return term_io_via(fd, 0, op, data, size);
}

static inline int term_ioctl_via(int fd, unsigned tag, unsigned command, void *data)
{
    struct term_request req = {.operation = tag | TERM_IOCTL, .command = command};
    struct term_reply reply;
    switch (command) {
    case TCGETS: case TCSETS: case TCSETSW: case TCSETSF:
        req.size = 36; /* x86_64 のカーネルtermios。libcの拡張領域は含めない。 */
        break;
    case TIOCGWINSZ: case TIOCSWINSZ: req.size = sizeof(struct winsize); break;
    case FIONREAD: req.size = sizeof(int); break;
    default: return -ENOTTY;
    }
    if (!data) return -EFAULT;
    int get = command == TCGETS || command == TIOCGWINSZ || command == FIONREAD;
    if (!get) memcpy(req.data, data, req.size);
    int rc = term_exchange(fd, &req, &reply, NULL);
    if (!rc && get) memcpy(data, reply.data, req.size);
    return rc;
}

static inline int term_ioctl(int fd, unsigned command, void *data)
{
    return term_ioctl_via(fd, 0, command, data);
}
