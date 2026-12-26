#include "ipc.h"
#include "channel_internal.h"

int ipc_open(struct buddy *ram, struct factory *f, struct fd_table *t, uint32_t capacity,
             bool pair, uint32_t numbers[2])
{
    if (!capacity)
        return INVALID;
    unsigned count = pair ? 2 : 1;
    int error = fd_reserve(t, numbers, count);
    if (error)
        return error;
    struct endpoint *ends[2];
    for (unsigned i = 0; i < count; ++i) {
        void *p;
        error = kernel_alloc(ram, f, sizeof(struct endpoint) + capacity * sizeof(struct ipc_slot), &p);
        if (error) {
            if (i)
                kernel_free(ram, ends[0]);
            fd_unreserve(t, numbers, count);
            return error;
        }
        struct endpoint *e = ends[i] = p;
        object_init(&e->object, OBJ_ENDPOINT, f);
        e->capacity = capacity;
        for (uint32_t j = 0; j < capacity; ++j) {
            e->slots[j].async.next = e->free;
            e->free = &e->slots[j].async;
        }
    }
    for (unsigned i = 0; i < count; ++i) {
        ends[i]->peer = ends[count - 1 - i];
        struct capability cap = { &ends[i]->object,
            R_SEND | R_CALL | R_RECV | R_WAIT | R_DUP | R_TRANSFER | R_FLAGS | R_INSPECT };
        fd_publish(t, numbers[i], &cap, 0);
    }
    return OK;
}

struct ipc_message ipc_words(uint64_t first, uint64_t second)
{
    struct ipc_message m = { .size = 16 };
    page_copy(m.data, &first, 8);
    page_copy(m.data + 8, &second, 8);
    return m;
}

/*@ assigns \nothing;
    ensures \result != 0 <==> (cap.bytes <= 64 && cap.fds <= 4 &&
                                size <= cap.bytes && count <= cap.fds);
*/
static bool ipc_fits(struct ipc_capacity cap, uint32_t size, uint32_t count)
{
    return cap.bytes <= IPC_BYTES && cap.fds <= IPC_FDS &&
           size <= cap.bytes && count <= cap.fds;
}

static void rollback(struct ipc_node *n)
{
    /* 元表が各参照を保持しているため、ここでは最終解放が発生しない。 */
    while (n->count)
        cap_drop(&n->caps[--n->count]);
}

static int pack(struct ipc_node *n, struct fd_table *t, const struct ipc_message *m)
{
    if (m->size > IPC_BYTES || m->count > IPC_FDS)
        return LIMIT;
    for (uint32_t i = 0; i < m->count; ++i) {
        int error = fd_transfer(t, m->fd[i], m->rights[i], &n->caps[i]);
        if (error) {
            rollback(n);
            return error;
        }
        ++n->count;
    }
    page_copy(n->data, m->data, m->size);
    n->size = m->size;
    return OK;
}

static void deliver(struct ipc_node *n, struct fd_table *t, const uint32_t *numbers,
                    struct ipc_result *out)
{
    struct ipc_message *m = &out->message;
    m->size = n->size;
    page_copy(m->data, n->data, n->size);
    m->count = n->count;
    for (uint32_t i = 0; i < n->count; ++i) {
        m->fd[i] = numbers[i];
        m->rights[i] = n->caps[i].rights;
        fd_publish(t, numbers[i], &n->caps[i], 0);
    }
    n->count = 0;
}

static void enqueue(struct endpoint *e, struct ipc_node *n)
{
    n->prev = e->tail;
    n->next = NULL;
    if (e->tail)
        e->tail->next = n;
    else
        e->head = n;
    e->tail = n;
    /* 最初の受信者の容量が不足しても別の受信者が先頭を引き取れる。 */
    source_notify(&e->receivers, UINT64_MAX, OK, true);
    source_notify(&e->pollers, PACHA_READABLE, 1, true);
}

static void remove_node(struct endpoint *e, struct ipc_node *n)
{
    if (n->prev)
        n->prev->next = n->next;
    else
        e->head = n->next;
    if (n->next)
        n->next->prev = n->prev;
    else
        e->tail = n->prev;
    if (!n->caller) {
        n->next = e->free;
        e->free = n;
    }
}

int ipc_send(struct endpoint *from, struct fd_table *t, const struct ipc_message *m)
{
    struct endpoint *e = from->peer;
    struct source_guard g;
    source_lock(&e->source, &g);
    struct ipc_node *n = e->free;
    int error = e->closed ? CLOSED : !n ? AGAIN : pack(n, t, m);
    if (!error) {
        e->free = n->next;
        enqueue(e, n);
    }
    source_unlock(&g);
    return error;
}

