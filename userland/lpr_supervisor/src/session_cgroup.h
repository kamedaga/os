#pragma once
#include <stdio.h>

_Static_assert(sizeof(struct lprs_cg) <= PACHA_IPC_BYTES, "cgroup message too large");

/* パスは LPR で正規化済み。dirfd の生存確認と操作を同じ要求で行い、
 * 削除後に同名のディレクトリができても古い FD からは操作させない。 */
static int cgroup_walk(struct lprs_cg *r, char *path, bool privileged)
{
    struct lprs_cgroup *anchor = lprs_cgroup_find(r->anchor);
    if (!anchor || anchor->removed) return -ENOENT;
    struct lprs_cgroup *g = &lprs_cgroup_root;
    r->kind = LPRS_CGROUP_DIRECTORY;
    if (!*path && r->action == LPRS_CGROUP_MKDIR) return -EEXIST;
    if (*path == '/') ++path;
    for (char *name = path; name && *name;) {
        char *next = strchr(name, '/');
        if (next) *next++ = 0;
        int kind = lprs_cgroup_kind(g, name);
        if (kind) {
            if (next || r->action == LPRS_CGROUP_RMDIR) return -ENOTDIR;
            if (r->action == LPRS_CGROUP_MKDIR) return -EEXIST;
            r->kind = kind;
            break;
        }
        int rc;
        if (!next && r->action == LPRS_CGROUP_MKDIR) {
            if (!privileged) return -EACCES;
            rc = lprs_cgroup_create(g, name, &g);
        } else {
            rc = lprs_cgroup_child(g, name, &g);
        }
        if (rc) return rc;
        name = next;
    }
    if (r->action == LPRS_CGROUP_RMDIR)
        return privileged ? lprs_cgroup_remove(g) : -EACCES;
    r->id = g->id;
    r->sequence = g->sequence;
    return 0;
}

static int cgroup_write(struct jobs *j, struct process *caller, struct lprs_cgroup *g,
                        unsigned kind, const char *input)
{
    const char *space = " \t\n";
    input += strspn(input, space);
    if (kind == LPRS_CGROUP_SUBTREE_CONTROL) return *input ? -ENOENT : 0;
    if (kind != LPRS_CGROUP_PROCS) return -EACCES;
    if (*input < '0' || *input > '9') return -EINVAL;
    char *end;
    long pid = strtol(input, &end, 10);
    if (pid > INT32_MAX || end[strspn(end, space)]) return -EINVAL;
    struct process *target = pid ? find(j, pid) : caller;
    if (!target || target->exited) return -ESRCH;
    if (target->cgroup_id != g->id) {
        lprs_cgroup_join(g->id);
        lprs_cgroup_leave(target->cgroup_id, 1);
        target->cgroup_id = g->id;
    }
    return 0;
}

/* 子は ID の降順で連結されている。次ページは最後に返した ID の直後から。 */
static void cgroup_list(struct lprs_cgroup *g, struct lprs_cg *r, char *page)
{
    r->length = 0;
    if (!r->offset) {
        for (unsigned k = 1; k < LPRS_CGROUP_KIND_COUNT; ++k) {
            if (!g->id && k == LPRS_CGROUP_EVENTS) continue;
            size_t n = strlen(lprs_cgroup_files[k]) + 1;
            page[r->length++] = k;
            memcpy(page + r->length, lprs_cgroup_files[k], n);
            r->length += n;
        }
    }
    for (struct lprs_cgroup *child = lprs_cgroups; child; child = child->next) {
        if (child->removed || child->parent != g || (r->offset && child->id >= r->offset))
            continue;
        size_t n = strlen(child->name) + 1;
        if (n + 1 > 4096 - r->length) return;
        page[r->length++] = LPRS_CGROUP_DIRECTORY;
        memcpy(page + r->length, child->name, n);
        r->length += n;
        r->offset = child->id;
    }
    r->offset = 0;
}

