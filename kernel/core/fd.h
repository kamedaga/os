#ifndef PACHA_FD_H
#define PACHA_FD_H
#include "factory.h"

/* FDを保持する権限と操作の判定には公開ヘッダーと同じビットを使う。 */
#define R_DUP PACHA_R_DUP
#define R_TRANSFER PACHA_R_TRANSFER
#define R_FLAGS PACHA_R_SET_FLAGS
#define R_WAIT PACHA_R_WAIT
#define R_INSPECT PACHA_R_INSPECT
#define R_USE PACHA_R_USE
#define R_DELEGATE PACHA_R_DELEGATE
#define R_REVOKE PACHA_R_REVOKE
#define R_CONTROL PACHA_R_CONTROL
#define R_START PACHA_R_START
#define R_CONTEXT PACHA_R_CONTEXT
#define R_SCHEDULE PACHA_R_SCHEDULE
#define R_SPAWN PACHA_R_SPAWN
#define R_MAP PACHA_R_MAP
#define R_EXEC PACHA_R_EXEC
#define R_READ PACHA_R_READ
#define R_WRITE PACHA_R_WRITE
#define R_REPLY PACHA_R_REPLY
#define R_MAP_EXEC PACHA_R_MAP_EXEC
#define R_PAGER PACHA_R_PAGER
#define R_SHARE PACHA_R_SHARE
#define R_BIND PACHA_R_BIND
#define R_RECV PACHA_R_RECV
#define R_SUPPLY PACHA_R_SUPPLY
#define R_WRITEBACK PACHA_R_WRITEBACK
#define R_SEND PACHA_R_SEND
#define R_CALL PACHA_R_CALL
#define R_CONFIG PACHA_R_CONFIG
#define R_CANCEL PACHA_R_CANCEL
#define R_SIGNAL PACHA_R_SIGNAL
#define R_RESIZE PACHA_R_RESIZE
#define R_DISCARD PACHA_R_DISCARD
#define R_CLAIM PACHA_R_CLAIM
#define R_DMA PACHA_R_DMA
#define R_IRQ PACHA_R_IRQ
enum fd_flag { CLOEXEC = PACHA_CLOEXEC, NO_INHERIT = PACHA_NO_INHERIT };

struct capability {
    struct object *object;
    uint64_t rights;
};

struct fd_table;
enum { WATCH_INPUT, WATCH_OUTPUT, WATCH_CLOSURE, WATCH_LEVELS };
struct watch_list {
    struct watch *first;
    struct once_link *once;
    /* 読みと書きは別の端点が保護する。前回の選択位置と成立状態も分離する。 */
    struct watch *selected[WATCH_LEVELS];
    bool level[WATCH_LEVELS];
};
void watch_exit(struct watch_list *);
void watch_invalidate(struct fd_table *, uint32_t);
void subscription_handle(struct object *, bool);

struct fd_entry {
    struct capability cap;
    uint64_t generation;
    uint32_t flags;
};

struct fd_table {
    struct frame *backing; /* syscall経由の拡張時だけ所有する。 */
    struct object *self; /* 表の破棄まで所属Taskから借りる。 */
    uint32_t self_count;
    struct subscription *subscriptions;
    uint32_t watch_count;
    struct fd_entry *slots;
    uint32_t count;
    struct charge storage;
};

struct fd_key {
    const struct fd_table *table; /* 購読中は所属Taskを保持する。 */
    uint32_t number;
    uint64_t generation;
};

/* 拡張先には元の表と重ならない新しい領域を渡す。差分を課金し、排他を解く前に旧表を切り離す。
 * 対象Factory、FD表、対象TaskとThreadの順に排他する。
 * 参照の出力先は空にし、入力と同じ格納場所を使わない。 */
int fd_grow(struct fd_table *, struct factory *, struct fd_entry *, uint32_t count);
int fd_destroy(struct fd_table *, struct factory **last);
/* 予約は空き番号を一時的に隠す。公開前の取消では世代を消費しない。 */
int fd_reserve(struct fd_table *, uint32_t *numbers, uint32_t count);
void fd_unreserve(struct fd_table *, const uint32_t *numbers, uint32_t count);
void fd_publish(struct fd_table *, uint32_t number, struct capability *, uint32_t flags);
int fd_find(const struct fd_table *, uint32_t minimum, uint32_t *number);

/* installは成功時に所有権を受け取る。複製と転送では元の権限が残る。
 * replaceとcloseは旧参照を返す。表の排他外でcap_dropし、戻り値が非NULLなら回収を開始する。 */
uint64_t fd_allowed(uint16_t type);
int cap_create(struct object *, uint64_t rights, struct capability *out);
struct object *cap_drop(struct capability *);
int fd_install(struct fd_table *, uint32_t, struct capability *, uint32_t flags);
int fd_acquire(const struct fd_table *, uint32_t, enum object_type, uint64_t rights,
               struct object **borrow);
int fd_transfer(const struct fd_table *, uint32_t, uint64_t, struct capability *);
int fd_dup(struct fd_table *, uint32_t source, uint32_t minimum, uint64_t rights,
           uint32_t flags, uint32_t *number);
int fd_replace(struct fd_table *, uint32_t source, uint32_t dest, uint64_t rights,
               uint32_t flags, struct capability *old);
int fd_close(struct fd_table *, uint32_t, struct capability *old);
int fd_flags(struct fd_table *, uint32_t, uint32_t mask, uint32_t value);
int fd_inherit(const struct fd_table *, struct fd_table *empty,
               struct object *parent, struct object *child);
int fd_watch(const struct fd_table *, uint32_t, struct fd_key *);
bool fd_current(const struct fd_table *, struct fd_key);
#endif
