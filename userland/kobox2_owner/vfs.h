#pragma once
#include <kobox2/filesystem.h>

/* レーン単位で要求番号を管理する。要求データは呼出中だけ借用する。 */
struct ph_vfs {
    void *context;
    uint64_t generation, sequence, arena;
    int (*call)(void *, const void *, size_t, kb2_fs_response_t *, void *, size_t, size_t *);
};

int vfs_register(struct ph_vfs *, uint64_t rights);
int vfs_exchange(struct ph_vfs *, kb2_fs_request_t, const void *, size_t,
                 kb2_fs_response_t *, void *, size_t);
