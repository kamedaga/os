// SPDX-License-Identifier: MIT
#include "sysv_shm.h"

#include <errno.h>
#include <limits.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>

enum {
    SHM_SEGMENT_LIMIT = 4096,
    SHM_PAGE_SIZE = 4096,
    SHM_IPC_CREATE = 01000,
    SHM_IPC_EXCL = 02000,
    SHM_IPC_MODE = 0777,
    SHM_REMOVED = 01000,
    SHM_READONLY = 010000,
    SHM_NORESERVE = 010000,
};

typedef struct lprs_shm_segment {
    struct lprs_shm_segment *next;
    lprs_shm_stat_t stat;
    int32_t id;
    int memory;
    unsigned removed;
} lprs_shm_segment_t;

struct lprs_shm_attachment {
    lprs_shm_attachment_t *next;
    lprs_shm_segment_t *segment;
    uint64_t count;
};

/* Supervisor のイベントループだけが表を更新する。IPC_RMID ではキーだけを
 * 解放し、fork で継承した分も含む最後の detach まで Memory を保持する。 */
static lprs_shm_segment_t *segments;
static unsigned segment_count;
static uint32_t next_id = 1;

static uint64_t now_seconds(void)
{
    struct timespec now;
    return clock_gettime(CLOCK_REALTIME, &now) == 0 ? (uint64_t)now.tv_sec : 0;
}

static lprs_shm_segment_t *find_id(int32_t id)
{
    for (lprs_shm_segment_t *s = segments; s; s = s->next)
        if (s->id == id) return s;
    return NULL;
}

static int caller_in_group(const lprs_shm_caller_t *caller, uint32_t group)
{
    if (caller->gid == group) return 1;
    for (uint32_t i = 0; i < caller->group_count; ++i)
        if (caller->groups[i] == group) return 1;
    return 0;
}

static int caller_access(const lprs_shm_caller_t *caller, const lprs_shm_stat_t *stat,
    unsigned access)
{
    if (caller->ipc_owner) return 1;
    unsigned shift = 0;
    if (caller->uid == stat->uid || caller->uid == stat->cuid)
        shift = 6;
    else if (caller_in_group(caller, stat->gid) || caller_in_group(caller, stat->cgid))
        shift = 3;
    return ((stat->mode >> shift) & access) == access;
}

static int caller_owns(const lprs_shm_caller_t *caller, const lprs_shm_stat_t *stat)
{
    return caller->admin || caller->uid == stat->uid || caller->uid == stat->cuid;
}

static void retire_if_unused(lprs_shm_segment_t *segment)
{
    if (!segment->removed || segment->stat.nattch) return;
    lprs_shm_segment_t **link = &segments;
    while (*link != segment) link = &(*link)->next;
    *link = segment->next;
    (void)pacha_sys_fd_close(segment->memory);
    free(segment);
    --segment_count;
}

static uint64_t page_length(uint64_t bytes)
{
    return (bytes + SHM_PAGE_SIZE - 1) & ~(uint64_t)(SHM_PAGE_SIZE - 1);
}

static int get_segment(const lprs_shm_caller_t *caller, const struct shm_query *request,
    uint64_t *result)
{
    const int32_t key = request->id_or_key;
    const uint32_t flags = request->flags;
    if (flags & ~(SHM_IPC_MODE | SHM_IPC_CREATE | SHM_IPC_EXCL | SHM_NORESERVE))
        return -EINVAL;
    if (key) {
        for (const lprs_shm_segment_t *s = segments; s; s = s->next) {
            if (s->removed || s->stat.key != key) continue;
            if ((flags & (SHM_IPC_CREATE | SHM_IPC_EXCL)) == (SHM_IPC_CREATE | SHM_IPC_EXCL))
                return -EEXIST;
            if (!caller_access(caller, &s->stat, (flags | flags >> 3 | flags >> 6) & 7u))
                return -EACCES;
            if (request->size > s->stat.size) return -EINVAL;
            *result = (uint64_t)s->id;
            return 0;
        }
        if (!(flags & SHM_IPC_CREATE)) return -ENOENT;
    }
    if (!request->size || request->size > INT64_MAX - SHM_PAGE_SIZE) return -EINVAL;
    if (segment_count == SHM_SEGMENT_LIMIT || next_id > INT32_MAX) return -ENOSPC;
    lprs_shm_segment_t *s = calloc(1, sizeof(*s));
    if (!s) return -ENOMEM;
    unsigned access = PACHA_R_READ | PACHA_R_WRITE | PACHA_R_TRANSFER;
    struct pacha_alloc alloc = {{LPRS_FACTORY, 0, access}, page_length(request->size)};
    s->memory = pacha_sys_memory_create(alloc);
    if (s->memory < 0) {
        free(s);
        return -ENOMEM;
    }
    s->id = (int32_t)next_id++;
    s->stat = (lprs_shm_stat_t){
        .key = key, .uid = caller->uid, .gid = caller->gid,
        .cuid = caller->uid, .cgid = caller->gid, .mode = flags & SHM_IPC_MODE,
        .size = request->size, .ctime = now_seconds(), .cpid = caller->pid,
    };
    s->next = segments;
    segments = s;
    ++segment_count;
    *result = (uint64_t)s->id;
    return 0;
}

