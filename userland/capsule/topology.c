#define _GNU_SOURCE
#include "cli.h"
#include <sys/random.h>
#include <sys/syscall.h>
#include <unistd.h>

/* 可変長の経路と ELF も含めて、通常の create 要求をそのまま保持する。 */
struct creation {
    struct creation *next;
    struct cap_plan *request;
    size_t bytes;
};

static struct creation *pending;
static struct creation **tail = &pending;

void queue_plan(void)
{
    struct creation *entry = calloc(1, sizeof *entry);
    if (!entry) {
        fail("out of memory");
    }
    entry->request = plan;
    entry->bytes = used;
    *tail = entry;
    tail = &entry->next;
}

static int pending_parent(const char *name)
{
    if (!*name) {
        return 0;
    }
    for (struct creation *item = pending; item; item = item->next) {
        const struct cap_plan *p = item->request;
        if (p->op == CAP_CREATE && !strcmp(p->name, name)) {
            return 1;
        }
    }
    return 0;
}

/* 同じファイル内の親を先に作る。ファイル外の名前は sessiond が解決する。 */
static struct creation *ordered(void)
{
    struct creation *head = NULL;
    struct creation **last = &head;
    while (pending) {
        struct creation **slot = &pending;
        while (*slot && pending_parent((*slot)->request->parent)) {
            slot = &(*slot)->next;
        }
        if (!*slot) {
            fail("cyclic capsule parents");
        }
        struct creation *item = *slot;
        *slot = item->next;
        item->next = NULL;
        *last = item;
        last = &item->next;
    }
    return head;
}

static int submit(struct creation *item, struct cap_group group)
{
    int error = 0;
    while (item) {
        struct creation *next = item->next;
        struct cap_plan *request = item->request;
        if (!error) {
            request->group = group;
            long rc = syscall(SYS_prctl, CAP_COMMAND, request, item->bytes, 0, 0);
            if (rc) {
                error = rc < 0 ? errno : EIO;
                fprintf(stderr, "capsule: cannot create %s: %s\n", request->name, strerror(error));
            }
        }
        kobox_clear_key(&request->outlet);
        free(request);
        free(item);
        item = next;
    }
    return error;
}

int topology_up(const char *name, const char *file)
{
    struct cap_group group = {0};
    copy_name(group.name, name);
    load_topology(file);
    if (!pending) {
        fail("empty network configuration");
    }
    if (getrandom(&group.instance, sizeof group.instance, 0) != sizeof group.instance ||
        !group.instance) {
        fail("cannot allocate network identifier");
    }
    struct creation *steps = ordered();
    new_plan(CAP_NETWORK_DOWN);
    copy_name(plan->name, name);
    plan->group = group;
    int error = submit(steps, group);
    if (error && syscall(SYS_prctl, CAP_COMMAND, plan, used, 0, 0) && errno != ENOENT) {
        fprintf(stderr, "capsule: rollback failed: %s\n", strerror(errno));
    }
    free(plan);
    return error ? 2 : 0;
}
