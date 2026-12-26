/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdatomic.h>
#include <stdint.h>

struct ph_gpu_query;
struct ph_ipc;
struct ph_gpu_views {
    struct ph_gpu_view *head;
    struct ph_task *receiver;
    atomic_uint lock, stopping;
    int port;
    uint64_t cookie;
};

int ph_gpu_view_publish(struct ph_gpu_query *, struct ph_ipc *);
int ph_gpu_view_retire(struct ph_gpu_views *, uint64_t id);
void ph_gpu_views_stop(struct ph_gpu_views *);
