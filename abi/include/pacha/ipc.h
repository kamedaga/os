#ifndef PACHA_ABI_IPC_H
#define PACHA_ABI_IPC_H
#include "base.h"
#define PACHA_IPC_BYTES 64
#define PACHA_IPC_FDS 4
enum pacha_progress { PACHA_DELIVERED = 1, PACHA_REPLIED = 2 };
struct pacha_message {
    uint8_t data[PACHA_IPC_BYTES];
    uint32_t size, count, fd[PACHA_IPC_FDS];
    uint64_t rights[PACHA_IPC_FDS];
};
struct pacha_receive { uint32_t bytes, fds; uint64_t deadline; };
struct pacha_call { struct pacha_message message; struct pacha_receive receive; };
struct pacha_reply_receive { struct pacha_call call; int32_t reply; uint32_t reserved; };
struct pacha_take { uint64_t mask, deadline; };
/* エラー時もflagsを読む。返信確定後の再試行は受信だけを行う。 */
struct pacha_delivery {
    uint64_t flags;
    struct pacha_message message;
    int32_t reply;
    uint32_t reserved;
};
#endif
