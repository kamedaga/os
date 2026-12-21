/* SPDX-License-Identifier: MIT */
#pragma once
#include "ipc.h"
#include <errno.h>
#include <pacha/pressure.h>

static inline int ph_pressure_ack(int fd, uint64_t sequence, const struct kobox_linux_pressure_result *r)
{
    uint64_t words[] = {pacha_pressure_tag(sequence, PACHA_PRESSURE_ACK),
                        r->requested_pages, r->linux_freed_pages, r->reported_ok_pages};
    return ph_ipc_words(fd, words, NULL, 0);
}

static inline int ph_pressure_request(int fd, uint64_t *sequence, int (*submit)(uint64_t, uint64_t))
{
    uint64_t words[4];
    int rc = ph_ipc_words(fd, NULL, words, 0);
    if (rc) return rc;
    uint64_t next = words[0] >> 16;
    if ((words[0] & 0xffff) != PACHA_PRESSURE_REQUEST || next <= *sequence ||
        !words[1] || words[1] > PACHA_PRESSURE_MAX_PAGES || words[3]) return -EPROTO;
    /* Linuxのktimeとホストの単調時計は原点が異なるので残り時間で渡す。 */
    uint64_t now;
    if (ph_ipc_now(&now)) return -EIO;
    if (now >= words[2]) return -ETIMEDOUT;
    uint64_t budget = words[2] - now;
    if (budget > UINT64_C(100000000)) budget = UINT64_C(100000000);
    rc = submit(words[1], budget);
    if (!rc) *sequence = next;
    return rc == -EAGAIN ? -EBUSY : rc;
}
