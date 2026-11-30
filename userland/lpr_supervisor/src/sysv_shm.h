#pragma once

#include "lpr_supervisor/ipc_protocol.h"
#include <pacha/abi.h>

typedef struct lprs_shm_attachment lprs_shm_attachment_t;

typedef struct lprs_shm_caller {
    uint32_t uid, gid;
    int32_t pid;
    const uint32_t *groups;
    uint32_t group_count;
    lprs_shm_attachment_t **attachments;
} lprs_shm_caller_t;

int lprs_shm_request(const lprs_shm_caller_t *caller, lprs_shm_request_t *request,
    uint64_t *result, pacha_fd_t *mapping, uint64_t *rights);
int lprs_shm_inherit(lprs_shm_attachment_t **child, const lprs_shm_attachment_t *parent);
void lprs_shm_release(lprs_shm_attachment_t **attachments, int32_t pid);
