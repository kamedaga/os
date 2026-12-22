#pragma once

#include "../include/lpr_supervisor/shm.h"
#include <pacha/channel.h>

typedef struct lprs_shm_attachment lprs_shm_attachment_t;

typedef struct lprs_shm_caller {
    uint32_t uid, gid;
    int32_t pid;
    int ipc_owner, admin;
    const uint32_t *groups;
    uint32_t group_count;
    lprs_shm_attachment_t **attachments;
} lprs_shm_caller_t;

void lprs_shm_dispatch(const lprs_shm_caller_t *, struct ipc_inbox *);
int lprs_shm_inherit(lprs_shm_attachment_t **child, const lprs_shm_attachment_t *parent);
void lprs_shm_release(lprs_shm_attachment_t **attachments, int32_t pid);
