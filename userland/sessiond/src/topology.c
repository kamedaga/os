#include "topology.h"
#include <endian.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* 構成名は資源と一緒に保持する。最後の資源が消えれば名前も空く。 */
static uint64_t instance(const struct user_resources *owner, const char *name)
{
    for (const struct outlet *via = owner->outlets; via; via = via->next) {
        if (!strcmp(via->group.name, name)) {
            return via->group.instance;
        }
    }
    for (const struct lan *lan = owner->lans; lan; lan = lan->next) {
        if (!strcmp(lan->group.name, name)) {
            return lan->group.instance;
        }
    }
    for (const struct deployment *d = owner->deployments; d; d = d->next) {
        if (d->session->state == SESSION_STOPPING) {
            continue;
        }
        const struct cap_group *group = &d->plan.group;
        if (!strcmp(group->name, name)) {
            return group->instance;
        }
    }
    return 0;
}

int topology_validate(const struct user_resources *owner, const struct cap_plan *plan)
{
    const struct cap_group *group = &plan->group;
    if (!group->name[0]) {
        return group->instance ? -EINVAL : 0;
    }
    if (!group->instance) {
        return -EINVAL;
    }
    if (plan->op == CAP_NETWORK_DOWN) {
        return strcmp(plan->name, group->name) ? -EINVAL : 0;
    }
    if (plan->op != CAP_CREATE && plan->op != CAP_LAN_CREATE && plan->op != CAP_EXIT_CREATE) {
        return -EINVAL;
    }
    uint64_t current = instance(owner, group->name);
    return current && current != group->instance ? -EEXIST : 0;
}

static bool belongs(const struct cap_group *item, const struct cap_group *group)
{
    return item->instance == group->instance && !strcmp(item->name, group->name);
}

int topology_down(struct user_resources *owner, struct cap_plan *plan)
{
    if (!plan->name[0]) {
        return -EINVAL;
    }
    struct cap_group group = plan->group;
    uint64_t current = instance(owner, plan->name);
    if (!current || (group.instance && current != group.instance)) {
        return -ENOENT;
    }
    group.instance = current;
    strcpy(group.name, plan->name);

    /* ロールバックでも通常の破棄と同じ経路を使う。借りた LAN や出口は残す。 */
    for (struct deployment *d = owner->deployments; d; d = d->next) {
        if (d->session->state != SESSION_STOPPING && belongs(&d->plan.group, &group)) {
            terminate(d->session, PACHA_CANCELLED);
        }
    }
    int first_error = 0;
    for (const struct lan *lan = owner->lans, *next; lan; lan = next) {
        next = lan->next;
        if (belongs(&lan->group, &group)) {
            plan->op = CAP_LAN_DESTROY;
            strcpy(plan->name, lan->name);
            int error = lan_command(owner, plan);
            if (!first_error) {
                first_error = error;
            }
        }
    }
    for (const struct outlet *via = owner->outlets, *next; via; via = next) {
        next = via->next;
        if (belongs(&via->group, &group)) {
            plan->op = CAP_EXIT_DESTROY;
            strcpy(plan->name, via->name);
            int error = uplink_command(owner, plan);
            if (!first_error) {
                first_error = error;
            }
        }
    }
    return first_error;
}

struct tree {
    const struct user_resources *owner;
    char *cursor;
    size_t left;
    int error;
};

static void row(struct tree *tree, const char *format, ...)
{
    if (tree->error) {
        return;
    }
    va_list args;
    va_start(args, format);
    int n = vsnprintf(tree->cursor, tree->left, format, args);
    va_end(args);
    if (n < 0 || (size_t)n >= tree->left) {
        tree->error = -ENOSPC;
        return;
    }
    tree->cursor += n;
    tree->left -= n;
}

static void end_row(struct tree *tree, const struct cap_group *group)
{
    if (group->name[0]) {
        row(tree, "  group=%s", group->name);
    }
    row(tree, "\n");
}

static bool visible(const struct deployment *d)
{
    return !d->session->shared_budget && d->session->state != SESSION_STOPPING;
}

static void ports(struct tree *tree, const struct lan *lan)
{
    for (const struct deployment *d = tree->owner->deployments; d; d = d->next) {
        if (!visible(d)) {
            continue;
        }
        for (unsigned i = 0; i < d->plan.interface_count; ++i) {
            const struct cap_interface *link = &d->plan.interfaces[i];
            if (!strcmp(link->lan, lan->name) && connected(d, i)) {
                uint32_t ip = be32toh(link->address);
                row(tree, "  %s  %s  %u.%u.%u.%u", d->plan.name, link->name,
                    ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
                end_row(tree, &d->plan.group);
            }
        }
    }
}

static void branch(struct tree *tree, const struct lan *lan)
{
    uint32_t ip = be32toh(lan->address);
    row(tree, " %s  %u.%u.%u.%u/%u", lan->name, ip >> 24, (ip >> 16) & 255,
        (ip >> 8) & 255, ip & 255, __builtin_popcount(lan->mask));
    if (lan->revoked) {
        row(tree, "  revoked=%s", lan->uplink);
    }
    end_row(tree, &lan->group);
    ports(tree, lan);
}

/* LAN が消えた後も、構成に残っている Capsule とその所有者を表示する。 */
static void unlinked(struct tree *tree)
{
    static const char *const modes[] = {"none", "direct", "loopback", "parent"};
    bool started = false;
    for (const struct deployment *d = tree->owner->deployments; d; d = d->next) {
        if (!visible(d)) {
            continue;
        }
        const struct cap_plan *plan = &d->plan;
        if (!plan->group.name[0] || (plan->provide[0] && !d->provider_revoked)) {
            continue;
        }
        unsigned i = 0;
        while (i < plan->interface_count && !connected(d, i)) {
            ++i;
        }
        if (i < plan->interface_count) {
            continue;
        }
        if (!started) {
            row(tree, "no LAN\n");
            started = true;
        }
        const char *state = modes[plan->network];
        if (plan->interface_count || d->provider_revoked) {
            state = "disconnected";
        }
        row(tree, " %s  %s", plan->name, state);
        end_row(tree, &plan->group);
    }
}

/* 接続ごとに表示するため、複数 NIC を持つ環境は複数の枝に現れる。 */
int topology_tree(const struct user_resources *owner, struct cap_plan *plan)
{
    struct tree tree = {.owner = owner, .cursor = plan->output, .left = sizeof plan->output};
    for (const struct outlet *via = first_outlet(owner); via; via = next_outlet(owner, via)) {
        row(&tree, "%s", via->name);
        if (via->kind != KN_PHYSICAL) {
            row(&tree, " %s", outlet_kind(via));
        }
        row(&tree, " %s", outlet_status(via));
        end_row(&tree, &via->group);
        for (const struct deployment *d = owner->deployments; d; d = d->next) {
            if (visible(d) && !d->provider_revoked && !strcmp(d->plan.provide, via->name)) {
                row(&tree, " provider  %s", d->plan.name);
                end_row(&tree, &d->plan.group);
            }
        }
        for (const struct lan *lan = owner->lans; lan; lan = lan->next) {
            if (!lan->revoked && !strcmp(lan->uplink, via->name)) {
                branch(&tree, lan);
            }
        }
    }
    bool isolated = false;
    for (const struct lan *lan = owner->lans; lan; lan = lan->next) {
        if (lan->revoked || !lan->uplink[0]) {
            if (!isolated) {
                row(&tree, "isolated\n");
                isolated = true;
            }
            branch(&tree, lan);
        }
    }
    unlinked(&tree);
    return tree.error;
}