static int attach_segment(const lprs_shm_caller_t *caller, lprs_shm_segment_t *segment,
    unsigned flags, uint64_t *result, int *mapping, uint64_t *rights)
{
    if (flags & ~SHM_READONLY) return -EINVAL;
    const int writable = !(flags & SHM_READONLY);
    if (!caller_access(caller, &segment->stat, writable ? 6u : 4u)) return -EACCES;
    lprs_shm_attachment_t **link = caller->attachments;
    while (*link && (*link)->segment != segment) link = &(*link)->next;
    if (!*link) {
        *link = calloc(1, sizeof(**link));
        if (!*link) return -ENOMEM;
        (*link)->segment = segment;
    }
    ++(*link)->count;
    ++segment->stat.nattch;
    segment->stat.atime = now_seconds();
    segment->stat.lpid = caller->pid;
    *result = page_length(segment->stat.size);
    *mapping = segment->memory;
    *rights = PACHA_R_READ | (writable ? PACHA_R_WRITE : 0);
    return 0;
}

static void drop_attachment(lprs_shm_attachment_t **link, uint64_t count, int32_t pid)
{
    lprs_shm_attachment_t *attachment = *link;
    lprs_shm_segment_t *segment = attachment->segment;
    attachment->count -= count;
    segment->stat.nattch -= count;
    segment->stat.dtime = now_seconds();
    segment->stat.lpid = pid;
    if (!attachment->count) {
        *link = attachment->next;
        free(attachment);
    }
    retire_if_unused(segment);
}

static int request_shm(const lprs_shm_caller_t *caller, const struct shm_query *request,
    struct shm_answer *answer,
    uint64_t *result, int *mapping, uint64_t *rights)
{
    if (request->reserved) return -EINVAL;
    if (request->operation == LPRS_SHM_GET) return get_segment(caller, request, result);
    lprs_shm_segment_t *segment = find_id(request->id_or_key);
    if (!segment) return -EINVAL;
    switch (request->operation) {
    case LPRS_SHM_ATTACH:
        return attach_segment(caller, segment, request->flags, result, mapping, rights);
    case LPRS_SHM_DETACH: {
        lprs_shm_attachment_t **link = caller->attachments;
        while (*link && (*link)->segment != segment) link = &(*link)->next;
        if (!*link) return -EINVAL;
        drop_attachment(link, 1, caller->pid);
        return 0;
    }
    case LPRS_SHM_STAT:
        if (!caller_access(caller, &segment->stat, 4)) return -EACCES;
        answer->stat = segment->stat;
        return 0;
    case LPRS_SHM_SET:
        if (!caller_owns(caller, &segment->stat)) return -EPERM;
        if (!caller->admin && ((request->uid != segment->stat.uid && request->uid != caller->uid) ||
            (request->gid != segment->stat.gid && !caller_in_group(caller, request->gid)))) return -EPERM;
        segment->stat.uid = request->uid;
        segment->stat.gid = request->gid;
        segment->stat.mode = (segment->stat.mode & ~SHM_IPC_MODE) | (request->mode & SHM_IPC_MODE);
        segment->stat.ctime = now_seconds();
        return 0;
    case LPRS_SHM_REMOVE:
        if (!caller_owns(caller, &segment->stat)) return -EPERM;
        segment->removed = 1;
        segment->stat.key = 0;
        segment->stat.mode |= SHM_REMOVED;
        retire_if_unused(segment);
        return 0;
    default:
        return -EINVAL;
    }
}

int lprs_shm_inherit(lprs_shm_attachment_t **child, const lprs_shm_attachment_t *parent)
{
    /* 子の一覧を確保し終えてから参照数を増やす。途中の失敗で親の状態を変えない。 */
    for (; parent; parent = parent->next) {
        lprs_shm_attachment_t *item = malloc(sizeof(*item));
        if (!item) {
            while (*child) {
                lprs_shm_attachment_t *next = (*child)->next;
                free(*child);
                *child = next;
            }
            return -ENOMEM;
        }
        *item = (lprs_shm_attachment_t){ *child, parent->segment, parent->count };
        *child = item;
    }
    for (lprs_shm_attachment_t *item = *child; item; item = item->next)
        item->segment->stat.nattch += item->count;
    return 0;
}

void lprs_shm_release(lprs_shm_attachment_t **attachments, int32_t pid)
{
    while (*attachments) drop_attachment(attachments, (*attachments)->count, pid);
}

void lprs_shm_dispatch(const lprs_shm_caller_t *caller, struct ipc_inbox *box)
{
    struct shm_query request;
    memcpy(&request, box->delivery.message.data, sizeof request);
    struct shm_answer answer = {0};
    uint64_t result = 0, rights = 0;
    int fd = -1;
    answer.result = request_shm(caller, &request, &answer, &result, &fd, &rights);
    if (!answer.result && request.operation == LPRS_SHM_GET) answer.result = result;
    if (fd >= 0) answer.stat.size = result;
    struct pacha_message reply;
    ipc_message(&reply, &answer, sizeof answer);
    if (fd >= 0) ipc_attach(&reply, fd, rights);
    if (ipc_reply(box, &reply) && fd >= 0) {
        /* 返信が届かなければ受信側は detach できない。 */
        request.operation = LPRS_SHM_DETACH;
        request_shm(caller, &request, &answer, &result, &fd, &rights);
    }
}
