#include "internal.h"
#include "memory.h"

static int prepare(struct task *t, struct factory *f)
{
    *t = (struct task){0};
    int error = charge_reserve(f, (struct budget){ .bytes = sizeof *t }, &t->body);
    if (error)
        return error;
    error = factory_use(f);
    if (error) {
        struct factory *last;
        charge_release(&t->body, false, &last);
        return error;
    }
    object_init(&t->object, OBJ_TASK, f);
    t->files.self = &t->object;
    return OK;
}

int task_attach_space(struct task *t, struct address_space *space)
{
    if (!space || !space->root || space->owner != t->object.owner)
        return INVALID;
    if (space->task || t->state != LIVE || t->space || t->count || t->replacing)
        return BUSY;
    t->space = space;
    space->task = t;
    return OK;
}

int task_clone(struct task *t, struct task *src, struct factory *f, struct address_space *child_space,
               struct fd_entry *fresh, uint32_t count)
{
    if (src && (src == t || src->state != LIVE || src->replacing))
        return BUSY;
    if ((src && src->space) != (child_space != NULL) ||
        (child_space && (child_space->owner != f || child_space->task || !child_space->root)))
        return INVALID;
    int error = prepare(t, f);
    if (error)
        return error;

    /* 確定までFactoryを排他する。継承がすべて成功するまで子のFDもIDも公開しない。
     * 巻戻し中は生成者がFactoryを保持している。 */
    struct factory *last;
    error = charge_commit(&t->body);
    if (!error && count)
        error = fd_grow(&t->files, f, fresh, count);
    if (!error && src)
        error = fd_inherit(&src->files, &t->files, &src->object, &t->object);
    if (!error && child_space)
        error = space_clone(src->space, child_space);
    if (error) {
        /* FDを先に準備するので、COW確定後に失敗する処理はない。
         * 子はまだ非公開で、複製元と生成者が対象の生存を保証する。 */
        for (uint32_t i = 0; i < t->files.count; ++i) {
            struct capability cap;
            if (fd_close(&t->files, i, &cap) == OK)
                cap_drop(&cap);
        }
        if (t->files.count)
            fd_destroy(&t->files, &last);
        factory_unuse(f);
        object_put(&t->object);
        charge_release(&t->body, false, &last);
        return error;
    }
    if (child_space) {
        child_space->task = t;
        t->space = child_space;
    }
    t->state = LIVE;
    return OK;
}

int task_create(struct task *t, struct factory *f)
{
    return task_clone(t, NULL, f, NULL, NULL, 0);
}

static void finish(struct task *t)
{
    t->state = EXITED;
    watch_exit(&t->watches);
    /* 終了後の照会中も、本体の課金記録がFactoryを保持する。 */
    factory_unuse(t->object.owner);
}

static void merge_time(struct task *t, uint64_t *total, uint64_t elapsed)
{
    /* 累積時間が上限に達しても終了処理を進められるよう、飽和を記録する。 */
    if (elapsed > UINT64_MAX - *total) {
        t->time_saturated = true;
        *total = UINT64_MAX;
    } else {
        *total += elapsed;
    }
}

void task_detach(struct thread *th)
{
    struct task *t = th->task;
    struct thread **link = &t->threads;
    while (*link != th)
        link = &(*link)->next_member;
    *link = th->next_member;
    th->next_member = NULL;
    th->task = NULL;
    merge_time(t, &t->user_ns, th->user_ns);
    merge_time(t, &t->kernel_ns, th->kernel_ns);
    if (--t->count == 0) {
        if (t->state == LIVE)
            t->result = th->result;
        finish(t);
    }
}

int task_exit(struct task *t, int result)
{
    if (t->state != LIVE)
        return CLOSED;
    if (t->replacing)
        return BUSY;
    t->state = EXITING;
    t->result = result;
    if (!t->count)
        finish(t);
    for (struct thread *th = t->threads, *next; th; th = next) {
        next = th->next_member; /* 終了時に現在の要素が外れることがある。 */
        thread_exit(th, result);
    }
    return OK;
}

/*@ requires \valid_read(t) && \valid(result) && \separated(t, result);
    assigns *result;
    ensures \result == OK <==> t->state == EXITED;
    ensures \result == OK ==> *result == t->result;
    ensures \result != OK ==> *result == \old(*result);
*/
int task_result(const struct task *t, int *result)
{
    if (t->state != EXITED)
        return AGAIN;
    *result = t->result;
    return OK;
}

