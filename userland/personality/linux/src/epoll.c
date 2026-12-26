#define _GNU_SOURCE
#include "virtual.h"
#include "unix.h"
#include <stdlib.h>
#include <sys/epoll.h>

/* Linux の登録キーは番号と記述の組。番号が再利用されても、別名が
 * 生きている元の記述への通知を新しい FD に渡さない。 */
struct interest {
    struct interest *next;
    struct description *source;
    int index, watch;
    unsigned active;
    unsigned restored;
    int disabled;
    struct epoll_event event;
};

static void detach(struct description *q, struct interest *i)
{
    if (i->watch < 0) {
        return;
    }
    /* cookie は登録自身を指す。解放前に未取得の通知も撤去する。 */
    if (i->watch == i->source->handle) {
        struct pacha_watch_control del = {.operation = PACHA_WATCH_DEL, .fd = i->watch};
        pacha_sys_wait_control(q->handle, del);
    } else {
        pacha_sys_fd_close(i->watch);
    }
    i->watch = -1;
}

static int configure(struct description *q, struct interest *i, unsigned events)
{
    unsigned conditions = stream_conditions(i->source, events);
    if (!conditions) {
        detach(q, i);
        return 0;
    }
    int fd = i->source->handle;
    struct pacha_watch_control req = {
        .operation = i->watch < 0 ? PACHA_WATCH_ADD : PACHA_WATCH_MOD,
        .fd = i->watch < 0 ? fd : i->watch,
        .conditions = conditions,
        .cookie = (uintptr_t)i,
    };
    if (events & EPOLLET) {
        req.flags |= PACHA_EDGE;
    }
    if (events & EPOLLONESHOT) {
        req.flags |= PACHA_ONESHOT;
    }
    int rc = pacha_sys_wait_control(q->handle, req);
    if (rc == PACHA_BUSY && i->watch < 0) {
        /* 同じ記述の別名が既に登録されているときだけ、独立した監視用 FD を持つ。 */
        if (reserve_handles(2)) {
            return -EMFILE;
        }
        req.fd = pacha_sys_fd_dup(fd, (struct pacha_dup){0, PACHA_NO_INHERIT, PACHA_R_WAIT});
        if (req.fd < 0) {
            return -EMFILE;
        }
        rc = pacha_sys_wait_control(q->handle, req);
        if (rc) {
            pacha_sys_fd_close(req.fd);
        }
    }
    if (rc) {
        return -ENOMEM;
    }
    i->watch = req.fd;
    return 0;
}

/* 購読と監視専用の別名は子に継承されない。親の番号を子で閉じると、
 * その番号を使い始めた別の FD を閉じてしまう。 */
void epoll_fork(struct description *q)
{
    q->handle = -1;
    q->wake_tx = -1;
    q->wake_rx = -1;
    q->waiters = 0;
    q->wake_pending = 0;
    for (struct interest *i = q->direct; i; i = i->next) {
        i->watch = -1;
        i->restored = i->active;
    }
}

static int arm(struct description *q)
{
    if (q->handle >= 0) {
        return 0;
    }
    if (reserve_handles(3)) {
        return -EMFILE;
    }
    /* epoll FD は共有するが、Supervisor の通知端は待機する Thread ごとに異なる。 */
    int set = subscription(-1);
    if (set < 0) {
        return set;
    }
    struct pacha_pair wake;
    if (ipc_pair(1, PACHA_R_SEND, PACHA_R_RECV | PACHA_R_WAIT, &wake)) {
        pacha_sys_fd_close(set);
        return -EMFILE;
    }
    struct pacha_watch_control bell = {
        .operation = PACHA_WATCH_ADD,
        .fd = wake.second,
        .conditions = PACHA_READABLE | PACHA_PEER_CLOSED,
    };
    if (pacha_sys_wait_control(set, bell)) {
        pacha_sys_fd_close(wake.first);
        pacha_sys_fd_close(wake.second);
        pacha_sys_fd_close(set);
        return -ENOMEM;
    }
    q->handle = set;
    q->wake_tx = wake.first;
    q->wake_rx = wake.second;
    q->waiters = 0;
    q->wake_pending = 0;
    int rc = 0;
    for (struct interest *i = q->direct; i && !rc; i = i->next) {
        if (!i->disabled) {
            rc = configure(q, i, i->event.events);
        }
    }
    for (struct interest *i = q->local; i && !rc; i = i->next) {
        if (!i->disabled) {
            rc = attach(set, i->source, i->index, i->event.events, PACHA_EDGE);
        }
    }
    if (rc) {
        for (struct interest *i = q->direct; i; i = i->next) {
            detach(q, i);
        }
        pacha_sys_fd_close(wake.first);
        pacha_sys_fd_close(wake.second);
        pacha_sys_fd_close(set);
        q->handle = -1;
        q->wake_tx = -1;
        q->wake_rx = -1;
    }
    return rc;
}

