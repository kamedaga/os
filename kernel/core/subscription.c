#include "entry_internal.h"
#include "channel_internal.h"
#include "parallel.h"

/* 登録・撤去は編集区間。FD表の拡張でスロットが移動するので番号だけを保持し、
 * close/置換が古い参照を手放す前に必ず通知元とReady列の両方から外す。
 * 通信中は参加区間が登録の寿命を保証する。通知元→購読→Thread→CPUの順に取得する。 */
struct watch {
    struct charge charge;
    struct sys_subscription *set;
    struct fd_table *table;
    struct object *object;
    struct watch *sibling, *member, **previous;
    struct watch *prev, *next;
    struct pacha_watch_control request;
    uint32_t active, pending;
    bool disabled;
};

int watch_pool_init(struct sys_runtime *rt)
{
    return slab_init(&rt->watches, rt->vm->ram, sizeof(struct watch));
}

static struct watch_list *listeners(struct object *o)
{
    switch (o->type) {
    case OBJ_JOB: return &((struct job *)o)->watches;
    case OBJ_TASK: return &((struct task *)o)->watches;
    case OBJ_THREAD: return &((struct thread *)o)->watches;
    case OBJ_ENDPOINT: return &((struct endpoint *)o)->watches;
    case OBJ_EVENT: case OBJ_TIMER: case OBJ_PIPE_READ: case OBJ_PIPE_WRITE:
        return &((struct io_port *)o)->watches;
    default: return NULL;
    }
}

static void unlink_ready(struct watch *w)
{
    struct sys_subscription *s = w->set;
    if (w->prev) w->prev->next = w->next;
    else s->head = w->next;
    if (w->next) w->next->prev = w->prev;
    else s->tail = w->prev;
    w->prev = w->next = NULL;
}

static void append_ready(struct watch *w)
{
    struct sys_subscription *s = w->set;
    w->prev = s->tail;
    if (s->tail) s->tail->next = w;
    else s->head = w;
    s->tail = w;
}

/* 両方向の端点が別CPUから同じ登録に通知し得る。条件ごとに立上りを記憶し、
 * 既に列にある登録にはビットだけを足す。通知中にメモリは確保しない。 */
static void update(struct watch *w, uint32_t bit, bool on)
{
    struct sys_subscription *s = w->set;
    struct lock_guard guard;
    guard_take(&guard, &s->source.lock, LOCK_SUBSCRIPTION, (uintptr_t)s);
    if (!on) {
        w->active &= ~bit;
        if (w->pending & bit) {
            w->pending &= ~bit;
            if (!w->pending) unlink_ready(w);
        }
    } else if (!w->disabled && !(w->active & bit)) {
        w->active |= bit;
        bool queued = w->pending != 0;
        w->pending |= bit;
        if (!queued) {
            append_ready(w);
            source_notify(&s->waiters, 1, OK, false);
        }
    }
    guard_drop(&guard);
}

/* 同じレベルが続いている間は既に選んだ登録を維持する。立上りでは実際に
 * 待機者のいる購読を優先し、同順位なら前回の続きから選ぶ。 */
enum priority { SKIP, IDLE_SET, WAITING_SET, SELECTED };

static enum priority priority(struct watch *w, uint32_t bit)
{
    struct sys_subscription *s = w->set;
    struct lock_guard guard;
    guard_take(&guard, &s->source.lock, LOCK_SUBSCRIPTION, (uintptr_t)s);
    enum priority result = (w->active & bit) ? SELECTED : w->disabled ? SKIP :
                           s->waiters.first ? WAITING_SET : IDLE_SET;
    guard_drop(&guard);
    return result;
}

/* 通知元のロック下では別の端点を検査できない。複数の条件が同時に
 * 成立しても、編集区間の最後に待機ごとに一度だけ件数を確定する。 */
static void queue_once(struct once_link *link, uint32_t bit)
{
    struct sys_context *c = link->call;
    if (c->recheck_previous || !(c->watches[link - c->links].conditions & bit) ||
        c->thread->wait.state != ARMED)
        return;
    struct sys_context **head = &c->runtime->rechecks;
    c->recheck_next = *head;
    c->recheck_previous = head;
    if (*head) (*head)->recheck_previous = &c->recheck_next;
    *head = c;
}

static void dequeue_once(struct sys_context *c)
{
    if (!c->recheck_previous) return;
    *c->recheck_previous = c->recheck_next;
    if (c->recheck_next) c->recheck_next->recheck_previous = c->recheck_previous;
    c->recheck_previous = NULL;
    c->recheck_next = NULL;
}

void sys_recheck_pending(struct sys_runtime *rt)
{
    while (rt->rechecks) {
        struct sys_context *c = rt->rechecks;
        dequeue_once(c);
        if (c->thread->wait.state == ARMED)
            sys_recheck(c);
    }
}

