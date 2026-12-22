/* SPDX-License-Identifier: MIT */
#include "authority.h"
#include "files.h"
#include <stdlib.h>
#include <string.h>

/* 資格情報を変更する前に開いた端点では、そのファイル自身への操作だけを
 * 許す。旧資格情報でのパス探索や、別ハンドルの指定は受け付けない。 */
static bool bound_operation(const struct filed_file *file, const kb2_fs_request_t *r)
{
    if (file->executable || r->handle != file->handle || r->second_handle) return false;
    switch (r->opcode) {
    case KB2_FILESYSTEM_OP_READ: case KB2_FILESYSTEM_OP_WRITE:
    case KB2_FILESYSTEM_OP_PREAD: case KB2_FILESYSTEM_OP_PWRITE:
    case KB2_FILESYSTEM_OP_LSEEK: case KB2_FILESYSTEM_OP_FCNTL:
    case KB2_FILESYSTEM_OP_FSYNC: case KB2_FILESYSTEM_OP_FTRUNCATE:
    case KB2_FILESYSTEM_OP_FLOCK: case KB2_FILESYSTEM_OP_FALLOCATE:
    case KB2_FILESYSTEM_OP_SYNCFS: case KB2_FILESYSTEM_OP_STATFS:
    case KB2_FILESYSTEM_OP_GETDENTS64:
        return true;
    default: return false;
    }
}

/* 管理端からの資格情報変更と、登録済み端点からの通常操作を分ける。
 * 送信者が指定したクライアント番号や世代を通常操作に引き継がない。 */
static int exchange(filed_runtime_t *rt, unsigned char *wire, size_t size, struct filed_file *file)
{
    kb2_fs_request_t request;
    if (kb2_fs_request_decode(wire, size, size, &request) ||
        kb2_fs_request_validate_paths(wire, size, &request))
        return -EINVAL;
    if (file->opened && !bound_operation(file, &request)) return -EPERM;
    kb2_fs_response_t reply = {
        .opcode = request.opcode, .generation = request.generation, .sequence = request.sequence};
    if (request.opcode == KB2_FILESYSTEM_OP_CLIENT_CREDENTIALS) {
        int rc = filed_client_credentials(rt, &request, wire, size);
        if (rc)
            return rc;
    } else {
        if (!rt->actor)
            return -EPERM;
        int rc = authorize_request(rt, &request, 1);
        if (rc)
            return rc;
        request.capabilities = 0;
        request.groups = (kb2_fs_span_t){0};
        uint64_t generation = request.generation, sequence = request.sequence;
        rc = filed_storage_request(rt,
                                   &request,
                                   wire + KB2_FILESYSTEM_REQUEST_SIZE,
                                   size - KB2_FILESYSTEM_REQUEST_SIZE,
                                   &reply,
                                   wire + KB2_FILESYSTEM_RESPONSE_SIZE,
                                   FILE_WINDOW - KB2_FILESYSTEM_RESPONSE_SIZE);
        if (rc)
            return rc;
        reply.generation = generation;
        reply.sequence = sequence;
    }
    if (kb2_fs_response_encode(wire, FILE_WINDOW, &reply))
        return -EPROTO;
    return KB2_FILESYSTEM_RESPONSE_SIZE + reply.data_length;
}

int filed_exchange(filed_runtime_t *rt, struct filed_file *file, size_t size)
{
    if (size < KB2_FILESYSTEM_REQUEST_SIZE || size > FILE_WINDOW)
        return -EINVAL;
    /* 検査中に共有領域が更新されても、検査した要求だけをストレージへ送る。 */
    unsigned char *wire = malloc(FILE_WINDOW);
    if (!wire)
        return -ENOMEM;
    memcpy(wire, file->window, size);
    int rc = exchange(rt, wire, size, file);
    if (rc > 0)
        memcpy(file->window, wire, rc);
    free(wire);
    return rc;
}
