#include "service.h"
#include <pacha/capsule.h>
#include <pacha/channel.h>
#include <pachaos/start.h>
#include <errno.h>
#include <stdio.h>
#include <time.h>

enum { CONTROL = 5, MAX_READERS = 32 };
static int events;
static struct source devices[INPUT_DEVICES];
static struct reader {
    struct source *source;
    struct input_stream *stream;
    int writer;
    uint64_t tail, cookie;
} readers[MAX_READERS];

void *input_map(int fd, size_t bytes)
{
    unsigned rw = PACHA_VM_READ | PACHA_VM_WRITE;
    struct pacha_mapping map = {.source = fd, .address = 0x60000000, .bytes = bytes,
        .protection = rw, .ceiling = rw, .placement = PACHA_HINT};
    struct pacha_value address;
    struct pacha_list list = {(uintptr_t)&map, 1};
    if (pacha_sys_memory_map(PACHA_LIBC_SELF, list, &address, 1)) return NULL;
    return (void *)address.value;
}

static int watch(int fd, unsigned conditions, uint64_t cookie)
{
    return pacha_sys_wait_control(events, (struct pacha_watch_control){
        .operation = PACHA_WATCH_ADD, .fd = fd, .conditions = conditions, .cookie = cookie});
}

static void release(struct reader *r)
{
    /* Closing the writer removes its watch. Cookies never name a recycled
     * slot, even when a close and another OPEN arrive in the same batch. */
    pacha_sys_fd_close(r->writer);
    struct pacha_range range = {(uintptr_t)r->stream, INPUTD_RING_BYTES};
    pacha_sys_memory_unmap(PACHA_LIBC_SELF, range);
    *r = (struct reader){0};
}

static int subscribe(unsigned index, struct pacha_message *reply)
{
    static uint64_t sequence = INPUT_DEVICES;
    if (index >= INPUT_DEVICES) return -ENODEV;
    struct reader *r = NULL;
    for (unsigned i = 0; i < MAX_READERS; ++i)
        if (!readers[i].stream) { r = readers + i; break; }
    if (!r || sequence == UINT64_MAX) return -ENFILE;

    /* Reserve the ring, both pipe ends, and enough space for the next
     * request even if it carries unrelated capabilities. */
    struct pacha_table_info table;
    if (pacha_sys_fd_table((struct pacha_value){0}, &table)) return -ENFILE;
    if (table.free < 3 + 1 + PACHA_IPC_FDS &&
        pacha_sys_fd_table((struct pacha_value){table.capacity + PACHA_BATCH}, &table))
        return -ENFILE;
    const unsigned shared = PACHA_R_TRANSFER | PACHA_R_INSPECT | PACHA_R_READ;
    struct pacha_alloc alloc = {{-1, 0, shared | PACHA_R_WRITE}, INPUTD_RING_BYTES};
    int memory = pacha_sys_memory_create(alloc);
    if (memory < 0) return -ENOMEM;
    struct pacha_pair pair;
    struct pacha_pair_create pipe = {{{-1, 0, shared | PACHA_R_WAIT}, 1},
                                      PACHA_R_WRITE | PACHA_R_WAIT};
    if (pacha_sys_io_pipe(pipe, &pair)) {
        pacha_sys_fd_close(memory);
        return -ENFILE;
    }
    int result = -ENOMEM;
    struct input_stream *stream = input_map(memory, INPUTD_RING_BYTES);
    if (stream) {
        *r = (struct reader){devices + index, stream, pair.second, 0, ++sequence};
        stream->identity = r->source->id;
        stream->position = r->source->position;
        memcpy(stream->pressed, r->source->pressed, sizeof stream->pressed);
        if (!watch(pair.second, PACHA_PEER_CLOSED, r->cookie) &&
            !ipc_attach(reply, pair.first, shared | PACHA_R_WAIT) &&
            !ipc_attach(reply, memory, shared | PACHA_R_WRITE))
            return 0;
        release(r);
    } else {
        pacha_sys_fd_close(pair.second);
    }
    pacha_sys_fd_close(memory);
    pacha_sys_fd_close(pair.first);
    reply->count = 0;
    return result;
}

static int receive_open(void)
{
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {PACHA_IPC_BYTES, PACHA_IPC_FDS, 0};
    int rc = ipc_receive(CONTROL, limit, &box);
    if (rc) return rc == PACHA_AGAIN ? 0 : rc;
    const struct pacha_message *m = &box.delivery.message;
    struct pacha_message reply = {.size = sizeof(int)};
    int result = -EINVAL;
    if (m->size == sizeof(struct input_open) && !m->count) {
        struct input_open request;
        memcpy(&request, m->data, sizeof request);
        result = subscribe(request.index, &reply);
    }
    memcpy(reply.data, &result, sizeof result);
    ipc_reply(&box, &reply);
    /* Even when the caller died before reply, dropping our last read end
     * causes PEER_CLOSED and reclaims the private subscription. */
    for (unsigned i = 0; i < reply.count; ++i) pacha_sys_fd_close(reply.fd[i]);
    ipc_release(&box);
    return 0;
}

