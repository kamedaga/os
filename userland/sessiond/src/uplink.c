#include "topology.h"
#include "../../filed/include/filed/wire.h"
#include "../../netd/include/netd/socket.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 最上位の sessiond だけが持つ物理出口は共通で、利用者は削除できない。 */
static struct outlet physical = {.name = "physical", .kind = KN_PHYSICAL, .fd = -1};

const struct outlet *first_outlet(const struct user_resources *owner)
{
    return physical.fd >= 0 ? &physical : owner->outlets;
}

const struct outlet *next_outlet(const struct user_resources *owner, const struct outlet *entry)
{
    return entry == &physical ? owner->outlets : entry->next;
}

static struct outlet **lookup(struct user_resources *owner, const char *name)
{
    struct outlet **slot = &owner->outlets;
    while (*slot && strcmp((*slot)->name, name)) {
        slot = &(*slot)->next;
    }
    return slot;
}

int uplink_fd(const struct user_resources *owner, const char *name)
{
    for (const struct outlet *entry = first_outlet(owner); entry; entry = next_outlet(owner, entry)) {
        if (!strcmp(entry->name, name)) {
            return entry->fd;
        }
    }
    return -ENOENT;
}

/* 秘密鍵を含むページは要求中だけ作り、netd には読み取り権だけを渡す。 */
static int provision(const struct kobox_uplink *config, int *fd)
{
    struct pacha_alloc allocation = {{-1, 0, CAP_BUFFER_GRANT}, 4096};
    int memory = pacha_sys_memory_create(allocation);
    if (memory < 0) {
        return -ENOMEM;
    }
    struct kobox_uplink *view = (void *)file_map_window(memory, 4096);
    int error = -ENOMEM;
    if (view) {
        memcpy(view, config, sizeof *config);
        struct net_request create = {.method = NET_PROVISION};
        error = network_request(NETWORK_GRANT, create, memory, NULL, fd);
        kobox_clear_key(view);
        file_unmap_window(view, 4096);
    }
    pacha_sys_fd_close(memory);
    return error;
}

static int add(struct outlet **slot, const struct cap_plan *plan)
{
    if (*slot) {
        return -EEXIST;
    }
    if (reserve_files(2)) {
        return -EMFILE;
    }
    struct outlet *entry = calloc(1, sizeof *entry);
    if (!entry) {
        return -ENOMEM;
    }
    entry->group = plan->group;
    entry->kind = plan->outlet.kind;
    int error = provision(&plan->outlet, &entry->fd);
    if (error) {
        free(entry);
        return error;
    }
    strcpy(entry->name, plan->name);
    *slot = entry;
    return 0;
}

int uplink_prepare(void)
{
    struct net_request request = {.method = NET_PHYSICAL};
    return network_request(NETWORK_GRANT, request, -1, NULL, &physical.fd);
}

const char *outlet_kind(const struct outlet *entry)
{
    static const char *const kinds[] = {"physical", "wireguard", "tun", "tap"};
    return kinds[entry->kind];
}

const char *outlet_status(const struct outlet *entry)
{
    struct net_request status = {.method = NET_EXIT_STATUS};
    int error = network_request(entry->fd, status, -1, NULL, NULL);
    return error ? "offline" : "configured";
}

static int list(const struct user_resources *owner, struct cap_plan *plan)
{
    size_t used = 0;
    for (const struct outlet *entry = first_outlet(owner); entry; entry = next_outlet(owner, entry)) {
        size_t left = sizeof plan->output - used;
        int count = snprintf(plan->output + used, left, "%s %s %s\n", entry->name,
                             outlet_kind(entry), outlet_status(entry));
        if (count < 0 || (size_t)count >= left) {
            return -ENOSPC;
        }
        used += count;
    }
    return 0;
}

int uplink_command(struct user_resources *owner, struct cap_plan *plan)
{
    if (plan->op == CAP_EXIT_LIST) {
        return list(owner, plan);
    }
    if (local_info() || network_grant < 0 || !plan->name[0] ||
        !strcmp(plan->name, physical.name)) {
        return -EPERM;
    }
    struct outlet **slot = lookup(owner, plan->name);
    if (plan->op == CAP_EXIT_CREATE) {
        return add(slot, plan);
    }

    struct outlet *entry = *slot;
    if (!entry) {
        return -ENOENT;
    }
    struct net_request revoke = {.method = NET_REVOKE};
    int error = network_request(entry->fd, revoke, -1, NULL, NULL);
    if (error) {
        return error;
    }
    network_revoke_uplink(owner, entry->name);
    *slot = entry->next;
    pacha_sys_fd_close(entry->fd);
    free(entry);
    return 0;
}