static int cgroup_read(struct jobs *j, struct lprs_cgroup *g, struct lprs_cg *r, char *page)
{
    r->length = 0;
    switch (r->kind) {
    case LPRS_CGROUP_DIRECTORY: return -EISDIR;
    case LPRS_CGROUP_PROCS:
        /* head は新しい PID から並ぶ。終了したプロセスは一覧には出さない。 */
        for (struct process *p = j->head; p; p = p->next) {
            if (p->exited || p->cgroup_id != g->id ||
                (r->offset && (uint64_t)p->pid >= r->offset)) continue;
            if (4096 - r->length < 12) return 0;
            r->length += snprintf(page + r->length, 12, "%d\n", p->pid);
            r->offset = p->pid;
        }
        break;
    case LPRS_CGROUP_EVENTS:
        r->length = snprintf(page, 4096, "populated %d\nfrozen 0\n", !!g->live);
        break;
    case LPRS_CGROUP_TYPE:
        r->length = snprintf(page, 4096, "domain\n");
        break;
    /* コントローラーは未提供。controllers と subtree_control は空。 */
    }
    r->offset = 0;
    return 0;
}

static int cgroup_request(struct jobs *j, struct process *p, bool privileged,
                          struct lprs_cg *r, char *page)
{
    if (r->action == LPRS_CGROUP_PATH) {
        struct process *target = r->pid ? find(j, r->pid) : p;
        if (!target) return -ESRCH;
        struct lprs_cgroup *group = lprs_cgroup_find(target->cgroup_id);
        if (!group) return -ESRCH;
        const char *path = group->id ? group->path : "/";
        r->removed = group->removed;
        r->length = strlen(path);
        memcpy(page, path, r->length);
        return 0;
    }
    if (!lprs_cgroup_mounted) return -ENOENT;
    struct lprs_cgroup *g = lprs_cgroup_find(r->id);
    if (!g || g->removed) return -ENODEV;
    if (!g->id && r->kind == LPRS_CGROUP_EVENTS) return -ENOENT;
    switch (r->action) {
    case LPRS_CGROUP_STAT:
        r->sequence = g->sequence;
        return 0;
    case LPRS_CGROUP_READ: return cgroup_read(j, g, r, page);
    case LPRS_CGROUP_LIST:
        if (r->kind != LPRS_CGROUP_DIRECTORY) return -ENOTDIR;
        cgroup_list(g, r, page);
        return 0;
    case LPRS_CGROUP_LOOKUP: case LPRS_CGROUP_MKDIR: case LPRS_CGROUP_RMDIR:
    case LPRS_CGROUP_WRITE: {
        /* 共有ページを直接パースすると検証後に呼出側が内容を変更できる。 */
        char input[4096];
        if (r->length >= sizeof input) return -EINVAL;
        memcpy(input, page, r->length);
        if (memchr(input, 0, r->length)) return -EINVAL;
        input[r->length] = 0;
        if (r->action == LPRS_CGROUP_WRITE)
            return privileged ? cgroup_write(j, p, g, r->kind, input) : -EACCES;
        return cgroup_walk(r, input, privileged);
    }
    default: return -EINVAL;
    }
}

static int session_cgroup(struct jobs *j, struct process *p, const struct file_credentials *ids,
                          struct lprs_cg *r, const struct pacha_message *m)
{
    if (r->kind >= LPRS_CGROUP_KIND_COUNT) return -EINVAL;
    if (!m->count && r->action == LPRS_CGROUP_STAT)
        return cgroup_request(j, p, !ids->user.effective, r, NULL);
    if (m->count != 1) return -EINVAL;
    char *page = (void *)file_map_window(m->fd[0], 4096);
    if (!page) return -EFAULT;
    int rc = cgroup_request(j, p, !ids->user.effective, r, page);
    file_unmap_window(page, 4096);
    return rc;
}
