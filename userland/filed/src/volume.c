/* SPDX-License-Identifier: MIT */
#include "filed/volume.h"
#include "filed/storage_owner.h"
#include "dispatch/backend.h"
#include "../../kobox2_owner/handoff.h"
#include <errno.h>
#include <stdlib.h>

int filed_runtime_bootstrap(filed_runtime_t *rt, char **argv)
{
    (void)argv;
    struct pacha_fd_info task;
    int mounted = !pacha_sys_fd_inspect(PH_MOUNT_TASK, &task) && task.type == PACHA_TASK;
    rt->client_endpoint_fd = 7;
    rt->storage = malloc(sizeof *rt->storage);
    if (!rt->storage)
        return -ENOMEM;
    rt->storage->session = (struct ph_storage_session)PH_STORAGE_SESSION_INIT;
    if (mounted) {
        /* kobox2 は登録解除後も ID の再利用を認めない。起動用の 1 を飛ばす。 */
        rt->owner_client = rt->client_sequence = 2;
        rt->storage->session.child.task = PH_MOUNT_TASK;
    }
    return 0;
}

/* スナップショットの作業領域は応答を検査するまで FileD が専有する。
 * 大きな転送ではデバイスの読込み中に書込み fault を済ませる。短い応答や
 * 失敗でも領域の内容が変わらないよう、各ページの値をそのまま書き戻す。 */
static void prepare_snapshot(const kb2_fs_request_t *request, void *data, size_t bytes)
{
    if (request->mode != KB2_FILESYSTEM_SNAPSHOT_QUERY || bytes < 64 * 1024)
        return;
    /* 独立した load と store では読取りと書込みの両方で fault する。 */
    unsigned char *dst = data;
    for (size_t i = 0; i < bytes; i += 4096)
        __asm__ volatile("orb $0, %0" : "+m"(dst[i]) : : "cc");
}

int filed_volume_start(filed_runtime_t *rt)
{
    struct ph_vfs control, data;
    int rc = ph_volume_start(&rt->storage->session, &control, &data);
    if (rc)
        return rc;
    /* キューの転送単位と、検査済みコードを保持する予算は別に決める。 */
    struct pacha_system_info info;
    if (!pacha_sys_system_info(&info))
        rt->snapshots.limit = info.pages * info.page_bytes / 8;
    rt->storage->last_lane = rt->storage->session.queue.channel.config.channel_id;
    rt->storage_generation = control.generation;
    rt->bootstrap.queue_arena_bytes = data.arena;
    rt->storage->session.data.channel.prepare_read = prepare_snapshot;
    return 0;
}

int filed_storage_owner_destroy(struct filed_storage_owner *owner)
{
    int rc = ph_storage_stop(&owner->session);
    if (!rc)
        free(owner);
    return rc;
}

/* PREAD、STATX、CLOSEは両方の名前空間に存在する。経路をopcodeから推測しない。 */
int filed_storage_owner_call(struct filed_storage_owner *o,
                             const uint8_t *request,
                             size_t size,
                             uint8_t *reply,
                             size_t capacity,
                             size_t *used)
{
    return ph_storage_queue_exchange(&o->session.data, request, size, reply, capacity, used);
}

int filed_storage_owner_control_call(struct filed_storage_owner *o,
                                     const uint8_t *request,
                                     size_t size,
                                     uint8_t *reply,
                                     size_t capacity,
                                     size_t *used)
{
    return ph_storage_queue_exchange(&o->session.queue, request, size, reply, capacity, used);
}

int filed_storage_owner_call_split(struct filed_storage_owner *o,
                                   const uint8_t *request,
                                   size_t size,
                                   kb2_fs_response_t *reply,
                                   void *data,
                                   size_t capacity,
                                   size_t *used)
{
    return ph_storage_queue_call(&o->session.data, request, size, reply, data, capacity, used);
}

int filed_storage_owner_control_call_split(struct filed_storage_owner *o,
                                           const uint8_t *request,
                                           size_t size,
                                           kb2_fs_response_t *reply,
                                           void *data,
                                           size_t capacity,
                                           size_t *used)
{
    return ph_storage_queue_call(&o->session.queue, request, size, reply, data, capacity, used);
}
