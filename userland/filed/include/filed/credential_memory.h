#pragma once
#include "wire.h"
#include <errno.h>
#include <string.h>

#define FILE_ID_READ (PACHA_R_READ | PACHA_R_TRANSFER)

static inline size_t credential_bytes(unsigned count)
{
    return sizeof(struct file_credentials) + sizeof(uint32_t) * count;
}

static inline size_t credential_mapping_bytes(unsigned count)
{
    return (credential_bytes(count) + 4095) & ~(size_t)4095;
}

static inline int credential_memory(unsigned count, struct file_credentials **out)
{
    if (count > FILE_GROUPS_MAX) {
        return -EINVAL;
    }

    size_t bytes = credential_mapping_bytes(count);
    struct pacha_alloc allocation = {
        {-1, 0, FILE_ID_READ | PACHA_R_WRITE},
        bytes,
    };

    int fd = pacha_sys_memory_create(allocation);
    if (fd < 0) {
        return -ENOMEM;
    }

    *out = (void *)file_map_window(fd, bytes);
    if (!*out) {
        pacha_sys_fd_close(fd);

        return -ENOMEM;
    }

    (*out)->count = count;

    return fd;
}

/* 長さは IPC 本文で確定する。可変長の入力に入っている件数から
 * 写像長やコピー長を決めると、送信元の書き換えと競合する。 */
static inline const struct file_credentials *credential_view(int fd, unsigned count)
{
    if (count > FILE_GROUPS_MAX) {
        return NULL;
    }

    return file_readonly_window(fd, credential_mapping_bytes(count));
}

static inline void credential_unmap(const struct file_credentials *ids, unsigned count)
{
    file_unmap_window((void *)ids, credential_mapping_bytes(count));
}
