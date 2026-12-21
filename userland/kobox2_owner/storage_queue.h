/* SPDX-License-Identifier: MIT */
#pragma once
#include "fs_channel.h"
#include "../kobox2_adapter/ipc.h"

/* 各レーンで同時に扱う要求は一つ。管理端点から読み取るのはこのキューの所有者だけ。 */
struct ph_storage_queue {
    struct ph_ipc *ipc;
    struct ph_ipc_packet *attachment;
    int management;
    struct ph_fs_channel channel;
    kb2_vq_chain_t **slots;
    uint16_t *owners;
    void *base;
    size_t size;
};

int ph_storage_queue_map(struct ph_storage_queue *, const struct ph_fs_channel_config *, int fd);
int ph_storage_queue_open(struct ph_storage_queue *, struct ph_ipc *, const struct ph_fs_channel_config *, int management);
int ph_storage_queue_exchange(struct ph_storage_queue *, const void *, size_t, void *, size_t, size_t *);
int ph_storage_queue_call(struct ph_storage_queue *, const void *, size_t, kb2_fs_response_t *,
                          void *, size_t, size_t *);
/* サンドボックスの終了を確認してから呼び出す。 */
int ph_storage_queue_close(struct ph_storage_queue *);
