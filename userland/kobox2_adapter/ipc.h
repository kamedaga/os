/* SPDX-License-Identifier: MIT */
#ifndef PACHA_KOBOX_IPC_H
#define PACHA_KOBOX_IPC_H

#include <stddef.h>
#include "../../abi/include/pacha/rights.h"
#include "../../abi/include/pacha/ipc.h"

#define PH_IPC_NO_FD UINT64_MAX
#define PH_IPC_CHANNEL_RIGHTS (PACHA_R_INSPECT | PACHA_R_SEND | PACHA_R_RECV | PACHA_R_WAIT)

struct ph_ipc_fd {
    uint64_t fd, rights;
};

/* 送信時は借用、受信時は所有。取り出したFDの欄にはPH_IPC_NO_FDを置く。
 * 端点は単一の所有者が扱い、破棄後も古い世代を再利用しない。 */
struct ph_ipc_packet {
    uint64_t operation, generation, correlation, value;
    size_t fd_count;
    struct ph_ipc_fd fds[PACHA_IPC_FDS];
};

struct ph_ipc {
    uint64_t generation;
    int32_t fd;
    unsigned int admitted, owned;
    int32_t rejected_reply;
    struct ph_ipc_packet rejected;
};

struct ph_ipc_notice { int32_t fd; };
enum { PH_WATCH_ADD = 1, PH_WATCH_MOD = 2, PH_WATCH_DEL = 3 };
enum { PH_WATCH_READABLE = 1, PH_WATCH_WRITABLE = 2, PH_WATCH_PEER_CLOSED = 8 };
struct ph_wait_event { uint64_t cookie; uint32_t events, reserved; };
int ph_reserve_fds(size_t count);
int ph_ipc_wait(const int *fds, size_t count, unsigned writable, unsigned readable, uint64_t deadline);
int ph_wait_set_open(void);
int ph_wait_set_close(int set);
int ph_wait_set_control(int set, uint32_t op, int fd, uint32_t conditions, uint64_t cookie);
int ph_wait_set_next(int set, struct ph_wait_event *events, size_t max_events, uint64_t deadline);
int ph_ipc_words(int fd, const uint64_t request[4], uint64_t reply[4], uint64_t deadline);
int ph_ipc_now(uint64_t *ns);
int ph_ipc_notice_open(void);
int ph_ipc_notice_close(int fd);
int ph_ipc_notify(const struct ph_ipc_notice *);
int ph_ipc_notify_consume(int fd);
int ph_ipc_notify_wait(int fd, uint64_t deadline);
int ph_ipc_pair(int pair[2]);
int ph_ipc_init(struct ph_ipc *, int fd, uint64_t generation);
int ph_ipc_send(struct ph_ipc *, const struct ph_ipc_packet *);
int ph_ipc_receive(struct ph_ipc *, uint64_t generation, struct ph_ipc_packet *);
/* 期限は単調時計の絶対ns。0は即時、UINT64_MAXは無期限。 */
int ph_ipc_receive_wait(struct ph_ipc *, uint64_t generation, struct ph_ipc_packet *, uint64_t deadline);
int ph_ipc_revoke(struct ph_ipc *, uint64_t generation);
int ph_ipc_destroy(struct ph_ipc *, uint64_t generation);
int ph_ipc_packet_release(struct ph_ipc_packet *);

#endif
