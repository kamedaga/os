#ifndef PACHA_CHANNEL_H
#define PACHA_CHANNEL_H
#include "fd.h"
#include "lock.h"

struct thread;
struct endpoint;
struct reply_slot;
struct futex;

struct wait_queue {
    struct thread *first, *last;
};

/* Blockedの起床は通知元→Thread→CPUの順に保護し、IPIだけを解放後に送る。
 * 退避中は元CPUが起床を引き受ける。readyは通知関数のない実行環境用。 */
struct wait_source {
    struct object *publisher;
    struct klock lock;
    struct wait_queue ready;
    uint32_t attached;
};
struct wait_link {
    struct wait_source *source;
    struct wait_queue *queue;
    struct thread *prev, *next;
    uint64_t mask;
};

#define IPC_BYTES 64
#define IPC_FDS 4
enum ipc_flag { IPC_DELIVERED = 1, IPC_REPLIED = 2 };

struct ipc_message {
    unsigned char data[IPC_BYTES];
    uint32_t size, count;
    uint32_t fd[IPC_FDS];
    uint64_t rights[IPC_FDS];
};
struct ipc_capacity {
    uint32_t bytes, fds;
};
struct ipc_result {
    uint64_t flags;
    struct ipc_message message;
    int32_t reply_fd;
};

/* 配送前はキューが参照を所有する。配送時に一括して受信表へ移す。 */
struct ipc_node {
    struct ipc_node *next, *prev;
    struct thread *caller;
    unsigned char data[IPC_BYTES];
    struct capability caps[IPC_FDS];
    uint32_t size, count;
};

struct ipc_call {
    struct ipc_node request;
    struct endpoint *endpoint;
    struct reply_slot *reply;
    struct ipc_result *result;
    struct ipc_capacity capacity;
    uint32_t reserved[IPC_FDS];
    uint64_t token;
};

struct thread *source_ready(struct wait_source *);
#endif
