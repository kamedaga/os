#include "reader.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

static int read_image(struct ph_vfs *r, uint64_t handle, unsigned char **image, size_t *size)
{
    unsigned char stat[KB2_FILESYSTEM_STATX_SIZE];
    kb2_fs_response_t reply;
    kb2_fs_request_t query = {
        .opcode = KB2_FILESYSTEM_OP_STATX, .handle = handle, .flags = 0x1000, .mask = 0x7ff,
    };
    int error = vfs_exchange(r, query, NULL, 0, &reply, stat, sizeof stat);
    if (error) return error;
    if (reply.data_length != sizeof stat) return -EPROTO;
    uint64_t length;
    memcpy(&length, stat + KB2_FILESYSTEM_STATX_SIZE_OFFSET, sizeof length);
    if (!length || length > PTRDIFF_MAX) return -ENOEXEC;

    /* 返信を直接ELFの格納先へコピーする。短い読取りでも次の要求は実際に受けた分だけ進める。 */
    size_t overhead = KB2_FILESYSTEM_REQUEST_SIZE + KB2_FILESYSTEM_RESPONSE_SIZE;
    if (r->arena <= overhead) return -EINVAL;
    size_t limit = r->arena - overhead;
    if (limit > UINT32_MAX - KB2_FILESYSTEM_RESPONSE_SIZE)
        limit = UINT32_MAX - KB2_FILESYSTEM_RESPONSE_SIZE;
    unsigned char *bytes = malloc(length);
    if (!bytes) return -ENOMEM;
    for (size_t offset = 0; offset < length;) {
        size_t chunk = length - offset < limit ? length - offset : limit;
        kb2_fs_request_t read = {
            .opcode = KB2_FILESYSTEM_OP_PREAD, .handle = handle, .offset = offset, .length = chunk,
        };
        error = vfs_exchange(r, read, NULL, 0, &reply, bytes + offset, chunk);
        if (!error && (!reply.data_length || reply.data_length != (uint64_t)reply.result))
            error = -EIO;
        if (error) { free(bytes); return error; }
        offset += reply.data_length;
    }
    *image = bytes;
    *size = length;
    return 0;
}

static int open_root(struct ph_vfs *r, unsigned char **image, size_t *size)
{
    static const char path[] = "/sbin/root.elf";
    kb2_fs_request_t open = {
        .opcode = KB2_FILESYSTEM_OP_EXEC_OPEN, .path = {KB2_FILESYSTEM_REQUEST_SIZE, sizeof path},
    };
    kb2_fs_response_t reply;
    int error = vfs_exchange(r, open, path, sizeof path, &reply, NULL, 0);
    if (error) return error;
    kb2_fs_request_t close = {.opcode = KB2_FILESYSTEM_OP_CLOSE, .handle = reply.handle};
    error = read_image(r, reply.handle, image, size);
    int closed = vfs_exchange(r, close, NULL, 0, &reply, NULL, 0);
    return error ? error : closed;
}

int read_root_file(struct ph_vfs *reader, unsigned char **image, size_t *size)
{
    unsigned char *bytes = NULL;
    size_t length = 0;
    int error = vfs_register(reader, KB2_FILESYSTEM_RIGHT_READ | KB2_FILESYSTEM_RIGHT_EXEC |
                                      KB2_FILESYSTEM_RIGHT_STAT | KB2_FILESYSTEM_RIGHT_LOOKUP);
    if (!error) error = open_root(reader, &bytes, &length);
    if (!error) {
        /* FileD は自身の資格情報で管理クライアントを登録し直す。 */
        kb2_fs_request_t drop = {.opcode = KB2_FILESYSTEM_OP_CLIENT_UNREGISTER};
        kb2_fs_response_t reply;
        error = vfs_exchange(reader, drop, NULL, 0, &reply, NULL, 0);
    }
    if (error) {
        free(bytes);
        return error;
    }
    *image = bytes;
    *size = length;
    return 0;
}
