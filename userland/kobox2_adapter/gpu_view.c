/* SPDX-License-Identifier: MIT */
#include "gpu_query.h"
#include "boot.h"
#include "gpu_queue_message.h"
#include "pager_native.h"
#include "arena_prefault.h"
#include <errno.h>
#include <string.h>

/* Linuxが保持するGEMページだけを共有する。再利用可能なmapping_idと
 * 古いfaultが持つcookieは別にし、解除後の要求を新しい資源へ向けない。 */
struct ph_gpu_view {
    struct ph_gpu_view *next;
    uint64_t id, cookie;
    int fd;
    size_t count;
    uint64_t pages[];
};

static uint64_t lock_views(struct ph_gpu_views *views)
{
    uint64_t mask;
    PH_OK(ph_notifications_save(&mask));
    ph_lock(&views->lock);
    return mask;
}

static void unlock_views(struct ph_gpu_views *views, uint64_t mask)
{
    ph_unlock(&views->lock);
    PH_OK(ph_notifications_restore(mask));
}

static void *receive(void *context)
{
    struct ph_gpu_views *views = context;
    while (!atomic_load(&views->stopping)) {
        struct ph_page_request request;
        int rc = ph_pager_receive(views->port, &request);
        if (rc == -EAGAIN) continue;
        PH_OK(rc);
        size_t index = request.offset / PH_PAGE_SIZE;
        uint64_t mask = lock_views(views);
        rc = -ESTALE;
        for (struct ph_gpu_view *v = views->head; v; v = v->next) {
            if (v->cookie != request.cookie || index >= v->count) continue;
            rc = ph_pager_supply(views->port, request.id, ph_core.ram_fd, v->pages[index]);
            break;
        }
        unlock_views(views, mask);
        if (rc && rc != -ECANCELED) {
            ph_boot_log_gpu_map_failure(6, rc, request.cookie, request.offset);
            rc = ph_pager_fail(views->port, request.id, rc);
            if (rc != -ECANCELED) PH_OK(rc);
        }
    }
    return NULL;
}

static int start(struct ph_gpu_views *views)
{
    if (views->receiver) return 0;
    int port = ph_pager_open();
    if (port < 0) return port;
    views->port = port;
    views->receiver = ph_thread_create(receive, views);
    if (views->receiver) return 0;
    PH_OK(ph_pager_close(port));
    return -ENOMEM;
}

/* DRMがページの所有権を返す前に、転送済みFDの別名も無効にする。 */
int ph_gpu_view_retire(struct ph_gpu_views *views, uint64_t id)
{
    uint64_t mask = lock_views(views);
    struct ph_gpu_view **link = &views->head;
    while (*link && (*link)->id != id) link = &(*link)->next;
    struct ph_gpu_view *v = *link;
    int rc = v ? ph_view_retire(views->port, v->fd, 1) : -ESTALE;
    if (!rc) *link = v->next;
    unlock_views(views, mask);
    if (!rc) ph_free(v, sizeof *v + v->count * sizeof *v->pages);
    return rc;
}

void ph_gpu_views_stop(struct ph_gpu_views *views)
{
    if (!views->receiver) return;
    atomic_store(&views->stopping, 1);
    PH_OK(ph_thread_join(views->receiver));
    while (views->head) PH_OK(ph_gpu_view_retire(views, views->head->id));
    PH_OK(ph_pager_close(views->port));
    views->receiver = NULL;
}

int ph_gpu_view_publish(struct ph_gpu_query *query, struct ph_ipc *ipc)
{
    struct ph_gpu_views *views = &query->views;
    const struct kobox_drm_query_result *r = &query->result;
    size_t count = r->mapping_page_count;
    if (r->mapping_backing_kind != KOBOX_DRM_BACKING_RAM ||
        r->mapping_cache_policy != KOBOX_DRM_CACHE_WB) return -EOPNOTSUPP;
    if (!count || count > query->aux_size / sizeof(uint64_t) ||
        ph_arena_prefault(ph_core.direct, ph_core.ram_size, query->aux, count, false))
        return -EPROTO;
    if (views->cookie == UINT64_MAX) return -EOVERFLOW;
    uint64_t rights = PACHA_R_INSPECT | PACHA_R_DUP | PACHA_R_TRANSFER;
    if (r->mapping_rights & KB2_GPU_SPAN_RIGHT_READ) rights |= PACHA_R_READ;
    if (r->mapping_rights & KB2_GPU_SPAN_RIGHT_WRITE) rights |= PACHA_R_WRITE;
    int rc = start(views);
    if (rc) return rc;
    size_t bytes = sizeof(struct ph_gpu_view) + count * sizeof(uint64_t);
    struct ph_gpu_view *v = ph_alloc(bytes);
    if (!v) return -ENOMEM;
    int fd = ph_view_create(views->port, ++views->cookie, count, rights);
    if (fd < 0) {
        ph_free(v, bytes);
        return fd;
    }
    *v = (struct ph_gpu_view){.id = r->mapping_id, .cookie = views->cookie,
                              .fd = fd, .count = count};
    memcpy(v->pages, query->aux, count * sizeof(uint64_t));
    uint64_t mask = lock_views(views);
    v->next = views->head;
    views->head = v;
    unlock_views(views, mask);
    struct ph_ipc_packet packet = {
        .operation = r->attachment_class == KB2_GPU_ATTACHMENT_MEMORY ?
            PH_GPU_MAPPING_ATTACHMENT : PH_GPU_DMA_BUF_ATTACHMENT,
        .generation = query->generation, .correlation = query->correlation,
        .value = v->id, .fd_count = 1, .fds = {{.fd = fd, .rights = rights}},
    };
    rc = ph_ipc_send(ipc, &packet);
    if (rc) PH_OK(ph_gpu_view_retire(views, v->id));
    return rc;
}
