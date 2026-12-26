/* SPDX-License-Identifier: MIT */
#pragma once
#include "storage_package.h"
#include "storage_queue.h"
#include "../kobox2_adapter/sandbox_config.h"
#include <pacha/capsule.h>

struct ph_storage_session {
    struct capsule_task child;
    struct ph_ipc ipc;
    struct ph_storage_queue queue, data;
    int ready, bootstrap;
    struct ph_fs_channel_config temporary;
};

#define PH_STORAGE_SESSION_INIT { .child = CAPSULE_TASK_INIT }

/* 設定とELFは起動時だけ借りる。途中で失敗してもstopで子の終了を確認する。 */
int ph_driver_start(struct ph_storage_session *, const struct ph_storage_package *,
                    const struct ph_sandbox_config *, const char *name);
int ph_storage_start(struct ph_storage_session *, const struct ph_storage_package *,
                     const struct ph_sandbox_config *);
int ph_storage_boot_call(void *, const void *, size_t, kb2_fs_response_t *, void *, size_t, size_t *);
int ph_storage_stop(struct ph_storage_session *);
