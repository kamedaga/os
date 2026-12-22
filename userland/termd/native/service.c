/* SPDX-License-Identifier: MIT */
#include <pacha/channel.h>
#include <pacha/capsule.h>
#include <errno.h>
#include <string.h>
#include "boot/pty_service.h"
#include "runtime_native.h"
#include "../include/termd/delegate.h"

enum { PTMX = 5 };
struct terminal {
    struct terminal *next;
    uint64_t id;
    int master, slave;
    struct kobox_pty linux_pair;
};
static struct terminal *active;
static uint64_t sequence;
static int events;
static int (*request)(struct kobox_pty *, int, struct term_request *);

static int watch(int fd, uint64_t cookie)
{
    struct pacha_watch_control add = {
        .operation = PACHA_WATCH_ADD, .fd = fd, .cookie = cookie,
        .conditions = PACHA_READABLE | PACHA_PEER_CLOSED,
    };
    return pacha_sys_wait_control(events, add);
}

static void close_side(struct terminal *t, int master)
{
    int *fd = master ? &t->master : &t->slave;

    struct term_request close = {.operation = TERM_CLOSE};
    request(&t->linux_pair, master, &close);
    if (*fd >= 0) pacha_sys_fd_close(*fd);
    *fd = -1;
    if (!master && t->master >= 0) ipc_notify(t->master, 1);
    /* Linux側の中継スレッドが止まるまで送信端を再利用させない。 */
    if (!master && t->linux_pair.port >= 0) pacha_sys_fd_close(t->linux_pair.port);
}

static int endpoint(int *server, int *client, uint64_t cookie)
{
    struct pacha_pair pair;
    int rc = ipc_pair(8, PACHA_R_RECV | PACHA_R_WAIT | PACHA_R_SEND, PACHA_R_CALL | PACHA_R_TRANSFER | PACHA_R_WAIT, &pair);
    if (rc) return rc;
    *server = pair.first;
    *client = pair.second;
    return watch(*server, cookie);
}

/* 二つの呼出端を一度の返信で渡す。返信前に失敗した場合は両側を戻す。 */
static int allocate(int *master, int *slave)
{
    if (sequence == UINT64_MAX >> 1) return -ENOSPC;
    /* 新しい両端と、次の要求の返信権と添付FDを受け取れる余裕を残す。 */
    struct pacha_table_info table;
    if (pacha_sys_fd_table((struct pacha_value){0}, &table)) return -ENFILE;
    if (table.free < 4 + 1 + PACHA_IPC_FDS &&
        pacha_sys_fd_table((struct pacha_value){table.capacity + PACHA_BATCH}, &table))
        return -ENFILE;
    struct terminal *t;
    void *page;
    if (ph_allocate_private(4096, &page)) return -ENOMEM;
    t = page;
    *t = (struct terminal){.id = ++sequence, .master = -1, .slave = -1};
    struct term_request open = {.operation = TERM_OPEN};
    int rc = request(&t->linux_pair, 1, &open);
    if (!rc) {
        rc = endpoint(&t->master, master, t->id * 2);
        if (!rc) rc = endpoint(&t->slave, slave, t->id * 2 + 1);
        if (rc) {
            close_side(t, 1);
            close_side(t, 0);
            rc = -ENFILE;
        }
    }
    if (rc) {
        ph_unmap(t, 4096);
        return rc;
    }
    t->next = active;
    active = t;
    return 0;
}

/* LinuxのPIDは端末サーバー内だけで有効。配送先はPTY固有の送信端で指定する。 */
static int forward_signal(int port, int sig)
{
    /* 0は読み書き可能性の変化。標準シグナルは同じ番号を合流させる。 */
    return ipc_notify(port, UINT64_C(1) << sig);
}