static void publish(struct watch_list *list, uint32_t bit, bool on)
{
    /* EXITED は入出力を持たない対象だけで使う。切断は未読データと共存する。 */
    unsigned index = WATCH_INPUT;
    if (bit == PACHA_WRITABLE) index = WATCH_OUTPUT;
    if (bit == PACHA_PEER_CLOSED) index = WATCH_CLOSURE;
    if (list->level[index] == on)
        return;
    list->level[index] = on;
    if (on)
        for (struct once_link *l = list->once; l; l = l->next)
            queue_once(l, bit);
    struct watch *choice = NULL;
    enum priority best = SKIP;
    bool passed = false, rotated = false;
    for (struct watch *w = list->first; w; w = w->sibling) {
        if (w->request.conditions & bit) {
            if (!on || !(w->request.flags & PACHA_EXCLUSIVE)) {
                update(w, bit, on);
            } else {
                enum priority rank = priority(w, bit);
                if (rank > best || (rank && rank == best && passed && !rotated)) {
                    choice = w;
                    best = rank;
                    rotated = passed;
                }
            }
        }
        if (w == list->selected[index])
            passed = true;
    }
    if (choice) {
        list->selected[index] = choice;
        update(choice, bit, true);
    }
}

void watch_exit(struct watch_list *list)
{
    publish(list, PACHA_EXITED, true);
}

void watch_publish(struct object *o)
{
    if (o->type == OBJ_ENDPOINT) {
        struct endpoint *e = (struct endpoint *)o;
        uint32_t bits = ipc_conditions(e);
        publish(&e->watches, PACHA_READABLE, bits & PACHA_READABLE);
        publish(&e->peer->watches, PACHA_WRITABLE, bits & PACHA_WRITABLE);
        publish(&e->watches, PACHA_PEER_CLOSED, bits & PACHA_PEER_CLOSED);
    } else {
        struct io_stream *s = ((struct io_port *)o)->stream;
        uint32_t input = io_conditions(&s->read);
        publish(&s->read.watches, PACHA_READABLE, input & PACHA_READABLE);
        if (s->capacity) {
            uint32_t output = io_conditions(&s->write);
            publish(&s->write.watches, PACHA_WRITABLE, output & PACHA_WRITABLE);
            publish(&s->read.watches, PACHA_PEER_CLOSED, input & PACHA_PEER_CLOSED);
            publish(&s->write.watches, PACHA_PEER_CLOSED, output & PACHA_PEER_CLOSED);
        } else {
            publish(&s->read.watches, PACHA_WRITABLE, input & PACHA_WRITABLE);
        }
    }
}

/* 編集区間でのみ変更する。両方向のどちらかに監視が残る間は、
 * 相手側のキューの変化も書込み可能条件に反映する必要がある。 */
static void connect_sources(struct object *o)
{
    if (o->type == OBJ_ENDPOINT) {
        struct endpoint *e = (struct endpoint *)o;
        bool enabled = e->watches.first || e->peer->watches.first ||
                       e->watches.once || e->peer->watches.once;
        e->source.publisher = enabled ? o : NULL;
        e->peer->source.publisher = enabled ? &e->peer->object : NULL;
        if (enabled) {
            watch_publish(o);
            if (e != e->peer) watch_publish(&e->peer->object);
        }
    } else if (o->type >= OBJ_PIPE_READ && o->type <= OBJ_TIMER) {
        struct io_stream *s = ((struct io_port *)o)->stream;
        bool enabled = s->read.watches.first || s->write.watches.first ||
                       s->read.watches.once || s->write.watches.once;
        s->source.publisher = enabled ? &s->read.object : NULL;
        if (enabled) watch_publish(&s->read.object);
    }
}

static void refresh(struct object *o)
{
    /* 常設の登録を変更したときだけ既存の成立条件を再配送する。
     * 一時待機の着脱でEXCLUSIVEの選択をやり直さない。 */
    struct watch_list *list = listeners(o);
    for (unsigned i = 0; i < WATCH_LEVELS; ++i) list->level[i] = false;
    if (o->type == OBJ_JOB) {
        if (((struct job *)o)->info.state == PACHA_JOB_TERMINATED)
            watch_exit(list);
    } else if (o->type == OBJ_TASK || o->type == OBJ_THREAD) {
        if (o->type == OBJ_TASK ? ((struct task *)o)->state == EXITED :
                                  ((struct thread *)o)->state == DEAD)
            watch_exit(list);
    } else {
        connect_sources(o);
    }
}

/* 一時待機中の通信は編集区間へ戻す。これにより複数の通知元が
 * 同じ再検査列を操作しても、通知元同士のロックを入れ子にせずに済む。 */
