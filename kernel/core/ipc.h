#ifndef PACHA_IPC_H
#define PACHA_IPC_H
#include "execution.h"
#include "pages.h"

/* 条件確認と待機登録を同じ端点の排他内で行う。NULLなら即時に返し、
 * IPC_WAITINGを返した場合だけ呼出側がThreadの退避を引き受ける。 */
enum { IPC_WAITING = 1 };
struct ipc_wait {
    struct thread *thread;
    uint64_t deadline, now;
};

struct reply_slot {
    struct object object;
    struct endpoint *endpoint;
    struct thread *caller;
    uint64_t token;
    uint32_t reserved_fds;
};

struct ipc_slot {
    struct ipc_node async;
    struct reply_slot reply;
};

struct endpoint {
    struct object object;
    struct watch_list watches;
    struct endpoint *peer;
    struct sys_node *node; /* 対の両端から同じ回収記録を指す。 */
    struct wait_source source;
    struct wait_queue receivers, notifications, pollers;
    struct ipc_node *head, *tail, *free;
    uint64_t pending;
    uint64_t observers; /* 監視中の通信を編集区間に限定する。 */
    uint32_t capacity;
    bool closed;
    struct ipc_slot slots[];
};

/* 受信キューのロック下で読む。WRITABLE はこのキューへ送る側の条件。 */
static inline uint32_t ipc_conditions(const struct endpoint *e)
{
    if (e->closed) return PACHA_PEER_CLOSED;
    return (e->pending || e->head ? PACHA_READABLE : 0) | (e->free ? PACHA_WRITABLE : 0);
}

/* 作成時に両方向の領域と番号を確保する。受信・返信ではFD表を端点より
 * 先に保護する。返信で受け取るFDの予約と権限転送の準備は編集区間で行う。 */
int ipc_open(struct buddy *, struct factory *, struct fd_table *, uint32_t capacity,
             bool pair, uint32_t numbers[2]);
struct ipc_message ipc_words(uint64_t first, uint64_t second);
int ipc_send(struct endpoint *, struct fd_table *, const struct ipc_message *);
int ipc_call(struct endpoint *, struct thread *, const struct ipc_message *,
             struct ipc_capacity, struct ipc_result *, uint64_t deadline, uint64_t now);
int ipc_receive(struct endpoint *, struct fd_table *, struct ipc_capacity, struct ipc_result *,
                const struct ipc_wait *);
int ipc_reply(struct fd_table *, uint32_t number, const struct ipc_message *);
int ipc_reply_receive(struct endpoint *, struct fd_table *, uint32_t number,
                      const struct ipc_message *, struct ipc_capacity, struct ipc_result *,
                      const struct ipc_wait *);
int ipc_notify(struct endpoint *, uint64_t bits);
int ipc_take(struct endpoint *, uint64_t mask, uint64_t *bits, const struct ipc_wait *);
/* 取消後の未配送参照は一つずつ引き取り、端点の排他外でcap_dropする。
 * 閉鎖と回収は対の寿命を排他した上で行う。shutdownは両側を閉じる。各側でdrain後に対を一括回収する。 */
bool ipc_discard(struct thread *, struct capability *);
void ipc_shutdown(struct endpoint *);
bool ipc_drain(struct endpoint *, struct capability *);
int ipc_reap(struct buddy *, struct endpoint *);
#endif
