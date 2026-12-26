/* SPDX-License-Identifier: MIT */
#pragma once
#include "lifecycle.h"
#include "net_socket_wire.h"

struct ph_net_socket_service {
    struct kobox_net_call *shared;
    struct kobox_net_call snapshot;
    struct ph_ipc_notice notice;
    uint64_t operation, generation, correlation;
    int (*request)(void *, struct kobox_net_call *, void (*)(void *), void *);
};

int ph_net_socket_service_init(struct ph_net_socket_service *, void *, uint64_t,
                               struct ph_lifecycle_service *);
int ph_net_socket_service_finish(struct ph_net_socket_service *);
