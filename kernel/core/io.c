#include "io.h"
#include "channel_internal.h"

static void publish(struct io_stream *s, struct io_port *p, struct factory *f,
                    enum object_type type, uint64_t rights, struct fd_table *t, uint32_t fd)
{
    p->stream = s;
    object_init(&p->object, type, f);
    struct capability cap = { &p->object,
        rights | R_DUP | R_TRANSFER | R_FLAGS | R_INSPECT | R_WAIT };
    fd_publish(t, fd, &cap, 0);
}

struct stream_config {
    uint32_t capacity;
    uint64_t initial;
    bool semaphore;
    struct timer_queue *queue;
};

static int create(struct buddy *b, struct factory *f, struct fd_table *t,
                  struct stream_config config, uint32_t *fd)
{
    uint32_t size = config.capacity;
    unsigned count = size ? 2 : 1;
    int error = fd_reserve(t, fd, count);
    if (error)
        return error;
    void *data;
    error = kernel_alloc(b, f, sizeof(struct io_stream) + size, &data);
    if (error) {
        fd_unreserve(t, fd, count);
        return error;
    }
    struct io_stream *s = data;
    s->capacity = size;
    s->counter = config.initial;
    s->semaphore = config.semaphore;
    s->queue = config.queue;
    if (size) {
        publish(s, &s->read, f, OBJ_PIPE_READ, R_READ, t, fd[0]);
        publish(s, &s->write, f, OBJ_PIPE_WRITE, R_WRITE, t, fd[1]);
    } else if (s->queue) {
        publish(s, &s->read, f, OBJ_TIMER, R_READ | R_CONFIG, t, *fd);
    } else {
        publish(s, &s->read, f, OBJ_EVENT, R_READ | R_WRITE, t, *fd);
    }
    return OK;
}

int io_pipe(struct buddy *b, struct factory *f, struct fd_table *t, uint32_t size, uint32_t fd[2])
{
    return size ? create(b, f, t, (struct stream_config){.capacity = size}, fd) : INVALID;
}

int io_event(struct buddy *b, struct factory *f, struct fd_table *t, uint64_t initial,
             uint32_t mode, uint32_t *fd)
{
    if (initial == UINT64_MAX || (mode != PACHA_EVENT_DRAIN && mode != PACHA_EVENT_SEMAPHORE))
        return INVALID;
    struct stream_config config = {
        .initial = initial,
        .semaphore = mode == PACHA_EVENT_SEMAPHORE,
    };
    return create(b, f, t, config, fd);
}

int io_timer(struct buddy *b, struct factory *f, struct fd_table *t, struct timer_queue *q, uint32_t *fd)
{
    return q ? create(b, f, t, (struct stream_config){.queue = q}, fd) : INVALID;
}

static int readiness(struct io_port *p, bool write)
{
    struct io_stream *s = p->stream;
    if (write) {
        if (p->object.type != OBJ_PIPE_WRITE && p->object.type != OBJ_EVENT)
            return DENIED;
        if (s->read_closed || s->write_closed)
            return CLOSED;
        bool full = s->capacity ? s->used == s->capacity : s->counter == UINT64_MAX - 1;
        return full ? AGAIN : OK;
    }
    if (p->object.type == OBJ_PIPE_WRITE)
        return DENIED;
    if (s->read_closed)
        return CLOSED;
    return s->used || s->counter || s->write_closed ? OK : AGAIN;
}

int io_wait(struct io_port *p, struct thread *th, bool write, uint64_t deadline, uint64_t now)
{
    struct io_stream *s = p->stream;
    struct source_guard g;
    source_lock(&s->source, &g);
    int error = readiness(p, write);
    if (error == AGAIN)
        error = source_begin(&s->source, write ? &s->writers : &s->readers,
                             th, 1, deadline, now);
    else if (!error)
        error = AGAIN;
    source_unlock(&g);
    return error;
}

/*@ requires used <= capacity;
    assigns \nothing;
    ensures \result <= size;
    ensures write ==> \result <= capacity - used;
    ensures !write ==> \result <= used;
*/
static uint32_t pipe_count(bool write, uint32_t capacity, uint32_t used, size_t size)
{
    uint32_t room = write ? capacity - used : used;
    return size < room ? (uint32_t)size : room;
}

static size_t ring(struct io_stream *s, bool write, unsigned char *data, size_t size)
{
    uint32_t count = pipe_count(write, s->capacity, s->used, size);
    uint32_t pos = write ? ((uint64_t)s->head + s->used) % s->capacity : s->head;
    uint32_t first = s->capacity - pos;
    if (first > count)
        first = count;
    if (write) {
        page_copy(s->data + pos, data, first);
        page_copy(s->data, data + first, count - first);
        s->used += count;
    } else {
        page_copy(data, s->data + pos, first);
        page_copy(data + first, s->data, count - first);
        s->head = ((uint64_t)s->head + count) % s->capacity;
        s->used -= count;
    }
    return count;
}

