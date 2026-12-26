/* SPDX-License-Identifier: MIT */
#pragma once
#include "../../kobox2_owner/storage_session.h"
#include "../gpu_rpc.h"

struct gpu_driver {
    struct ph_storage_session session;
    struct gpud_gpu_channel channel;
    struct gpud_gpu_rpc rpc;
    uint64_t sequence;
    void *mapping;
};

int gpu_driver_open(struct gpu_driver *driver);
int gpu_driver_close(struct gpu_driver *driver);
int gpu_session(struct gpu_driver *, uint32_t node, uint64_t *session);