int ipc_call(struct endpoint *from, struct thread *th, const struct ipc_message *m,
             struct ipc_capacity cap, struct ipc_result *out, uint64_t deadline, uint64_t now)
{
    struct ipc_call *c = &th->call;
    if (th->wait.state != IDLE || c->request.count)
        return BUSY;
    *out = (struct ipc_result){ .reply_fd = -1 };
    if (!ipc_fits(cap, 0, 0))
        return LIMIT;
    struct fd_table *t = &th->task->files;
    int error = fd_reserve(t, c->reserved, cap.fds);
    if (error)
        return error;
    struct endpoint *e = from->peer;
    struct source_guard g;
    source_lock(&e->source, &g);
    error = e->closed ? CLOSED : pack(&c->request, t, m);
    if (!error)
        error = source_begin(&e->source, NULL, th, 0, deadline, now);
    if (!error) {
        c->endpoint = e;
        c->token = th->wait.token;
        c->capacity = cap;
        c->result = out;
        c->request.caller = th;
        enqueue(e, &c->request);
    } else {
        rollback(&c->request);
        fd_unreserve(t, c->reserved, cap.fds);
    }
    source_unlock(&g);
    return error;
}

static struct reply_slot *available(struct endpoint *e)
{
    for (uint32_t i = 0; i < e->capacity; ++i)
        if (object_dead(&e->slots[i].reply.object))
            return &e->slots[i].reply;
    return NULL;
}

static int receive_locked(struct endpoint *e, struct fd_table *t,
                          struct ipc_capacity cap, struct ipc_result *out)
{
    struct ipc_node *n = e->head;
    if (e->closed)
        return CLOSED;
    if (!n)
        return AGAIN;
    if (!ipc_fits(cap, n->size, n->count))
        return LIMIT;
    struct reply_slot *r = n->caller ? available(e) : NULL;
    if (n->caller && !r)
        return LIMIT;
    uint32_t numbers[IPC_FDS + 1];
    int error = fd_reserve(t, numbers, n->count + (r != NULL));
    if (error)
        return error;

    /* ここからは失敗しない。返信権は期限後もFDが残り得るのでThread内には置かない。 */
    if (r) {
        struct ipc_call *c = &n->caller->call;
        object_init(&r->object, OBJ_REPLY, e->object.owner);
        r->endpoint = e;
        r->caller = n->caller;
        r->token = c->token;
        r->reserved_fds = c->capacity.fds;
        c->reply = r;
        c->result->flags |= IPC_DELIVERED;
        struct capability reply = { &r->object, R_REPLY };
        fd_publish(t, numbers[n->count], &reply, NO_INHERIT);
        out->reply_fd = numbers[n->count];
    }
    deliver(n, t, numbers, out);
    remove_node(e, n);
    return OK;
}

static int arm_locked(struct endpoint *e, uint64_t mask, const struct ipc_wait *wait)
{
    if (!wait || !wait->deadline)
        return AGAIN;
    struct wait_queue *q = mask ? &e->notifications : &e->receivers;
    int error = source_begin(&e->source, q, wait->thread, mask ? mask : UINT64_MAX,
                             wait->deadline, wait->now);
    return error ? error : IPC_WAITING;
}

int ipc_receive(struct endpoint *e, struct fd_table *t, struct ipc_capacity cap,
                struct ipc_result *out, const struct ipc_wait *wait)
{
    *out = (struct ipc_result){ .reply_fd = -1 };
    struct source_guard g;
    source_lock(&e->source, &g);
    int error = receive_locked(e, t, cap, out);
    if (error == AGAIN)
        error = arm_locked(e, 0, wait);
    source_unlock(&g);
    return error;
}

/* 配送済みなら古いFDから呼出元への経路だけを断つ。未配送の要求だけを
 * キューから外すため、配送の事実は返信でも取消でも変更しない。 */
/*@ requires \valid(c);
    requires c->reply != \null ==> \valid(c->reply) && \separated(c, c->reply);
    assigns c->endpoint, c->reply, c->reply[0 .. (c->reply == \null ? -1 : 0)].caller
            \from \nothing;
    ensures c->endpoint == \null && c->reply == \null;
    ensures \old(c->reply) != \null ==> (\old(c->reply))->caller == \null;
    ensures \result != 0 <==> \old(c->reply) != \null;
*/
static bool detach_reply(struct ipc_call *c)
{
    struct reply_slot *r = c->reply;
    if (r)
        r->caller = NULL;
    c->endpoint = NULL;
    c->reply = NULL;
    return r != NULL;
}

void ipc_cancel_locked(struct thread *th)
{
    struct ipc_call *c = &th->call;
    struct endpoint *e = c->endpoint;
    if (!detach_reply(c))
        remove_node(e, &c->request);
    fd_unreserve(&th->task->files, c->reserved, c->capacity.fds);
}

void ipc_abandon(struct object *o)
{
    struct reply_slot *r = (struct reply_slot *)o;
    struct source_guard g;
    source_lock(&r->endpoint->source, &g);
    if (r->caller)
        source_complete(r->caller, r->token, CLOSED);
    source_unlock(&g);
}

static int reply_locked(struct reply_slot *r, struct fd_table *t, const struct ipc_message *m)
{
    struct thread *th = r->caller;
    if (!th || th->wait.state != ARMED || th->wait.token != r->token)
        return CLOSED;
    struct ipc_call *c = &th->call;
    if (!ipc_fits(c->capacity, m->size, m->count))
        return LIMIT;
    struct ipc_node n = {0};
    int error = pack(&n, t, m);
    if (error)
        return error;

    struct fd_table *dest = &th->task->files;
    detach_reply(c);
    deliver(&n, dest, c->reserved, c->result);
    fd_unreserve(dest, c->reserved + m->count, c->capacity.fds - m->count);
    return source_complete(th, r->token, OK);
}

