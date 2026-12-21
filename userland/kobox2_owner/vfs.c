#include "vfs.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* 要求を送信前に複製し、返信の世代・要求番号と実際のデータ長を照合する。 */
int vfs_exchange(struct ph_vfs *r, kb2_fs_request_t request,
                    const void *tail, size_t tail_size, kb2_fs_response_t *reply,
                    void *data, size_t capacity)
{
    unsigned char wire[KB2_FILESYSTEM_REQUEST_SIZE + 16384];
    if (tail_size > sizeof wire - KB2_FILESYSTEM_REQUEST_SIZE) return -E2BIG;
    if (r->sequence == UINT64_MAX) return -EOVERFLOW;
    request.generation = r->generation;
    request.sequence = ++r->sequence;
    if (request.opcode != KB2_FILESYSTEM_OP_HELLO) {
        request.client = 1;
        request.credential_generation = 1;
    }
    size_t size = KB2_FILESYSTEM_REQUEST_SIZE + tail_size;
    int error = kb2_fs_request_encode(wire, KB2_FILESYSTEM_REQUEST_SIZE, size, &request);
    if (error) return error;
    if (tail_size) memcpy(wire + KB2_FILESYSTEM_REQUEST_SIZE, tail, tail_size);

    size_t used = 0;
    error = r->call(r->context, wire, size, reply, data, capacity, &used);
    if (error) return error;
    if (!kb2_fs_response_matches(reply, &request) || reply->data_length > capacity ||
        used != KB2_FILESYSTEM_RESPONSE_SIZE + reply->data_length)
        return -EPROTO;
    if (reply->result < -4095) return -EPROTO;
    return reply->result < 0 ? (int)reply->result : 0;
}

int vfs_register(struct ph_vfs *r, uint64_t rights)
{
    kb2_fs_response_t reply;
    kb2_fs_request_t hello = {.opcode = KB2_FILESYSTEM_OP_HELLO};
    int error = vfs_exchange(r, hello, NULL, 0, &reply, NULL, 0);
    if (error) return error;
    unsigned char bytes[KB2_FILESYSTEM_CREDENTIALS_SIZE] = {0};
    kb2_fs_credentials_t credentials = {.umask = 0022};
    error = kb2_fs_credentials_encode(bytes, sizeof bytes, &credentials);
    if (error) return error;
    kb2_fs_request_t request = {
        .opcode = KB2_FILESYSTEM_OP_CLIENT_REGISTER,
        .capabilities = rights,
        .data = {KB2_FILESYSTEM_REQUEST_SIZE, sizeof bytes},
    };
    return vfs_exchange(r, request, bytes, sizeof bytes, &reply, NULL, 0);
}
