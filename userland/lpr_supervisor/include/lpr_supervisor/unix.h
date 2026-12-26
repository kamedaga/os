#pragma once
#include "session.h"
#include <pacha/channel.h>
#include <pachaos/start.h>

/* 本文と名前はプロセス専用の窓を使う。長さ、操作番号、FD は IPC で確定する。 */
enum unix_op {
    U_WINDOW, U_NEW, U_PAIR, U_CLOSE, U_BIND, U_CONNECT, U_LISTEN, U_ACCEPT,
    U_NAME, U_PEER, U_SHUT, U_EVENTS, U_INFO, U_PASSCRED, U_SEND, U_RECV,
    U_PUSH, U_POP, U_DISCARD, U_STAT, U_UNLINK, U_PEERSEC, U_CHMOD,
    U_OPEN_DESCRIPTION, U_CLOSE_DESCRIPTION, U_PASSRIGHTS, U_PASSPIDFD, U_REUSEADDR,
    U_RCVBUF, U_TIMESTAMP, U_NETLINK, U_JOIN_GROUP, U_LEAVE_GROUP, U_RCVBUFFORCE,
    U_ATTACH_FILTER, U_DETACH_FILTER, U_SNDBUF, U_POLL
};

/* Linux sockaddr_nl。カーネルのポート 0 とユーザーのポートを区別する。 */
enum { LPRS_ROUTE = 0, LPRS_KOBJECT_UEVENT = 15 };
struct lprs_filter_insn {
    uint16_t code;
    uint8_t jt, jf;
    uint32_t k;
};
enum { LPRS_FILTER_MAX = 4096 };
struct lprs_nl_address {
    uint16_t family, pad;
    uint32_t port, groups;
};
enum { UNIX_BYTES = 65536, UNIX_WINDOW = UNIX_BYTES + 4096, UNIX_RIGHTS = 253,
       UNIX_RIGHT_CAPS = 3 };
_Static_assert(UNIX_RIGHT_CAPS <= PACHA_IPC_FDS, "socket descriptor attachment limit");
enum unix_kind {
    UX_FILE, UX_READ, UX_WRITE, UX_EVENT, UX_MEMORY, UX_SOCKET, UX_TIMER, UX_TTY,
    UX_SIGNAL, UX_NULL, UX_ZERO, UX_FULL, UX_RANDOM, UX_URANDOM, UX_NOTIFY, UX_DRM_RENDER, UX_DRM_PRIMARY, UX_DMA_BUF
};
static inline int unix_tracks_description(int kind)
{
    return kind == UX_READ || kind == UX_WRITE || kind == UX_MEMORY ||
           kind == UX_EVENT || kind == UX_TIMER || kind == UX_SIGNAL || kind == UX_TTY ||
           kind == UX_NOTIFY || kind == UX_DMA_BUF;
}

static inline unsigned unix_cap_count(int kind)
{
    /* 仮想デバイスと Supervisor 管理のソケット・signalfd は状態ページだけ。
     * PTY は状態ページに加えて最後の close を通知する端点も受け渡す。 */
    if (kind == UX_DMA_BUF) return 2;
    if (kind == UX_DRM_RENDER || kind == UX_DRM_PRIMARY) return 3;
    if (kind == UX_NOTIFY) return 3; /* 状態ページ、待機 Event、監視一覧とキュー */
    return kind == UX_SOCKET || kind == UX_SIGNAL || kind >= UX_NULL ? 1 : 2;
}

/* U_POLL は既存の IPC 一往復に収まる範囲で状態だけを照会する。
 * ID は正の値。8 件に満たないときは 0 で終端する。 */
enum { UNIX_POLL_MAX = 8 };
struct unix_request {
    int32_t op, cmd;
    union {
        struct {
            int32_t id, arg;
            uint32_t length, addrlen;
            uint64_t handle, ofd;
        };
        int32_t poll_ids[UNIX_POLL_MAX];
    };
};
struct unix_result {
    int32_t result;
    union { int32_t other; uint32_t groups; }; /* U_INFO returns the netlink group mask. */
    int32_t type, listening;
    uint32_t length, addrlen;
    union { uint32_t count, sndbuf; }; /* U_RECV rights count or U_INFO send buffer. */
    uint8_t passcred, passrights, passpidfd, reuseaddr;
    uint32_t rcvbuf;
    int32_t pid;
    uint32_t uid, gid;
    union {
        struct { uint64_t handle, ofd; };  /* U_POP */
        struct { int64_t seconds; int32_t usec, timestamp; }; /* U_INFO, U_RECV */
        int16_t revents[UNIX_POLL_MAX]; /* U_POLL、失敗は該当要素のみ POLLERR */
    };
};
_Static_assert(sizeof(struct unix_result) <= 64, "UNIX reply exceeds IPC payload");
struct unix_window {
    unsigned char address[108];
    unsigned char data[UNIX_BYTES];
};

static inline void *unix_map(int fd, size_t size)
{
    unsigned rw = PACHA_VM_READ | PACHA_VM_WRITE;
    struct pacha_mapping map = {.source = fd, .address = 0x60000000, .bytes = size,
        .protection = rw, .ceiling = rw, .placement = PACHA_HINT};
    struct pacha_value address;
    if (pacha_sys_memory_map(PACHA_LIBC_SELF, (struct pacha_list){(uintptr_t)&map, 1}, &address, 1))
        return NULL;
    return (void *)address.value;
}
static inline void unix_unmap(void *p)
{
    if (p) pacha_sys_memory_unmap(PACHA_LIBC_SELF, (struct pacha_range){(uintptr_t)p, UNIX_WINDOW});
}
