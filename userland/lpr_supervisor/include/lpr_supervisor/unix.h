#pragma once
#include "session.h"
#include <pacha/channel.h>
#include <pachaos/start.h>

/* 本文と名前はプロセス専用の窓を使う。長さ、操作番号、FD は IPC で確定する。 */
enum unix_op {
    U_WINDOW, U_NEW, U_PAIR, U_CLOSE, U_BIND, U_CONNECT, U_LISTEN, U_ACCEPT,
    U_NAME, U_PEER, U_SHUT, U_EVENTS, U_INFO, U_PASSCRED, U_SEND, U_RECV,
    U_PUSH, U_POP, U_DISCARD, U_STAT, U_UNLINK, U_PEERSEC,
    U_OPEN_DESCRIPTION, U_CLOSE_DESCRIPTION
};
enum { UNIX_BYTES = 65536, UNIX_WINDOW = UNIX_BYTES + 4096, UNIX_RIGHTS = 253 };
enum unix_kind { UX_FILE, UX_READ, UX_WRITE, UX_EVENT, UX_MEMORY, UX_SOCKET, UX_TIMER,
                 UX_SIGNAL, UX_NULL, UX_ZERO, UX_FULL, UX_RANDOM, UX_URANDOM };
static inline int unix_tracks_description(int kind)
{
    return kind == UX_READ || kind == UX_WRITE || kind == UX_MEMORY ||
           kind == UX_EVENT || kind == UX_TIMER || kind == UX_SIGNAL;
}

static inline unsigned unix_cap_count(int kind)
{
    return kind == UX_SOCKET || kind >= UX_SIGNAL ? 1 : 2;
}
struct unix_request {
    int32_t op, cmd, id, arg;
    uint32_t length, addrlen;
    uint64_t handle, ofd;
};
struct unix_result {
    int32_t result, other, type, listening;
    uint32_t length, addrlen, count, passcred;
    int32_t pid;
    uint32_t uid, gid;
    uint64_t handle, ofd;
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
