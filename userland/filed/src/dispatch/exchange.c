/* SPDX-License-Identifier: MIT */
#include "authority.h"
#include "files.h"
#include <stdlib.h>
#include <string.h>

/* 管理端からの資格情報変更と、登録済み端点からの通常操作を分ける。
 * 送信者が指定したクライアント番号や世代を通常操作に引き継がない。 */
static int exchange(filed_runtime_t *rt, unsigned char *wire, size_t size)
{
    kb2_fs_request_t request;
    if (kb2_fs_request_decode(wire, size, size, &request) ||
        kb2_fs_request_validate_paths(wire, size, &request))
        return -EINVAL;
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

int filed_exchange(filed_runtime_t *rt, unsigned char *window, size_t size)
{
    if (size < KB2_FILESYSTEM_REQUEST_SIZE || size > FILE_WINDOW)
        return -EINVAL;
    /* 検査中に共有領域が更新されても、検査した要求だけをストレージへ送る。 */
    unsigned char *wire = malloc(FILE_WINDOW);
    if (!wire)
        return -ENOMEM;
    memcpy(wire, window, size);
    int rc = exchange(rt, wire, size);
    if (rc > 0)
        memcpy(window, wire, rc);
    free(wire);
    return rc;
}