void input_notify(uint32_t notify_mask)
{
    while (notify_mask) {
        unsigned i = (unsigned)__builtin_ctz(notify_mask);
        notify_mask &= notify_mask - 1;
        struct reader *r = readers + i;
        if (!r->stream) continue;
        char byte = 1;
        struct pacha_range range = {(uintptr_t)&byte, 1};
        pacha_sys_io_write(r->writer, (struct pacha_list){(uintptr_t)&range, 1});
    }
}

void input_frame(struct source *source, inputd_input_event_t *frame, unsigned n,
                 uint32_t *notify_mask)
{
    uint16_t pressed_dirty = 0;
    uint8_t pos_dirty = 0;
    for (unsigned i = 0; i < n; ++i) {
        unsigned code = frame[i].code;
        if (frame[i].type == 3 && code < 2 && source->position.axes) {
            source->position.value[code] = frame[i].value;
            pos_dirty |= (uint8_t)(1u << code);
        }
        if (frame[i].type != 1 || code >= 768) continue;
        unsigned word = code / 64;
        uint64_t bit = UINT64_C(1) << (code % 64);
        uint64_t prev = source->pressed[word];
        uint64_t next = frame[i].value ? (prev | bit) : (prev & ~bit);
        if (next != prev) {
            source->pressed[word] = next;
            pressed_dirty |= (uint16_t)(1u << word);
        }
    }
    struct timespec mono = {0}, real = {0};
    int have_mono = 0, have_real = 0;
    for (unsigned i = 0; i < MAX_READERS; ++i) {
        struct reader *r = readers + i;
        if (r->source != source) continue;
        struct input_stream *stream = r->stream;
        int clock = __atomic_load_n(&stream->clock_id, __ATOMIC_ACQUIRE);
        struct timespec *t;
        if (clock == CLOCK_MONOTONIC) {
            if (!have_mono) { clock_gettime(CLOCK_MONOTONIC, &mono); have_mono = 1; }
            t = &mono;
        } else {
            if (!have_real) { clock_gettime(CLOCK_REALTIME, &real); have_real = 1; }
            t = &real;
        }
        for (unsigned j = 0; j < n; ++j) {
            frame[j].seconds = t->tv_sec;
            frame[j].microseconds = t->tv_nsec / 1000;
        }
        if (pressed_dirty) {
            for (uint16_t m = pressed_dirty; m; m &= (uint16_t)(m - 1)) {
                unsigned j = (unsigned)__builtin_ctz(m);
                __atomic_store_n(&stream->pressed[j], source->pressed[j], __ATOMIC_RELEASE);
            }
        }
        if (pos_dirty) {
            for (unsigned j = 0; j < 2; ++j)
                if (pos_dirty & (1u << j))
                    __atomic_store_n(&stream->position.value[j], source->position.value[j], __ATOMIC_RELEASE);
        }
        /* Only the producer owns tail. A full pipe already signals readiness
         * and must never stall the other readers or the device queue. */
        if (inputd_ring_publish(&stream->ring, &r->tail, frame, n)) {
            if (notify_mask) {
                *notify_mask |= UINT32_C(1) << i;
            } else {
                char byte = 1;
                struct pacha_range range = {(uintptr_t)&byte, 1};
                pacha_sys_io_write(r->writer, (struct pacha_list){(uintptr_t)&range, 1});
            }
        }
    }
}

static int serve(void)
{
    int rc = input_sources(devices);
    if (rc) return rc;
    events = pacha_sys_wait_bind((struct pacha_create){-1, 0, PACHA_R_CONTROL | PACHA_R_WAIT});
    if (events < 0) return events;
    rc = watch(CONTROL, PACHA_READABLE, 0);
    for (unsigned i = 0; !rc && i < INPUT_DEVICES; ++i)
        rc = watch(devices[i].irq, PACHA_READABLE, i+1);
    if (!rc) rc = capsule_ready();
    while (!rc) {
        struct pacha_event batch[PACHA_BATCH];
        int n = pacha_sys_wait_next(events, (struct pacha_value){PACHA_FOREVER}, batch, PACHA_BATCH);
        if (n == PACHA_CANCELLED || n == PACHA_AGAIN) continue;
        if (n < 0) return n;
        for (int i = 0; i < n && !rc; ++i) {
            uint64_t cookie = batch[i].cookie;
            if (!cookie) rc = receive_open();
            else if (cookie <= INPUT_DEVICES) rc = input_drain(&devices[cookie - 1]);
            else for (unsigned j = 0; j < MAX_READERS; ++j)
                if (readers[j].cookie == cookie) release(&readers[j]);
        }
    }
    return rc;
}

int main(void)
{
    int rc = serve();
    fprintf(stderr, "inputd: service stopped (%d)\n", rc);
    return !!rc;
}
