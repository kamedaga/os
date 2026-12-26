/* SPDX-License-Identifier: MIT */
#include "backend.h"
#include "authority.h"

static int receive_view(struct ph_ipc *ipc, struct ph_ipc_packet *view)
{
    while (!view->operation) {
        int rc = ph_ipc_receive_wait(ipc, ipc->generation, view, PACHA_FOREVER);
        if (rc)
            return rc;
        if (view->operation == PH_FS_SHARED_ATTACHMENT)
            break;
        if (view->fd_count || view->correlation ||
            (view->operation != PH_FS_OWNER_NOTIFY && view->operation != PH_FS_QUEUE_NOTIFY))
            return -EPROTO;
        *view = (struct ph_ipc_packet){0};
    }
    return 0;
}

int filed_shared(filed_runtime_t *rt,
                 struct filed_file *file,
                 struct file_request q,
                 struct ipc_inbox *box)
{
    if (!rt->actor || !file->opened || !file->readable || file->executable)
        return -EBADF;
    if (q.flags > 1 || q.offset < 0 || q.offset % 4096 || !q.length || q.length % 4096)
        return -EINVAL;
    if (q.flags && !file->writable)
        return -EACCES;
    kb2_fs_request_t request = {.opcode = KB2_FILESYSTEM_OP_SHARED_FILE_VMO,
                                .handle = file->handle,
                                .client = rt->actor->id,
                                .credential_generation = rt->actor->credential_generation,
                                .flags = q.flags,
                                .offset = q.offset,
                                .length = q.length};
    int rc = authorize(rt, &request);
    if (rc)
        return rc;
    if (file_reserve_fds(PACHA_IPC_FDS + 1))
        return -EMFILE;
    struct ph_storage_queue *queue = &rt->storage->session.queue;
    kb2_fs_response_t response;
    struct ph_ipc_packet view = {0};
    queue->attachment = &view;
    rc = filed_owner_control(rt, &request, NULL, KB2_FILESYSTEM_REQUEST_SIZE, &response);
    queue->attachment = NULL;
    if (!rc) {
        rc = receive_view(queue->ipc, &view);
        uint64_t rights = PACHA_R_READ | (q.flags ? PACHA_R_WRITE : 0);
        uint64_t expected = rights | PACHA_R_INSPECT | PACHA_R_DUP | PACHA_R_TRANSFER;
        if (rc || view.correlation != request.sequence || view.value != response.handle ||
            view.fd_count != 1 || view.fds[0].rights != expected) {
            rt->storage_generation = 0;
            rc = -EPROTO;
        } else {
            struct file_response answer = {.info.size = q.length};
            if (q.op == FILE_SNAPSHOT) {
                /* EOF を含むページの残りは Linux のページキャッシュがゼロにする。
                 * その次のページから先は呼出元の匿名メモリにする。 */
                uint64_t size = response.result;
                uint64_t available = size > (uint64_t)q.offset ? size - q.offset : 0;
                if (available < q.length)
                    answer.info.size = (available + 4095) & ~UINT64_C(4095);
            }
            struct pacha_message message;
            ipc_message(&message, &answer, sizeof answer);
            ipc_attach(&message, view.fds[0].fd, rights);
            rc = ipc_reply(box, &message);
        }
    }
    if (ph_ipc_packet_release(&view))
        return -EIO;
    return rc;
}
