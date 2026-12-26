#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

/* Only the supervisor's dispatch loop accesses this tree. A process keeps its
 * group through zombie/reap. Removed nodes have no parent dependency: their
 * saved path lets /proc report the old membership until the last reap. Open
 * files keep monotonic IDs, never pointers, so deletion cannot target reuse. */
struct lprs_cgroup {
    struct lprs_cgroup *next, *parent;
    uint64_t id, references, live, sequence, directory_sequence;
    int removed;
    char name[256];
    char path[4096];
};
static struct lprs_cgroup lprs_cgroup_root;
static struct lprs_cgroup *lprs_cgroups;
static uint64_t lprs_cgroup_next_id = 1;
static uint64_t lprs_cgroup_generation;
/* Like procfs, the shared Linux personality namespace starts mounted. */
static int lprs_cgroup_mounted = 1;

static struct lprs_cgroup *lprs_cgroup_find(uint64_t id)
{
    if (!id) return &lprs_cgroup_root;
    for (struct lprs_cgroup *g = lprs_cgroups; g; g = g->next)
        if (g->id == id) return g;
    return NULL;
}
static void lprs_cgroup_collect(void)
{
    struct lprs_cgroup **link = &lprs_cgroups;
    while (*link) {
        struct lprs_cgroup *g = *link;
        if (g->removed && !g->references) { *link = g->next; free(g); }
        else link = &g->next;
    }
}
static void lprs_cgroup_live(struct lprs_cgroup *g, int delta)
{
    /* Propagate every populated transition, including 1 -> 0 -> 1 between
     * observer scans. Recording only the final boolean loses notifications. */
    for (; g && !g->removed; g = g->parent) {
        int before = g->live != 0;
        if (delta > 0) ++g->live;
        else if (g->live) --g->live;
        if (before != (g->live != 0)) {
            ++g->sequence;
            ++lprs_cgroup_generation;
        }
    }
}
static void lprs_cgroup_join(uint64_t id)
{
    struct lprs_cgroup *g = lprs_cgroup_find(id);
    if (g) { ++g->references; lprs_cgroup_live(g, 1); }
}
static void lprs_cgroup_leave(uint64_t id, int live)
{
    struct lprs_cgroup *g = lprs_cgroup_find(id);
    if (g) {
        if (live) lprs_cgroup_live(g, -1);
        if (g->references) --g->references;
    }
    lprs_cgroup_collect();
}
static int lprs_cgroup_child(struct lprs_cgroup *parent, const char *name,
    struct lprs_cgroup **out)
{
    if (!strcmp(name, ".")) { *out = parent; return 0; }
    if (!strcmp(name, "..")) { *out = parent->parent ? parent->parent : parent; return 0; }
    for (struct lprs_cgroup *g = lprs_cgroups; g; g = g->next)
        if (!g->removed && g->parent == parent && !strcmp(g->name, name)) {
            *out = g; return 0;
        }
    return -ENOENT;
}
static int lprs_cgroup_create(struct lprs_cgroup *parent, const char *name,
    struct lprs_cgroup **out)
{
    if (!name[0] || strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..")) return -EINVAL;
    if (strlen(name) > 255) return -ENAMETOOLONG;
    if (!lprs_cgroup_child(parent, name, out)) return -EEXIST;
    size_t prefix = strlen(parent->path), length = strlen(name);
    if (prefix + length + 2 > sizeof(parent->path)) return -ENAMETOOLONG;
    if (lprs_cgroup_next_id > UINT64_MAX / 8 - 1) return -EOVERFLOW;
    struct lprs_cgroup *g = calloc(1, sizeof(*g));
    if (!g) return -ENOMEM;
    g->id = lprs_cgroup_next_id++;
    g->parent = parent;
    memcpy(g->name, name, length + 1);
    memcpy(g->path, parent->path, prefix);
    g->path[prefix] = '/';
    memcpy(g->path + prefix + 1, name, length + 1);
    g->next = lprs_cgroups; lprs_cgroups = g;
    ++parent->directory_sequence;
    *out = g;
    return 0;
}
static int lprs_cgroup_remove(struct lprs_cgroup *g)
{
    if (!g->id) return -EBUSY;
    if (g->live) return -EBUSY;
    for (struct lprs_cgroup *child = lprs_cgroups; child; child = child->next)
        if (!child->removed && child->parent == g) return -EBUSY;
    ++g->parent->directory_sequence;
    g->removed = 1;
    ++lprs_cgroup_generation;
    g->parent = NULL;
    lprs_cgroup_collect();
    return 0;
}
static const char *const lprs_cgroup_files[] = {
    "", "cgroup.procs", "cgroup.events", "cgroup.controllers",
    "cgroup.subtree_control", "cgroup.type",
};
static int lprs_cgroup_kind(struct lprs_cgroup *g, const char *name)
{
    for (unsigned k = 1; k < LPRS_CGROUP_KIND_COUNT; ++k)
        if ((g->id || k != LPRS_CGROUP_EVENTS) && !strcmp(name, lprs_cgroup_files[k])) return (int)k;
    return 0;
}
