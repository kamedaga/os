#ifndef PACHA_IO_H
#define PACHA_IO_H
#include "execution.h"
#include "pages.h"

struct io_port {
    struct object object;
    struct watch_list watches;
    struct io_stream *stream;
};
struct timer_setting {
    uint64_t first, period;
};
struct io_stream {
    struct io_port read, write;
    struct sys_node *node;
    struct wait_source source;
    struct wait_queue readers, writers;
    bool read_closed, write_closed, semaphore;
    uint32_t capacity, head, used;
    uint64_t observers; /* 監視の解除まで、閉じた両端の格納領域を残す。 */
    uint64_t counter;
    uint64_t epoch_ns;
    struct timer_setting setting;
    struct timer_queue *queue;
    struct io_stream *next;
    unsigned char data[];
};
/* wait.once と永続購読は、ストリームの排他下で同じ状態を判定する。
 * 書き手の終了後もバッファを読み切るまでは両方の条件が成立する。 */
static inline uint32_t io_conditions(const struct io_port *p)
{
    const struct io_stream *s = p->stream;
    if (p->object.type == OBJ_PIPE_READ)
        return (s->used ? PACHA_READABLE : 0) | (s->write_closed ? PACHA_PEER_CLOSED : 0);
    if (p->object.type == OBJ_PIPE_WRITE) {
        if (s->read_closed) return PACHA_PEER_CLOSED;
        return s->used < s->capacity ? PACHA_WRITABLE : 0;
    }
    uint32_t bits = s->counter ? PACHA_READABLE : 0;
    if (p->object.type == OBJ_EVENT && s->counter < UINT64_MAX - 1)
        bits |= PACHA_WRITABLE;
    return bits;
}

struct io_vec {
    unsigned char *data;
    size_t size;
};

/* 初期参照はFDへ渡す。入口でREAD/WRITEと全ベクタの範囲を確認し、
 * 転送中は固定する。空のPipeの読取りは書込み端が閉じていれば0バイト成功。 */
int io_pipe(struct buddy *, struct factory *, struct fd_table *, uint32_t size, uint32_t fd[2]);
int io_event(struct buddy *, struct factory *, struct fd_table *, uint64_t initial, uint32_t mode, uint32_t *fd);
int io_timer(struct buddy *, struct factory *, struct fd_table *, struct timer_queue *, uint32_t *fd);
int io_transfer(struct io_port *, bool write, const struct io_vec *, uint32_t count, size_t *bytes);
int io_wait(struct io_port *, struct thread *, bool write, uint64_t deadline, uint64_t now);
/* 編集区間で所有CPUの実行キューと期限列を保護し、次にストリームを取る。
 * 時刻は共通の単調時計。NULLは照会のみ。kickは送信先の記録に限る。 */
int io_arm(struct io_port *, const struct timer_setting *, struct timer_setting *old);
struct io_stream *io_expire(struct timer_queue *, uint64_t now);
/* 最終参照の返却後に端ごとに閉じる。両端と待機者が離れたら一度だけ回収する。 */
int io_close(struct io_port *);
int io_reap(struct buddy *, struct io_stream *);
#endif