static void remove_interest(struct description *q, struct interest **link)
{
    struct interest *old = *link;
    if (old->source) {
        --old->source->watches;
    }
    detach(q, old);
    *link = old->next;
    free(old);
}

void update_queue(struct description *q, struct description *s, int closing)
{
    struct interest **lists[] = {&q->local, &q->direct};
    for (unsigned k = 0; k < 2; ++k) {
        struct interest **link = lists[k];
        while (*link) {
            struct interest *i = *link;
            if (closing && (q == s || i->source == s)) {
                remove_interest(q, link);
                continue;
            }
            if (i->source == s && i->active) {
                i->active &= peek_ready(s, i->index, i->active);
                i->restored &= i->active;
            }
            link = &i->next;
        }
    }
}

/* 子のイベントは子の epoll_wait だけが消費する。外側には読み取り可能か
 * どうかだけを伝える。登録時にも復元時にも循環を拒否する。 */
static bool nested_loop(struct description *q, struct description *parent, unsigned depth)
{
    if (q == parent || depth > 4) return true;
    for (struct interest *i = q->local; i; i = i->next)
        if (i->source && i->source->kind == QUEUE && nested_loop(i->source, parent, depth + 1))
            return true;
    return false;
}

/* 先読みはこの走査中の連続したソケットだけ。ET、ONESHOT、出力上限の
 * 判定は各登録に到達してから行い、未使用の状態は次の走査に持ち越さない。 */
struct socket_scan {
    unsigned next, count;
    int16_t ready[UNIX_POLL_MAX];
};

static unsigned interest_ready(struct interest *i, struct socket_scan *scan, bool peek)
{
    if (!i->source || i->source->kind != LOCAL_SOCKET)
        return peek ? peek_ready(i->source, i->index, i->event.events)
                    : sample(i->source, i->index, i->event.events);
    if (scan->next == scan->count) {
        int32_t ids[UNIX_POLL_MAX];
        scan->next = scan->count = 0;
        for (struct interest *p = i; p && scan->count < UNIX_POLL_MAX; p = p->next) {
            if (p->disabled) continue;
            if (!p->source || p->source->kind != LOCAL_SOCKET) break;
            ids[scan->count++] = p->source->token;
        }
        unix_poll(ids, scan->count, scan->ready);
    }
    return unix_mask(scan->ready[scan->next++], i->event.events);
}

int epoll_readable(struct description *q)
{
    struct interest *lists[] = {q->direct, q->local};
    for (unsigned k = 0; k < 2; ++k) {
        struct socket_scan scan = {0};
        for (struct interest *i = lists[k]; i; i = i->next) {
            if (i->disabled) continue;
            unsigned got = interest_ready(i, &scan, true);
            if (i->event.events & EPOLLET) got &= ~i->active;
            if (got) return POLLIN;
        }
    }
    return 0;
}

/* native の購読そのものは監視対象にできない。外側が待つ間は末端の
 * FD にも購読して起床し、子の現在の関心集合を再確認する。 */
