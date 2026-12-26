#pragma once
#include "descriptors.h"
#include "../../../lpr_supervisor/include/lpr_supervisor/unix.h"
#include <sys/socket.h>

/* Linux の x86_64 UAPI。ビルド用 musl にない定義を補う。 */
#ifndef SO_PASSPIDFD
#define SO_PASSPIDFD 76
#endif
#ifndef SO_PASSRIGHTS
#define SO_PASSRIGHTS 83
#endif
#ifndef SCM_PIDFD
#define SCM_PIDFD 4
#endif

void unregister_origin(uint64_t ofd);
int unix_exchange(struct unix_request, struct pacha_message *, struct unix_result *, struct ipc_inbox *);
int unix_simple(int cmd, int id, int arg);
void unix_poll(const int32_t *ids, unsigned count, int16_t *ready);
static inline unsigned unix_mask(int ready, unsigned wanted)
{
    return ready < 0 ? POLLERR : ready & (wanted | POLLERR | POLLHUP);
}
int stage_rights(const struct msghdr *);
void receive_rights(struct msghdr *, const struct unix_result *, int flags);