int task_stop(struct task *t, bool stop)
{
    if (t->state != LIVE || t->replacing)
        return BUSY;
    t->stopped = stop;
    if (stop)
        for (struct thread *th = t->threads; th; th = th->next_member) {
            if (th->state == READY)
                queue_remove(th);
            else if (th->state == RUNNING && th->cpu->kick)
                th->cpu->kick(th->cpu);
        }
    return OK;
}

int task_drain(struct task *t, uint32_t *cursor, struct capability *out)
{
    if (t->state != EXITED)
        return BUSY;
    while (*cursor < t->files.count) {
        uint32_t n = (*cursor)++;
        if (t->files.slots[n].cap.object)
            return fd_close(&t->files, n, out);
    }
    return CLOSED;
}

int task_reap(struct task *t, struct factory **last)
{
    if (t->state != EXITED || t->files.count)
        return BUSY;
    /* 終了結果を読むためのFDはTask本体だけを保持する。空間を最後のFDまで
     * 残すと、監視側が生きている限り終了したドライバのMMIOを回収できない。 */
    if (t->space) {
        t->space->task = NULL;
        int error = space_destroy(t->space);
        if (error) {
            t->space->task = t;
            return error;
        }
        t->space = NULL;
    }
    if (!object_dead(&t->object))
        return BUSY;
    return charge_release(&t->body, false, last);
}

int task_replace_begin(struct task *t, struct task *image, uint32_t image_fd,
                       struct thread *caller)
{
    if (t == image || caller->task != t || caller->state != RUNNING ||
        t->job != image->job || t->object.owner != image->object.owner)
        return INVALID;
    if (t->state != LIVE || image->state != LIVE || image->count ||
        t->replacing || image->replacing || caller->exiting)
        return BUSY;
    for (uint32_t i = 0; i < image->files.count; ++i)
        if (image->files.slots[i].cap.object)
            return BUSY;

    struct object *held;
    int error = fd_acquire(&t->files, image_fd, OBJ_TASK, R_MAP | R_CONTROL, &held);
    if (error)
        return error;
    bool matches = held == &image->object;
    object_put(held);
    if (!matches)
        return BAD_FD;
    t->image_key = (struct fd_key){ &t->files, image_fd, t->files.slots[image_fd].generation };

    /* 巻戻し時に以前からの停止要求を解除しない。実行中の兄弟は通常の退避手順で止める。 */
    t->replacement_owner = caller;
    t->image = image;
    t->replacing = image->replacing = true;
    for (struct thread *th = t->threads; th; th = th->next_member)
        if (th->state == READY)
            queue_remove(th);
    return OK;
}

int task_replace_finish(struct task *t, struct task *image, struct thread *caller,
                        bool commit, void (*retire)(struct object *))
{
    if (!t->replacing || t->image != image || t->replacement_owner != caller)
        return INVALID;
    if (commit) {
        if (caller->state != RUNNING || caller->exiting || !image->space)
            return BUSY;
        for (struct thread *th = t->threads; th; th = th->next_member)
            if (th != caller && (th->state == RUNNING || th->state == SAVING))
                return BUSY;
        if (!fd_current(&t->files, t->image_key))
            return BAD_FD;

        /* 失敗し得る検査は交換前に済ませる。旧空間は変換の無効化を確認してからVM側が回収する。 */
        struct address_space *old = t->space;
        t->space = image->space;
        image->space = old;
        t->space->task = t;
        if (old)
            old->task = image;
        for (struct thread *th = t->threads, *next; th; th = next) {
            next = th->next_member;
            if (th != caller)
                thread_exit(th, CANCELLED);
        }
        /* 兄弟の待機と返信を先に取り消せば、FDごとに参照を返せる。
         * ここからは失敗しない。空きFDを含む表全体の退避領域も不要。 */
        for (uint32_t i = 0; i < t->files.count; ++i) {
            struct fd_entry *e = &t->files.slots[i];
            if (!e->cap.object || (!(e->flags & CLOEXEC) && i != t->image_key.number))
                continue;
            struct capability closed;
            if (fd_close(&t->files, i, &closed))
                __builtin_trap();
            struct object *last = cap_drop(&closed);
            if (last && !(last->flags & SYS_MANAGED) && retire)
                retire(last);
        }
        finish(image);
    }
    t->replacement_owner = NULL;
    t->image = NULL;
    t->replacing = image->replacing = false;
    if (!commit && image->handles == image->files.self_count)
        task_exit(image, CANCELLED);
    return OK;
}