int ipc_reply(struct fd_table *t, uint32_t number, const struct ipc_message *m)
{
    if (number >= t->count || !t->slots[number].cap.object)
        return BAD_FD;
    struct capability cap = t->slots[number].cap;
    if (cap.object->type != OBJ_REPLY || cap.rights != R_REPLY)
        return DENIED;
    struct reply_slot *r = (struct reply_slot *)cap.object;
    struct source_guard g;
    source_lock(&r->endpoint->source, &g);
    int error = reply_locked(r, t, m);
    source_unlock(&g);
    if (!error) {
        fd_close(t, number, &cap);
        object_put(cap.object);
    }
    return error;
}

int ipc_reply_receive(struct endpoint *e, struct fd_table *t, uint32_t number,
                      const struct ipc_message *m, struct ipc_capacity cap, struct ipc_result *out,
                      const struct ipc_wait *wait)
{
    int error = ipc_reply(t, number, m);
    if (error) {
        *out = (struct ipc_result){ .reply_fd = -1 };
        return error;
    }
    error = ipc_receive(e, t, cap, out, wait);
    out->flags |= IPC_REPLIED;
    return error;
}

int ipc_notify(struct endpoint *from, uint64_t bits)
{
    struct endpoint *e = from->peer;
    struct source_guard g;
    source_lock(&e->source, &g);
    if (!e->closed) {
        e->pending |= bits;
        source_notify(&e->notifications, bits, OK, true);
        if (bits)
            source_notify(&e->pollers, PACHA_READABLE, 1, true);
    }
    int error = e->closed ? CLOSED : OK;
    source_unlock(&g);
    return error;
}

/*@ requires \valid(pending);
    assigns *pending;
    ensures \result == (\old(*pending) & mask);
    ensures *pending == (\old(*pending) & (UINT64_MAX ^ mask));
*/
static uint64_t consume_bits(uint64_t *pending, uint64_t mask)
{
    uint64_t taken = *pending & mask;
    *pending &= (UINT64_MAX ^ mask);
    return taken;
}

int ipc_take(struct endpoint *e, uint64_t mask, uint64_t *bits, const struct ipc_wait *wait)
{
    if (!mask)
        return INVALID;
    struct source_guard g;
    source_lock(&e->source, &g);
    *bits = e->closed ? 0 : consume_bits(&e->pending, mask);
    int error = e->closed ? CLOSED : *bits ? OK : arm_locked(e, mask, wait);
    source_unlock(&g);
    return error;
}

bool ipc_discard(struct thread *th, struct capability *out)
{
    struct ipc_node *n = &th->call.request;
    if (th->call.endpoint || !n->count)
        return false;
    *out = n->caps[--n->count];
    n->caps[n->count] = (struct capability){0};
    return true;
}

static void close_side(struct endpoint *e)
{
    struct source_guard g;
    source_lock(&e->source, &g);
    e->closed = true;
    source_notify(&e->receivers, UINT64_MAX, CLOSED, true);
    source_notify(&e->notifications, UINT64_MAX, CLOSED, true);
    source_notify(&e->pollers, PACHA_PEER_CLOSED, 1, true);
    for (struct ipc_node *n = e->head, *next; n; n = next) {
        next = n->next;
        if (n->caller)
            source_complete(n->caller, n->caller->call.token, CLOSED);
    }
    for (uint32_t i = 0; i < e->capacity; ++i) {
        struct reply_slot *r = &e->slots[i].reply;
        if (r->caller)
            source_complete(r->caller, r->token, CLOSED);
    }
    source_unlock(&g);
}

void ipc_shutdown(struct endpoint *e)
{
    /* 対のどちらが先に消えても、反対方向の返信待ちを残さない。
     * 寿命を保護したまま片側ずつ閉じ、二つの端点ロックの入れ子を避ける。 */
    close_side(e);
    if (e->peer != e)
        close_side(e->peer);
}

bool ipc_drain(struct endpoint *e, struct capability *out)
{
    if (!e->closed)
        return false;
    while (e->head) {
        struct ipc_node *n = e->head;
        if (n->count) {
            *out = n->caps[--n->count];
            return true;
        }
        remove_node(e, n);
    }
    return false;
}

static bool drained(struct endpoint *e)
{
    if (!e->closed || e->head || e->source.attached || e->observers || !object_dead(&e->object))
        return false;
    for (uint32_t i = 0; i < e->capacity; ++i)
        if (!object_dead(&e->slots[i].reply.object))
            return false;
    return true;
}

int ipc_reap(struct buddy *ram, struct endpoint *e)
{
    if (!drained(e) || !drained(e->peer))
        return BUSY;
    if (e != e->peer)
        kernel_free(ram, e->peer);
    kernel_free(ram, e);
    return OK;
}
