#pragma once
#include "descriptors.h"
#include "../../../lpr_supervisor/include/lpr_supervisor/unix.h"
#include <sys/socket.h>

void unregister_origin(uint64_t ofd);
int unix_exchange(struct unix_request, struct pacha_message *, struct unix_result *, struct ipc_inbox *);
int unix_simple(int cmd, int id, int arg);
int stage_rights(const struct msghdr *);
void receive_rights(struct msghdr *, const struct unix_result *, int flags);
