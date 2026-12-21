#include "entry_internal.h"

/* 所属の公開、終了開始、一覧からの撤去はTaskと同じ編集区間で直列化する。
 * 木の深さに依存する処理は生成と終了に限定し、通常の実行切替では触れない。 */
static int create(struct sys_runtime *rt, struct factory *owner, struct job *parent,
                  struct job **out)
{
    if (parent && parent->info.state != PACHA_JOB_ACTIVE)
        return CLOSED;
    struct sys_node *node = sys_new(rt, OBJ_JOB);
    if (!node)
        return NO_MEMORY;
    struct job *j = &node->job;
    int error = charge_reserve(owner, (struct budget){.bytes = sizeof *j}, &j->body);
    if (!error)
        error = charge_commit(&j->body);
    if (!error && parent)
        error = object_get(&parent->object);
    if (error) {
        if (j->body.state != EMPTY)
            memory_refund(&j->body);
        sys_free(rt, node);
        return error;
    }
    object_init(&j->object, OBJ_JOB, owner);
    j->object.flags = SYS_MANAGED;
    j->info.state = PACHA_JOB_ACTIVE;
    if (parent) {
        j->parent = parent;
        j->link = &parent->children;
        j->next = parent->children;
        if (j->next)
            j->next->link = &j->next;
        parent->children = j;
        ++parent->info.children;
    }
    *out = j;
    return OK;
}

int job_root(struct sys_runtime *rt, struct task *task, uint32_t fd)
{
    struct job *root;
    int error = create(rt, task->object.owner, NULL, &root);
    if (error)
        return error;
    struct capability cap = {&root->object, fd_allowed(OBJ_JOB)};
    error = fd_install(&task->files, fd, &cap, NO_INHERIT);
    if (error) {
        sys_drop(rt, &cap);
        return error;
    }
    return job_join(root, task);
}

int job_select(struct sys_context *c, struct job **selected)
{
    int fd = c->in.new_task.job;
    if (fd < -1 || c->in.new_task.reserved)
        return INVALID;
    if (fd == -1)
        return OK;
    const struct capability *cap = sys_cap(c, fd);
    if (!cap || cap->object->type != OBJ_JOB)
        return BAD_FD;
    if (!(cap->rights & R_USE))
        return DENIED;
    /* 他の枝からFDを受け取っても、現在の終了対象から抜け出せない。 */
    struct job *target = (struct job *)cap->object;
    for (struct job *j = target; j; j = j->parent) {
        if (j->info.state != PACHA_JOB_ACTIVE)
            return CLOSED;
        if (j == *selected) {
            *selected = target;
            return OK;
        }
    }
    return DENIED;
}

int job_join(struct job *j, struct task *t)
{
    if (!j || t->job)
        return INVALID;
    if (j->info.state != PACHA_JOB_ACTIVE)
        return CLOSED;
    int error = object_get(&j->object);
    if (error)
        return error;
    t->job = j;
    t->job_link = &j->tasks;
    t->job_next = j->tasks;
    if (j->tasks)
        j->tasks->job_link = &t->job_next;
    j->tasks = t;
    ++j->info.tasks;
    return OK;
}

static void unlink_job(struct job *j)
{
    struct job *parent = j->parent;
    if (!parent)
        return;
    *j->link = j->next;
    if (j->next)
        j->next->link = j->link;
    j->parent = j->next = NULL;
    j->link = NULL;
    --parent->info.children;
    object_put(&parent->object);
}

/* 完了の公開より前に親の一覧から外し、待機側には一貫した個数を見せる。 */
static void finish_job(struct job *j)
{
    unlink_job(j);
    j->info.state = PACHA_JOB_TERMINATED;
    watch_exit(&j->watches);
}

/* 子の完了が最後の条件なら祖先も完了する。終了結果を読むFDは残せる。 */
static void complete(struct job *j)
{
    while (j && j->info.state == PACHA_JOB_TERMINATING && !j->tasks && !j->children) {
        struct job *parent = j->parent;
        finish_job(j);
        j = parent;
    }
}

void job_leave(struct task *t)
{
    struct job *j = t->job;
    if (!j)
        return;
    *t->job_link = t->job_next;
    if (t->job_next)
        t->job_next->job_link = t->job_link;
    t->job = NULL;
    t->job_link = NULL;
    t->job_next = NULL;
    --j->info.tasks;
    complete(j);
    object_put(&j->object);
}

bool job_reap(struct job *j)
{
    if (!object_dead(&j->object))
        return false;
    struct job *parent = j->parent;
    unlink_job(j);
    complete(parent);
    memory_refund(&j->body);
    return true;
}

static void stop_members(struct job *j, int reason)
{
    /* execが兄弟の退避を待っている間は、先に交換元と準備用Taskの予約を解く。
     * 両Taskの所属は同一。終了済みでも一覧の撤去は編集区間末尾の回収まで待つ。 */
    for (struct task *t = j->tasks; t; t = t->job_next)
        if (t->replacement_owner)
            thread_exit(t->replacement_owner, reason);
    for (struct task *t = j->tasks; t; t = t->job_next)
        if (t->state == LIVE)
            task_exit(t, reason);
}

static void terminate(struct job *root, int reason)
{
    if (root->info.state != PACHA_JOB_ACTIVE)
        return;
    /* 親を先に閉じ、帰りに空の葉を外す。既に終了中の枝の理由は変更しない。
     * 木の深さによる再帰や、予算枯渇時の追加確保を避ける。 */
    struct job *j = root;
    for (;;) {
        if (j->info.state == PACHA_JOB_ACTIVE) {
            j->info.state = PACHA_JOB_TERMINATING;
            j->info.reason = reason;
            stop_members(j, reason);
            if (j->children) {
                j = j->children;
                continue;
            }
        }
        for (;;) {
            struct job *parent = j->parent, *next = j->next;
            if (!j->tasks && !j->children)
                finish_job(j);
            if (j == root)
                return;
            if (next) {
                j = next;
                break;
            }
            j = parent;
        }
    }
}

int64_t sys_job(struct sys_context *c)
{
    struct job *j = (struct job *)c->target;
    if (c->regs.rdi == PACHA_JOB_QUERY) {
        c->out.job_info = j->info;
        return OK;
    }
    if (c->regs.rdi == PACHA_JOB_TERMINATE) {
        if (c->in.reason.reserved)
            return INVALID;
        terminate(j, c->in.reason.reason);
        c->runtime->collect = true;
        return c->thread->exiting ? SYS_EXITED : OK;
    }
    struct pacha_create a = c->in.create;
    const struct capability *parent = sys_cap(c, c->regs.rsi);
    if (a.rights & ~parent->rights)
        return DENIED;
    struct factory *owner;
    int error = sys_factory(c, &a, OBJ_JOB, &owner);
    uint32_t fd;
    if (!error)
        error = fd_find(sys_files(c), 0, &fd);
    struct job *child;
    if (!error)
        error = create(c->runtime, owner, j, &child);
    if (error)
        return error;
    struct capability cap = {&child->object, a.rights};
    if (fd_install(sys_files(c), fd, &cap, 0))
        __builtin_trap();
    return fd;
}