static int bind_supervisor(struct terminal *t, struct ipc_inbox *box, struct term_request *req)
{
    struct kobox_pty *pair = &t->linux_pair;
    if (pair->port >= 0) return -EBUSY;
    if (box->delivery.message.rights[0] != PACHA_R_SEND) return -EINVAL;
    if (t->master < 0) return -EIO;
    pair->master_port = t->master;
    pair->notify = forward_signal;
    pair->port = ipc_detach(box, 0);
    int rc = request(pair, 0, req);
    if (rc) {
        pacha_sys_fd_close(pair->port);
        pair->port = -1;
    }
    return rc;
}

static int dispatch(uint64_t cookie)
{
    /* 同一バッチ内の古い通知を再利用されたFDに届けない。 */
    struct terminal **link = &active;
    while (*link && (*link)->id != (cookie >> 1)) link = &(*link)->next;
    struct terminal *t = *link;
    if (cookie && !t) return 0;
    int master = !(cookie & 1);
    int fd = t ? (master ? t->master : t->slave) : PTMX;
    if (fd < 0) return 0;
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {PACHA_IPC_BYTES, PACHA_IPC_FDS, 0};
    int rc = ipc_receive(fd, limit, &box);
    if (rc == PACHA_AGAIN) return 0;
    if (rc == PACHA_CLOSED && t) {
        close_side(t, master);
        if (t->master < 0 && t->slave < 0) {
            *link = t->next;
            ph_unmap(t, 4096);
        }
        return 0;
    }
    if (rc) return rc;
    const struct pacha_message *m = &box.delivery.message;
    struct term_request req;
    struct term_reply reply = {.result = -EINVAL};
    int a = -1, b = -1;
    if (box.delivery.reply >= 0 && m->size == sizeof req) {
        memcpy(&req, m->data, sizeof req);
        if (m->count == 1 && t && !master && req.operation == TERM_BIND) {
            reply.result = bind_supervisor(t, &box, &req);
            if (!reply.result) {
                memcpy(reply.data, TERM_SLAVE_CONTEXT, sizeof TERM_SLAVE_CONTEXT);
            }
        }
        if (!m->count && !t && req.operation == TERM_OPEN) reply.result = allocate(&a, &b);
        if (!m->count && t && (req.operation == TERM_READ || req.operation == TERM_WRITE ||
                  req.operation == TERM_IOCTL || req.operation == TERM_POLL)) {
            reply.result = request(&t->linux_pair, master, &req);
            memcpy(reply.data, req.data, sizeof reply.data);
        }
    }
    struct pacha_message response;
    ipc_message(&response, &reply, sizeof reply);
    if (!t && !reply.result) {
        /* 中継時だけmasterの再委譲を許す。発行済みの別PTYは指定できない。 */
        ipc_attach(&response, a, PACHA_R_CALL | PACHA_R_WAIT |
                   (req.command == TERM_DELEGATE_MASTER ? PACHA_R_TRANSFER : 0));
        ipc_attach(&response, b, PACHA_R_CALL | PACHA_R_TRANSFER);
    }
    ipc_reply(&box, &response);
    ipc_release(&box);
    if (a >= 0) pacha_sys_fd_close(a);
    if (b >= 0) pacha_sys_fd_close(b);
    return 0;
}

int term_serve(int (*backend)(struct kobox_pty *, int, struct term_request *))
{
    request = backend;
    events = pacha_sys_wait_bind((struct pacha_create){-1, 0, PACHA_R_CONTROL | PACHA_R_WAIT});
    if (events < 0) return events;
    int rc = watch(PTMX, 0);
    if (!rc) rc = capsule_ready();
    while (!rc) {
        struct pacha_event batch[PACHA_BATCH];
        int n = pacha_sys_wait_next(events, (struct pacha_value){PACHA_FOREVER}, batch, PACHA_BATCH);
        /* kobox2のタイマー通知が待機を中断した場合は購読を維持する。 */
        if (n == PACHA_CANCELLED || n == PACHA_AGAIN) continue;
        if (n < 0) return n;
        for (int i = 0; i < n && !rc; ++i) rc = dispatch(batch[i].cookie);
    }
    return rc;
}
