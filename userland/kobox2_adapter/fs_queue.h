/* SPDX-License-Identifier: MIT */
#ifndef PACHA_KOBOX_FS_QUEUE_H
#define PACHA_KOBOX_FS_QUEUE_H

#include <pacha/abi.h>
#include "lifecycle.h"
#include "../kobox2_owner/fs_channel.h"
#include "boot/fs_service.h"
#include "boot/fs_worker.h"
#include "boot/fs_backlight.h"
#include "boot/fs_shared.h"
#include "pager_native.h"
#include "memory/reporting.h"


struct ph_fs_queue_request;
struct ph_fs_shared_export;
struct ph_fs_queue_lane {
    struct ph_fs_channel channel;
    kb2_vq_chain_t **slots;
    uint16_t *owners;
    kb2_vq_segment_t *segments;
    kb2_vq_chain_t probe; /* Owner-only transient validation, never executed. */
    struct ph_fs_queue_request *requests, *free_requests;
    size_t request_count, inflight, inventory_bytes;
    void *mapping;
    size_t mapping_bytes;
    int bound, direct;
    /* The device event index published by the last arm that found the ring
     * empty, while consumed has not moved since. That arm stays in force. */
    int armed;
    uint16_t armed_consumed;
    atomic_int retiring;
    atomic_uint ring_lock;
};

struct ph_fs_client_queue {
    struct ph_fs_client_queue *next;
    struct ph_fs_queue_lane lane;
    struct ph_fs_channel_config config;
    struct ph_ipc ipc;
    uint64_t client;
    int release_requested;
    /* FD 0も有効。監視状態と番号はwatch_lockで同時に更新する。 */
    bool watching;
    pacha_fd_t watch_fd;
    atomic_int doorbell_fault; /* Set by the helper; the owner faults the client. */
};

struct ph_fs_queue {
    struct ph_fs_channel_config config[3];
    struct ph_fs_queue_lane lanes[3];
    kb2_vq_atomic_ops_t atomics;
    struct kobox_linux_fs_workers *workers;
    struct kobox_linux_fs_service *filesystem;
    int (*shared_bind)(struct kobox_linux_fs_service *, const struct kobox_linux_fs_shared_ops *);
    struct ph_ipc backlight, next_backlight;
    int (*backlight_attach)(const char *, const struct kobox_fs_backlight_ops *);
    void (*backlight_detach)(void);
    int (*shared_close)(struct kobox_linux_fs_service *);
    struct ph_fs_shared_export *shared_exports;
    atomic_uint shared_lock;
    uint64_t next_shared;
    struct ph_lifecycle *lifecycle;
    pacha_fd_t pager_port;
    struct ph_task *pager_receiver;
    atomic_uint pager_state; /* idle, queued, stopping */
    struct ph_page_request pager_event;
    int (*shared_fault)(struct kobox_linux_fs_service *, uint64_t, uint64_t, uint64_t, uint64_t);
    struct kobox_linux_fs_worker_config worker_config;
    int (*create)(struct kobox_linux_fs_service *,
        const struct kobox_linux_fs_worker_config *, struct kobox_linux_fs_workers **);
    int (*submit)(struct kobox_linux_fs_workers *, uint64_t,
        const void *, size_t, size_t, void *);
    int (*submit_control)(struct kobox_linux_fs_workers *, const void *, size_t, size_t, void *);
    int (*serve)(struct kobox_linux_fs_workers *);
    int (*collect)(struct kobox_linux_fs_workers *, struct kobox_linux_fs_work **,
        void **, const void **, size_t *, int *);
    int (*release_work)(struct kobox_linux_fs_workers *, struct kobox_linux_fs_work *);
    int (*close)(struct kobox_linux_fs_workers *);
    int (*destroy)(struct kobox_linux_fs_workers *);
    size_t inflight, inventory_bytes, inventory_budget;
    struct ph_fs_queue_request *control_active;
    uint64_t barrier_client, barrier_target;
    unsigned int next;
    uint64_t exchange_watermark, exchange_client;
    int exchange_owner, exchange_consumed, exchange_release_requested;
    struct ph_fs_client_queue *clients, *client_cursor, *hot_client;
    uint64_t client_watermark, reply_id, reply_operation;
    unsigned prefer_client;
    int closing;
    struct ph_ipc pressure;
    int pressure_dead, pressure_pending, pressure_have_result;
    uint64_t pressure_sequence;
    struct kobox_linux_pressure_result pressure_result;
    int (*pressure_start)(int (*)(void *), void *);
    int (*pressure_submit)(uint64_t, uint64_t);
    int (*pressure_collect)(struct kobox_linux_pressure_result *);
    void (*pressure_stop)(void);
    atomic_flag watch_lock;
    uint64_t watch_epoch, wait_after;
    int wait_set;
    int control_watched, pressure_watched, use_cpu0_wait;
    uint32_t pressure_events;
    pacha_fd_t control_fd;
    struct ph_ipc cpu0_wake_tx, cpu0_wake_rx;
    /* receive_async owns this on its dedicated native receiver thread. */
    struct ph_ipc wake_tx, wake_rx;
#ifdef PH_FS_STORAGE_PROFILE
    /* Private aggregate clocks, not part of the filesystem wire schema. */
    atomic_ullong profile_rows[3][5];
#endif
};

/* Initialize fresh process-local state exactly once per capsule generation;
 * state with published mappings must be retired, never rebound/reset. */
int ph_fs_queue_init(struct ph_fs_queue *queue, void *core,
    const struct ph_fs_channel_config *data,
    const struct ph_fs_channel_config *owner,
    const kb2_vq_atomic_ops_t *atomics, struct ph_lifecycle_service *service);
/* Called after lifecycle receiver joined and Linux FS/driver quiesce. */
int ph_fs_queue_finish(struct ph_fs_queue *queue);

#endif