int epoll_subscribe(int set, struct description *q)
{
    struct interest *lists[] = {q->direct, q->local};
    for (unsigned k = 0; k < 2; ++k) {
        for (struct interest *i = lists[k]; i; i = i->next) {
            if (i->disabled) continue;
            int rc;
            if (k == 0) {
                /* 外側が同じ FD を直接監視している時は cookie を上書きしない。 */
                unsigned mask = stream_conditions(i->source, i->event.events);
                if (!mask) continue;
                struct pacha_watch_control add = {
                    .operation = PACHA_WATCH_ADD, .fd = i->source->handle,
                    .conditions = mask, .flags = PACHA_EDGE,
                };
                rc = pacha_sys_wait_control(set, add);
                if (rc == PACHA_BUSY) continue;
                if (rc) return -ENOMEM;
            } else {
                rc = attach(set, i->source, i->index, i->event.events, PACHA_EDGE);
                if (rc) return rc;
            }
        }
    }
    return 0;
}

static int control(struct description *q, int op, int fd, struct epoll_event *event)
{
    struct description *s = description_for(fd);
    if (!s && native_file(fd) < 0) {
        return -EBADF;
    }
    if (!s && (native_file(fd) >= 3 || !launch_info()->terminal)) {
        return -EPERM;
    }
    /* DRM の仮想ノードはイベント用パイプを poll と同じ経路で監視する。 */
    if (s && (s->kind == MEMFILE || (s->file && !s->drm && !s->file->mounts && !s->file->hostname))) {
        return -EPERM;
    }
    if (s == q) return -EINVAL;
    if (op == EPOLL_CTL_ADD && s && s->kind == QUEUE && nested_loop(s, q, 1))
        return -ELOOP;
    int direct =
        s && !s->file && s->kind != QUEUE && s->kind != SIGNALS && s->kind != FIFO && s->kind != TERMINAL &&
        s->kind != LOCAL_SOCKET && s->kind != NETWORK_SOCKET && s->kind != NETWORK_TUN;
    struct interest **link = direct ? &q->direct : &q->local;
    while (*link && ((*link)->source != s || (*link)->index != fd)) {
        link = &(*link)->next;
    }
    if (op == EPOLL_CTL_DEL) {
        if (!*link) {
            return -ENOENT;
        }
        remove_interest(q, link);
        return 0;
    }
    if (op != EPOLL_CTL_ADD && op != EPOLL_CTL_MOD) {
        return -EINVAL;
    }
    if (!event) {
        return -EFAULT;
    }
    if (op == EPOLL_CTL_ADD && *link) {
        return -EEXIST;
    }
    if (op == EPOLL_CTL_MOD && !*link) {
        return -ENOENT;
    }
    struct interest *i = *link;
    if (!i) {
        i = calloc(1, sizeof *i);
        if (!i) {
            return -ENOMEM;
        }
        i->source = s;
        i->index = fd;
        i->watch = -1;
    }
    int rc = direct ? configure(q, i, event->events)
                    : attach(q->handle, s, fd, event->events, PACHA_EDGE);
    if (rc) {
        if (!*link) {
            free(i);
        }
        return rc;
    }
    if (!*link && s) {
        ++s->watches;
    }
    i->event = *event;
    i->disabled = 0;
    i->active = 0;
    i->restored = 0;
    *link = i;
    /* 別スレッドが待機中のローカル監視対象を追加・再武装した場合、
     * 既に読み取り可能でも新たな変化通知は来ないため待機者を引き戻す。 */
    if (!direct && q->waiters > 0 && q->wake_tx >= 0) {
        q->wake_pending = 1;
        ipc_notify(q->wake_tx, 1);
    }
    return 0;
}

/* 端末、保留シグナル、名前付き FIFO は通知だけでは状態が確定しない。
 * これらだけを再照会し、出力に入らなかった対象を次回の先頭に置く。 */
