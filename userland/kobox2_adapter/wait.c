/* SPDX-License-Identifier: MIT */
#include "host.h"
#include "ipc.h"
#include <errno.h>

/* 端点の閉鎖でも起床する。最終的な切断判定は送受信側で行う。 */
long ph_poll(struct pacha_pollfd *events, size_t count, uint64_t timeout_ms)
{
    int fds[PACHA_BATCH];
    if (!count || count > PACHA_BATCH) return -EINVAL;
    unsigned read = 0, write = 0;
    for (size_t i = 0; i < count; ++i) {
        events[i].revents = 0;
        fds[i] = events[i].fd;
        if (events[i].events & PACHA_FD_EVENT_READABLE) read |= 1u << i;
        if (events[i].events & PACHA_FD_EVENT_WRITABLE) write |= 1u << i;
    }
    uint64_t deadline = timeout_ms;
    if (timeout_ms && timeout_ms != UINT64_MAX) {
        uint64_t now;
        if (ph_ipc_now(&now)) return -EIO;
        if (timeout_ms >= (UINT64_MAX - now) / 1000000) return -EOVERFLOW;
        deadline = now + timeout_ms * 1000000;
    }
    for (;;) {
        int result = ph_ipc_wait(fds, count, write, read, deadline);
        if (result < 0) return result;
        if (!result) return PACHA_SYSCALL_ERR_NOT_READY;
        long ready = 0;
        for (size_t i = 0; i < count; ++i) {
            unsigned r = (read >> i) & 1, w = (write >> i) & 1;
            int hit = count == 1 ? result : ph_ipc_wait(&fds[i], 1, w, r, 0);
            if (hit < 0) return hit;
            if (!hit) continue;
            events[i].revents = (r ? PACHA_FD_EVENT_READABLE : 0) | (w ? PACHA_FD_EVENT_WRITABLE : 0);
            ++ready;
        }
        if (ready) return ready;
        if (!deadline) return PACHA_SYSCALL_ERR_NOT_READY;
    }
}