static uint64_t *observer_count(struct object *o)
{
    if (o->type == OBJ_ENDPOINT)
        return &((struct endpoint *)o)->observers;
    if (o->type >= OBJ_PIPE_READ && o->type <= OBJ_TIMER)
        return &((struct io_port *)o)->stream->observers;
    return NULL;
}

void watch_once_attach(struct sys_context *c)
{
    struct fd_table *t = sys_files(c);
    c->once_table = t;
    for (unsigned i = 0; i < c->in.once.watches.count; ++i) {
        struct object *o = t->slots[c->keys[i].number].cap.object;
        struct once_link **head = &listeners(o)->once;
        struct once_link *l = &c->links[i];
        *l = (struct once_link){c, *head, head};
        if (*head) (*head)->previous = &l->next;
        *head = l;
        ++t->watch_count;
        uint64_t *count = observer_count(o);
        if (count) ++*count;
        connect_sources(o);
    }
}

static void remove_once(struct once_link *l, struct object *o)
{
    *l->previous = l->next;
    if (l->next) l->next->previous = l->previous;
    l->previous = NULL;
    --l->call->once_table->watch_count;
    uint64_t *count = observer_count(o);
    if (count) {
        if (!*count) __builtin_trap();
        --*count;
    }
    connect_sources(o);
}

void watch_once_detach(struct sys_context *c)
{
    dequeue_once(c);
    for (unsigned i = 0; i < c->in.once.watches.count; ++i) {
        /* closeや置換が先に外した番号は既に別の対象を指し得る。 */
        if (c->links[i].previous)
            remove_once(&c->links[i], c->once_table->slots[c->keys[i].number].cap.object);
    }
    c->once_table = NULL;
}

static void reset(struct watch *w)
{
    if (w->pending) unlink_ready(w);
    w->active = w->pending = 0;
    w->disabled = false;
    struct watch_list *list = listeners(w->object);
    for (unsigned i = 0; i < WATCH_LEVELS; ++i)
        if (list->selected[i] == w) list->selected[i] = NULL;
}

static void remove_watch(struct watch **link)
{
    struct watch *w = *link;
    reset(w);
    *link = w->sibling;
    *w->previous = w->member;
    if (w->member) w->member->previous = w->previous;
    --w->table->watch_count;
    refresh(w->object);
    memory_refund(&w->charge);
    if (slab_return(w->set->pool, w)) __builtin_trap();
}

void watch_invalidate(struct fd_table *t, uint32_t fd)
{
    struct object *o = t->slots[fd].cap.object;
    struct watch_list *list = listeners(o);
    if (!list) return;
    /* 単一端点の待機も、同じ対象を指す別のFDや別Taskには波及させない。
     * 閉鎖・置換は編集中なので列の変更はここでの完了処理だけ。 */
    if (o->type == OBJ_ENDPOINT) {
        struct endpoint *e = (struct endpoint *)o;
        for (struct thread *th = e->pollers.first, *next; th; th = next) {
            next = th->link.next;
            if (&th->task->files == t && th->wait.watched_fd == fd)
                wait_complete(th, th->wait.token, CANCELLED);
        }
    }
    /* 旧FDが対象を保持しているうちに、同じ番号の重複登録もすべて外す。 */
    for (struct once_link *l = list->once, *next; l; l = next) {
        next = l->next;
        struct sys_context *c = l->call;
        if (c->once_table == t && c->keys[l - c->links].number == fd) {
            remove_once(l, o);
            wait_complete(c->thread, c->token, CANCELLED);
        }
    }
    struct watch **link = &list->first;
    while (*link) {
        struct watch *w = *link;
        if (w->table == t && (uint32_t)w->request.fd == fd)
            remove_watch(link);
        else
            link = &w->sibling;
    }
}

/* next自身も参照を保持するため、最終FDの閉鎖と本体の解放は別の時点になる。 */
void subscription_handle(struct object *o, bool add)
{
    struct sys_subscription *s = (struct sys_subscription *)o;
    if (add) { ++s->handles; return; }
    if (--s->handles) return;
    source_notify(&s->waiters, 1, CLOSED, true);
    while (s->members) {
        struct watch **link = &listeners(s->members->object)->first;
        while (*link != s->members) link = &(*link)->sibling;
        remove_watch(link);
    }
}

