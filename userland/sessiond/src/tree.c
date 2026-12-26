#include "deployment.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

static const char *const modes[] = {"none", "direct", "sandbox", "parent"};

struct listing {
    char *cursor;
    size_t left;
    unsigned verbose;
    const struct user_resources *owner;
};

static int line(struct listing *out, unsigned depth, const char *label)
{
    int n = snprintf(out->cursor, out->left, "%*s%s\n", (int)depth, "", label);
    if (n < 0 || (size_t)n >= out->left) return -ENOSPC;
    out->cursor += n;
    out->left -= n;
    return 0;
}

/* 下位には照会専用の別バッファを渡す。親の要求や他の枝は見せない。 */
static int descendants(struct listing *out, int query, unsigned depth)
{
    unsigned bytes = (sizeof(struct cap_plan) + 4095) & ~4095u;
    int fd = pacha_sys_memory_create((struct pacha_alloc){{-1, 0, CAP_BUFFER_GRANT}, bytes});
    if (fd < 0) return -ENOMEM;
    struct cap_plan *child = cap_map(fd, bytes);
    if (!child) {
        pacha_sys_fd_close(fd);
        return -ENOMEM;
    }
    child->op = CAP_TREE;
    child->verbose = out->verbose;
    struct cap_command cmd = {
        .op = CAP_COMMAND,
        .size = bytes,
        .query_uid = out->owner->uid,
    };
    struct pacha_message msg;
    ipc_message(&msg, &cmd, sizeof cmd);
    ipc_attach(&msg, fd, CAP_BUFFER_RIGHTS);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct cap_answer answer;
    struct pacha_receive limit = {sizeof answer, 0, now() + 500000000};
    int rc = ipc_call(query, &msg, limit, &box);
    if (rc || box.delivery.message.size != sizeof answer) {
        rc = line(out, depth, "[unresponsive]");
    } else {
        memcpy(&answer, box.delivery.message.data, sizeof answer);
        rc = answer.status;
        child->output[sizeof child->output - 1] = 0;
        char *row = strchr(child->output, '\n');
        while (!rc && row && *++row) {
            char *end = strchr(row, '\n');
            if (!end) { rc = -EIO; break; }
            *end = 0;
            rc = line(out, depth - 1, row);
            row = end;
        }
    }
    ipc_release(&box);
    cap_unmap(child, bytes);
    pacha_sys_fd_close(fd);
    return rc;
}

/* 明示的に別のJobの配下へ置いた枝は、その作成者が管理する。 */
static int branches(struct listing *out, const char *parent, unsigned depth)
{
    for (const struct deployment *d = out->owner->deployments; d; d = d->next) {
        const struct session *s = d->session;
        if (s->shared_budget || strcmp(d->plan.parent, parent)) {
            continue;
        }
        char label[512];
        size_t used = snprintf(label, sizeof label, "%s  %llu MiB", d->plan.name,
                               (unsigned long long)s->profile->workload.pages / 256);
        if (out->verbose) {
            struct pacha_job_info job = {0};
            pacha_sys_job_query(s->workload.placement.job, &job);
            struct pacha_budget_info budget = {0};
            pacha_sys_factory_query(s->workload.placement.factory, &budget);
            used += snprintf(label + used, sizeof label - used,
                             "  session=%llu job_tasks=%llu child_jobs=%llu used=%llu KiB kernel=%llu/%llu KiB filed=%s termd=%s netd=%s",
                             (unsigned long long)s->id, (unsigned long long)job.tasks,
                             (unsigned long long)job.children, (unsigned long long)budget.used.pages * 4,
                             (unsigned long long)budget.used.bytes / 1024,
                             (unsigned long long)budget.limit.bytes / 1024,
                             modes[d->plan.files], modes[d->plan.terminal], modes[d->plan.network]);
            for (unsigned i = CUSTOM; i < MAX_NODES && used < sizeof label; ++i)
                if (d->nodes[i].name)
                    used += snprintf(label + used, sizeof label - used, " %s", d->nodes[i].name);
        }
        int rc = line(out, depth, label);
        if (!rc && d->local.query >= 0) rc = descendants(out, d->local.query, depth + 1);
        if (!rc) rc = branches(out, d->plan.name, depth + 1);
        if (rc) return rc;
    }
    return 0;
}

int describe(const struct user_resources *owner, struct cap_plan *p)
{
    const struct local_info *here = local_info();
    if (p->op == CAP_TREE) {
        struct listing out = {p->output, sizeof p->output, p->verbose, owner};
        int rc = line(&out, 0, here ? here->name : "Desktop");
        return rc ? rc : branches(&out, "", 1);
    }
    size_t used = 0;
    for (const struct deployment *d = owner->deployments; d; d = d->next) {
        const struct session *s = d->session;
        if (s->shared_budget) {
            continue;
        }
        const struct cap_plan *item = &d->plan;
        if (p->op == CAP_INSPECT && strcmp(p->name, item->name)) continue;
        if (p->op == CAP_LIST && *item->parent) continue;
        const char *parent = item->parent[0] ? item->parent : here ? here->name : "Sessions";
        int n = snprintf(p->output + used, sizeof p->output - used,
                         "%s parent=%s filed=%s termd=%s ptys=%u netd=%s pages=%llu kernel=%llu\n",
                         item->name, parent, modes[item->files], modes[item->terminal], item->ptys, modes[item->network],
                         (unsigned long long)s->profile->workload.pages,
                         (unsigned long long)s->profile->workload.bytes);
        if (n < 0 || (size_t)n >= sizeof p->output - used) return -ENOSPC;
        used += n;
        if (p->op == CAP_INSPECT) {
            return describe_links(d, p->output + used, sizeof p->output - used);
        }
    }
    return !used && p->op == CAP_INSPECT ? -ENOENT : 0;
}
