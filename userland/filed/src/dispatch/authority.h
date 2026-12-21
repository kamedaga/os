#pragma once
/* SPDX-License-Identifier: MIT */
#include "filed/runtime.h"
#include <errno.h>

static inline int authorize_request(filed_runtime_t *rt, const kb2_fs_request_t *r, int data_only)
{
    if (!rt->actor)
        return 0;
    if (rt->actor->retiring)
        return -EACCES;
    uint64_t required;
    kb2_fs_operation_class_t class = kb2_fs_request_policy(r, &required);
    if (class == KB2_FS_OPERATION_INVALID)
        return -EOPNOTSUPP;
    if (class == KB2_FS_OPERATION_OWNER || (data_only && class != KB2_FS_OPERATION_DATA))
        return -EPERM;
    return required & ~rt->actor->rights ? -EACCES : 0;
}

static inline int authorize(filed_runtime_t *rt, const kb2_fs_request_t *r)
{
    return authorize_request(rt, r, 0);
}
