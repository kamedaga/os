#pragma once
#include "session.h"

enum shm_op { LPRS_SHM_GET, LPRS_SHM_ATTACH, LPRS_SHM_DETACH,
              LPRS_SHM_STAT, LPRS_SHM_SET, LPRS_SHM_REMOVE };

typedef struct lprs_shm_stat {
    uint64_t size;
    int32_t key, cpid, lpid;
    uint32_t uid, gid, cuid, cgid, mode, nattch;
    uint32_t atime, dtime, ctime;
} lprs_shm_stat_t;

struct shm_query {
    int32_t op, operation, id_or_key;
    uint32_t flags, uid, gid, mode, reserved;
    uint64_t size;
};
struct shm_answer {
    int32_t result;
    uint32_t reserved;
    lprs_shm_stat_t stat;
};
_Static_assert(sizeof(struct shm_answer) == 64, "Unexpected shared memory reply size");