static int collect_local(struct description *q, struct epoll_event *out, int limit)
{
    int count = 0;
    struct socket_scan scan = {0};
    struct interest **link = &q->local;
    while (*link && count < limit) {
        struct interest *i = *link;
        link = &i->next;
        if (i->disabled) {
            continue;
        }
        unsigned got = interest_ready(i, &scan, false);
        if (i->event.events & EPOLLET) {
            unsigned previous = i->active;
            i->active = got;
            got &= ~previous;
        }
        if (!got) {
            continue;
        }
        out[count++] = (struct epoll_event){.events = got, .data = i->event.data};
        i->disabled = !!(i->event.events & EPOLLONESHOT);
    }
    if (*link && count) {
        struct interest *rest = *link;
        *link = NULL;
        struct interest *tail = rest;
        while (tail->next) {
            tail = tail->next;
        }
        tail->next = q->local;
        q->local = rest;
    }
    return count;
}

static int collect_direct(struct description *q, struct epoll_event *out, int limit,
                          uint64_t end)
{
    struct pacha_event batch[PACHA_BATCH];
    if (limit > PACHA_BATCH) {
        limit = PACHA_BATCH;
    }
    if (!end && !q->direct) {
        return 0;
    }
    /* 状態照会中の通知も端点に残る。待機中だけ自分の端点を購読し、
     * 他の Thread の wait4 や vfork が待つ通知は取り出さない。 */
    struct pacha_watch_control notices = {
        .operation = PACHA_WATCH_ADD, .fd = job_port(),
        .conditions = PACHA_READABLE | PACHA_PEER_CLOSED,
    };
    if (end) {
        if (pacha_sys_wait_control(q->handle, notices)) return -ENOMEM;
        ++q->waiters;
        runtime_unlock();
    }
    int n = pacha_sys_wait_next(q->handle, (struct pacha_value){end}, batch, limit);
    if (end) {
        runtime_lock();
        --q->waiters;
        if (q->wake_pending && q->wake_rx >= 0) {
            uint64_t bits = 0;
            ipc_take(q->wake_rx, 1, 0, &bits);
            q->wake_pending = 0;
        }
        struct pacha_watch_control del = {.operation = PACHA_WATCH_DEL, .fd = notices.fd};
        if (pacha_sys_wait_control(q->handle, del)) return -EIO;
    }
    if (n == PACHA_AGAIN || n == PACHA_TIMEOUT) {
        return 0;
    }
    if (n < 0) {
        return -EIO;
    }
    int count = 0;
    for (int k = 0; k < n; ++k) {
        /* cookie 0 は Supervisor と FIFO の再照会用。 */
        struct interest *i = (void *)(uintptr_t)batch[k].cookie;
        if (!i) {
            continue;
        }
        if (end) {
            /* 待機中に別の Thread が登録を取り消した場合は参照しない。 */
            struct interest *live = q->direct;
            while (live && live != i) {
                live = live->next;
            }
            if (!live) {
                continue;
            }
        }
        unsigned events;
        if (i->source && i->source->kind == INPUT_DEVICE) {
            events = input_ready(i->source, i->event.events);
            if (!events) {
                continue;
            }
        } else {
            events = stream_events(i->source, batch[k].events);
        }
        if (i->event.events & EPOLLET) {
            /* 再登録時に既に報告した状態が通知されても重ねて返さない。 */
            i->active |= events;
            events &= ~i->restored;
            i->restored = 0;
            if (!events) {
                continue;
            }
        }
        out[count++] = (struct epoll_event){.events = events, .data = i->event.data};
        i->disabled = !!(i->event.events & EPOLLONESHOT);
    }
    return count ? count : -EAGAIN;
}