static int control(struct sys_context *c, struct sys_subscription *s)
{
    struct pacha_watch_control q = c->in.watch_control;
    struct fd_table *t = sys_files(c);
    struct fd_key key;
    int error = fd_watch(t, q.fd, &key);
    if (error) return error;
    struct object *o = t->slots[q.fd].cap.object;
    struct watch_list *list = listeners(o);
    if (!list) return INVALID;
    struct watch **link = &list->first;
    while (*link && ((*link)->set != s || (*link)->request.fd != q.fd || (*link)->table != t))
        link = &(*link)->sibling;
    struct watch *w = *link;
    if (q.operation == PACHA_WATCH_DEL) {
        if (q.flags || q.conditions || q.cookie) return INVALID;
        if (!w) return BAD_FD;
        remove_watch(link);
        return OK;
    }
    if (watch_validate(o->type, q.conditions) ||
        (q.flags & ~(PACHA_EDGE | PACHA_ONESHOT | PACHA_EXCLUSIVE)))
        return INVALID;
    if (q.operation == PACHA_WATCH_MOD) {
        if (!w) return BAD_FD;
        reset(w);
    } else if (q.operation == PACHA_WATCH_ADD) {
        if (w) return BUSY;
        if (t->watch_count == UINT32_MAX) return LIMIT;
        void *slot;
        error = slab_take(s->pool, &slot);
        if (error) return error;
        w = slot;
        error = charge_reserve(s->object.owner, (struct budget){sizeof *w, 0}, &w->charge);
        if (!error) error = charge_commit(&w->charge);
        if (error) {
            if (w->charge.state != EMPTY) memory_refund(&w->charge);
            if (slab_return(s->pool, w)) __builtin_trap();
            return error;
        }
        w->set = s;
        w->table = t;
        w->object = o;
        w->previous = &s->members;
        w->member = s->members;
        if (s->members) s->members->previous = &w->member;
        s->members = w;
        *link = w;
        ++t->watch_count;
    } else return INVALID;
    w->request = q;
    refresh(o);
    return OK;
}

static int subscribe(struct sys_context *c)
{
    struct factory *owner;
    int error = sys_factory(c, &c->in.create, OBJ_SUBSCRIPTION, &owner);
    if (error) return error;
    uint32_t fd;
    error = fd_find(sys_files(c), 0, &fd);
    if (error) return error;
    struct sys_node *n = sys_new(c->runtime, OBJ_SUBSCRIPTION);
    if (!n) return NO_MEMORY;
    struct sys_subscription *s = &n->subscription;
    error = charge_reserve(owner, (struct budget){sizeof *s, 0}, &s->body);
    if (!error) error = charge_commit(&s->body);
    if (error) {
        if (s->body.state != EMPTY) memory_refund(&s->body);
        sys_free(c->runtime, n);
        return error;
    }
    object_init(&s->object, OBJ_SUBSCRIPTION, owner);
    s->object.flags = SYS_MANAGED;
    s->pool = &c->runtime->watches;
    s->handles = 1;
    struct capability cap = {&s->object, c->in.create.rights};
    if (fd_install(sys_files(c), fd, &cap, NO_INHERIT)) __builtin_trap();
    return fd;
}

/* 一巡したら打ち切り、同じLT登録が一回の結果を埋め尽くさないようにする。 */
static int64_t next_events(struct sys_context *c, struct sys_subscription *s)
{
    if (!s->handles) return CLOSED;
    if (!s->head) {
        uint64_t deadline = c->in.value.value;
        if (!deadline) return AGAIN;
        int error = source_begin(&s->source, &s->waiters, c->thread, 1, deadline, c->now);
        return error ? error : sys_pending(c);
    }
    struct watch *last = s->tail;
    size_t count = 0;
    while (s->head && count < c->written / sizeof(struct pacha_event)) {
        struct watch *w = s->head;
        unlink_ready(w);
        c->out.events[count++] = (struct pacha_event){w->request.cookie, w->pending, 0};
        if (w->request.flags & PACHA_ONESHOT) w->disabled = true;
        if (w->disabled || (w->request.flags & PACHA_EDGE))
            w->pending = 0;
        else
            append_ready(w);
        if (w == last) break;
    }
    c->written = count * sizeof(struct pacha_event);
    return count;
}

void subscription_abort(struct sys_context *c)
{
    struct sys_subscription *s = (struct sys_subscription *)c->target;
    source_finish(c->thread);
    if (s->head) source_notify(&s->waiters, 1, OK, false);
}

/* 登録変更・取消は編集区間。nextは通知と並行し、空判定から待機登録までを一体にする。 */
int64_t subscription_call(struct sys_context *c)
{
    struct sys_subscription *s = (struct sys_subscription *)c->target;
    switch (c->regs.rdi) {
    case PACHA_WAIT_BIND: return subscribe(c);
    case PACHA_WAIT_CONTROL: return control(c, s);
    case PACHA_WAIT_NEXT: {
        struct source_guard guard;
        source_lock(&s->source, &guard);
        int64_t result = next_events(c, s);
        source_unlock(&guard);
        return result;
    }
    case PACHA_WAIT_CANCEL:
        if (!s->waiters.first) return AGAIN;
        source_notify(&s->waiters, 1, CANCELLED, true);
        return OK;
    default: return INVALID;
    }
}
