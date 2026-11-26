#pragma once
#include <pacha/abi.h>
#include <pacha/ipc.h>
#include "termd/ipc_protocol.h"
#define TERMD_VT_HANDLE_BIT (UINT64_C(1) << 63)
int termd_vt_dispatch(uint64_t op, void *payload, pacha_fd_t attachment,
    uint64_t *result);
void termd_vt_reap(void);
size_t termd_vt_wait_fds(pacha_fd_t *fds, size_t capacity);
int termd_vt_add_wait_sources(struct pacha_service_wait_set *set);
int termd_vt_signal_peek(uint64_t *process,uint32_t *signal);
void termd_vt_signal_ack(uint64_t process,uint32_t signal);