static long operate(struct description *q, registers *r, uint64_t end)
{
    int rc = arm(q);
    if (rc) {
        return rc;
    }
    if (r->rax == SYS_epoll_ctl) {
        return control(q, r->rsi, r->rdx, (void *)r->r10);
    }
    int limit = r->rdx;
    struct epoll_event *out = (void *)r->rsi;
    if (limit <= 0 || (unsigned)limit > INT32_MAX / sizeof *out) {
        return -EINVAL;
    }
    if (!guest_accessible(out, limit * sizeof *out, PACHA_VM_WRITE)) {
        return -EFAULT;
    }
    for (;;) {
        job_clear();
        /* maxevents が 1 でも一方の連続した LT 通知で他方を飢餓させない。 */
        if (q->local_first && q->local) {
            int n = collect_local(q, out, limit);
            if (n) {
                q->local_first = 0;
                return n;
            }
        }
        int n = collect_direct(q, out, limit, 0);
        if (n > 0) {
            q->local_first = 1;
            return n;
        }
        if (n < 0 && n != -EAGAIN) {
            return n;
        }
        if (!q->local_first && q->local) {
            int local = collect_local(q, out, limit);
            if (local) {
                return local;
            }
        }
        /* Supervisor の再照会通知自体は Linux のイベントではない。
         * 通知が続いても期限を守り、再照会の前に他の Thread にも
         * 排他区間に入る機会を与える。 */
        if (!end || (end != PACHA_FOREVER && monotonic_ns() >= end)) {
            /* maxevents が 1 のとき、再照会通知の直後に実イベントが
             * 並んでいることがある。期限後の追加照会は一度に限る。 */
            if (n == -EAGAIN) {
                n = collect_direct(q, out, limit, 0);
                if (n > 0) q->local_first = 1;
                if (n != -EAGAIN) return n;
            }
            return 0;
        }
        if (job_interrupted()) {
            return -EINTR;
        }
        if (n == -EAGAIN) {
            runtime_unlock();
            runtime_lock();
            continue;
        }
        /* 登録済みの子に後から追加された監視先も、待機の前に購読する。 */
        for (struct interest *i = q->local; i; i = i->next) {
            if (i->disabled || !i->source || i->source->kind != QUEUE) continue;
            rc = epoll_subscribe(q->handle, i->source);
            if (rc) return rc;
        }
        n = collect_direct(q, out, limit, end);
        if (n == -EAGAIN) {
            continue;
        }
        if (n > 0) {
            q->local_first = 1;
        }
        return n;
    }
}

long epoll_call(registers *r, uint64_t end)
{
    int fd = r->rdi;
    struct description *q = description_for(fd);
    if (!q || q->kind != QUEUE) {
        return !q && native_file(fd) < 0 ? -EBADF : -EINVAL;
    }
    ++q->refs;
    long result = operate(q, r, end);
    release_stream(q);
    return result;
}

/* 監視キーの番号は、同じ記述を指す生存中の別名と区別する。 */
int stage_interests(struct lprs_arguments *args, struct description *queue, int index)
{
    struct interest *lists[] = {queue->direct, queue->local};
    for (unsigned n = 0; n < 2; ++n) {
        for (struct interest *i = lists[n]; i; i = i->next) {
            int source = i->source ? inherited_index(i->source, INT32_MAX) : i->index;
            if (source < 0) {
                continue;
            }

            struct lprs_inherited record = {
                .record = INHERIT_WATCH,
                .index = index,
                .source = source,
                .token = i->index,
                .events = i->event.events,
                .handle = i->event.data.u64,
                .disabled = i->disabled,
                .active = i->active,
                .kind = n,
            };

            int error = stage_record(args, record, &(struct pacha_message){0});
            if (error) {
                return error;
            }
        }
    }
    return 0;
}

int restore_interest(const struct lprs_inherited *entry)
{
    struct description *queue = description_for(entry->index);
    struct description *source = description_for(entry->source);
    if (!queue || queue->kind != QUEUE || (!source && !entry->kind)) {
        return -EPROTO;
    }
    if (!source && native_file(entry->source) < 0) {
        return 0;
    }

    if (source && source->kind == QUEUE && (!entry->kind || nested_loop(source, queue, 1)))
        return -ELOOP;
    struct interest *watch = calloc(1, sizeof *watch);
    if (!watch) {
        return -ENOMEM;
    }
    if (source) {
        ++source->watches;
    }
    watch->source = source;
    watch->index = entry->token;
    watch->watch = -1;
    watch->event.events = entry->events;
    watch->event.data.u64 = entry->handle;
    watch->disabled = entry->disabled;
    watch->active = entry->active;
    if (!entry->kind && entry->active) {
        watch->restored = entry->active & peek_ready(source, entry->source, entry->active);
    }

    struct interest **list = entry->kind ? &queue->local : &queue->direct;
    watch->next = *list;
    *list = watch;
    return 0;
}
