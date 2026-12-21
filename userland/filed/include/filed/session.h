#pragma once
#include "client.h"
#include <kobox2/filesystem.h>
#include <errno.h>
#include <string.h>

/* 一つのセッションでは前の返信を読み終えてから次の要求を送る。
 * span の位置はヘッダ先頭から指定する。返信データは次の要求まで有効。 */
static inline int file_exchange(struct open_file *session,
                                const kb2_fs_request_t *request,
                                const void *tail,
                                size_t length,
                                kb2_fs_response_t *reply)
{
    if (length > FILE_WINDOW - KB2_FILESYSTEM_REQUEST_SIZE || (length && !tail))
        return -EINVAL;
    size_t bytes = KB2_FILESYSTEM_REQUEST_SIZE + length;
    if (kb2_fs_request_encode(session->window, KB2_FILESYSTEM_REQUEST_SIZE, bytes, request))
        return -EINVAL;
    if (length)
        memcpy(session->window + KB2_FILESYSTEM_REQUEST_SIZE, tail, length);
    long used =
        file_call(session, (struct file_request){.op = FILE_EXCHANGE, .length = bytes}, NULL);
    if (used < 0)
        return used;
    if (used > FILE_WINDOW || kb2_fs_response_decode(session->window, used, reply) ||
        !kb2_fs_response_matches(reply, request))
        return -EPROTO;
    return 0;
}