static int counter_io(struct io_stream *s, bool write, const struct io_vec *v, uint32_t count)
{
    /* 読取りでは排他の取得後に非ゼロを確認済み。短い出力で値を失わないよう、
     * 8バイトをすべて返せる場合にだけ、返した値を消費する。 */
    uint64_t value = s->semaphore ? 1 : s->counter;
    size_t total = 0;
    for (uint32_t i = 0; i < count && total < sizeof value; ++i) {
        size_t n = sizeof value - total;
        total += n < v[i].size ? n : v[i].size;
    }
    if (total < sizeof value)
        return INVALID;
    unsigned char *p = (unsigned char *)&value;
    for (uint32_t i = 0; total; ++i) {
        size_t n = total < v[i].size ? total : v[i].size;
        if (write)
            page_copy(p, v[i].data, n);
        else
            page_copy(v[i].data, p, n);
        total -= n;
        p += n;
    }
    if (write && value == UINT64_MAX)
        return INVALID;
    if (write && value >= UINT64_MAX - s->counter)
        return AGAIN;
    if (write) s->counter += value;
    else s->counter -= value;
    return OK;
}

int io_transfer(struct io_port *p, bool write, const struct io_vec *v, uint32_t count, size_t *bytes)
{
    struct io_stream *s = p->stream;
    struct source_guard g;
    *bytes = 0;
    source_lock(&s->source, &g);
    int error = readiness(p, write);
    if (!error && !s->capacity) {
        error = counter_io(s, write, v, count);
        if (!error)
            *bytes = 8;
    } else if (!error) {
        for (uint32_t i = 0; i < count; ++i) {
            if (!v[i].size)
                continue;
            size_t n = ring(s, write, v[i].data, v[i].size);
            *bytes += n;
            if (n < v[i].size)
                break;
        }
    }
    if (*bytes && (!write || s->used || s->counter))
        source_notify(write ? &s->readers : &s->writers, 1, OK, true);
    source_unlock(&g);
    return error;
}

static void unschedule(struct io_stream *s)
{
    if (!s->setting.first)
        return;
    struct io_stream **link = &s->queue->timers;
    while (*link != s)
        link = &(*link)->next;
    *link = s->next;
    s->next = NULL;
}

static void schedule(struct io_stream *s, struct timer_setting setting)
{
    s->setting = setting;
    if (!setting.first)
        return;
    struct io_stream **link = &s->queue->timers;
    while (*link && (*link)->setting.first <= setting.first)
        link = &(*link)->next;
    s->next = *link;
    *link = s;
}

int io_arm(struct io_port *p, const struct timer_setting *setting, struct timer_setting *old)
{
    if (p->object.type != OBJ_TIMER)
        return INVALID;
    struct io_stream *s = p->stream;
    if (setting && setting->first > UINT64_MAX - s->epoch_ns)
        return LIMIT;
    struct source_guard g;
    source_lock(&s->source, &g);
    *old = s->setting;
    if (setting) {
        /* FD転送やThreadの移動後も期限列は作成CPUに残る。既に設定した
         * 割込みでは間に合わない場合だけ、所有CPUに再設定を依頼する。 */
        struct cpu *cpu = s->queue->owner;
        uint64_t next = cpu ? sched_deadline(cpu, s->queue) : UINT64_MAX;
        unschedule(s);
        s->counter = 0;
        schedule(s, *setting);
        if (setting->first && setting->first < next && cpu && cpu->kick)
            cpu->kick(cpu);
    }
    source_unlock(&g);
    return OK;
}

struct io_stream *io_expire(struct timer_queue *q, uint64_t now)
{
    struct io_stream *s = q->timers;
    if (!s || now < s->setting.first)
        return NULL;
    struct source_guard g;
    source_lock(&s->source, &g);
    unschedule(s);
    /* 割込みが遅れても元の位相を維持する。表現可能な最後の期限を越えたら解除する。 */
    uint64_t first = s->setting.first, period = s->setting.period;
    uint64_t ticks = period ? 1 + (now - first) / period : 1;
    s->counter = ticks > UINT64_MAX - s->counter ? UINT64_MAX : s->counter + ticks;
    struct timer_setting next = {0};
    /* 絶対時刻への再変換まで含めて表現可能な期限だけを列に戻す。 */
    if (period && ticks <= (UINT64_MAX - s->epoch_ns - first) / period)
        next = (struct timer_setting){ first + period * ticks, period };
    schedule(s, next);
    source_notify(&s->readers, 1, OK, true);
    source_unlock(&g);
    return s;
}

int io_close(struct io_port *p)
{
    if (!object_dead(&p->object))
        return BUSY;
    struct io_stream *s = p->stream;
    struct source_guard g;
    source_lock(&s->source, &g);
    if (s->queue) {
        unschedule(s);
        s->setting = (struct timer_setting){0};
    }
    if (p == &s->read)
        s->read_closed = true;
    if (!s->capacity || p == &s->write)
        s->write_closed = true;
    source_notify(&s->readers, 1, s->read_closed ? CLOSED : OK, true);
    source_notify(&s->writers, 1, CLOSED, true);
    source_unlock(&g);
    return OK;
}

int io_reap(struct buddy *b, struct io_stream *s)
{
    if (!s->read_closed || !s->write_closed || s->source.attached || s->observers)
        return BUSY;
    kernel_free(b, s);
    return OK;
}
