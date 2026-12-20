#include "local.h"

extern bool console_try(uint8_t byte);
static struct klock lock;
static unsigned char ring[16384];
static uint64_t cursor, sent;
static uint64_t retry = UINT64_MAX;
static bool carriage;
static unsigned stalled;

static void append(const unsigned char *data, size_t size)
{
    for (size_t i = 0; i < size; ++i)
        ring[cursor++ % sizeof ring] = data[i];
}

/* 起動中のBSP専用。シリアルへも直接送る行なので、後続のUART転送から除く。 */
void kernel_record(const unsigned char *data, size_t size)
{
    if (size <= UINT64_MAX - cursor)
        append(data, size);
    sent = cursor;
}

uint64_t console_deadline(void)
{
    return __atomic_load_n(&retry, __ATOMIC_ACQUIRE);
}

/* BSPだけが送信位置を進める。編集権もCPUキューの排他も持たず、UARTが
 * 空いている間だけ進める。改行の途中で満杯になれば、次はLFから再開する。 */
void console_service(void)
{
    uint64_t deadline = console_deadline();
    if (deadline == UINT64_MAX || now() < deadline)
        return;
    struct lock_guard guard;
    guard_take(&guard, &lock, LOCK_RESOURCE, (uintptr_t)&lock);
    if (cursor - sent > sizeof ring) {
        sent = cursor - sizeof ring;
        carriage = false;
    }
    uint64_t start = sent;
    while (sent < cursor && sent - start < 64) {
        uint8_t byte = ring[sent % sizeof ring];
        if (byte == '\n' && !carriage) {
            if (!console_try('\r'))
                break;
            carriage = true;
        }
        if (!console_try(byte))
            break;
        carriage = false;
        ++sent;
    }
    /* 故障したUARTのためだけにCPUを起こし続けない。リングの読取りは継続できる。 */
    stalled = start == sent ? stalled + 1 : 0;
    if (stalled == 32) {
        sent = cursor;
        carriage = false;
        stalled = 0;
    }
    uint64_t next = sent == cursor ? UINT64_MAX : now() + 300000;
    __atomic_store_n(&retry, next, __ATOMIC_RELEASE);
    guard_drop(&guard);
}

static int64_t read_log(const struct sys_context *c)
{
    uint64_t start = c->in.log_read.cursor;
    if (start > cursor)
        return INVALID;
    if (start == cursor)
        return AGAIN;
    struct pacha_log_header header;
    if (c->output.size <= sizeof header)
        return LIMIT;
    uint64_t lost = cursor - start > sizeof ring ? cursor - start - sizeof ring : 0;
    start += lost;
    size_t bytes = c->output.size - sizeof header;
    if (bytes > cursor - start)
        bytes = cursor - start;
    header = (struct pacha_log_header){start + bytes, lost};
    /* ヘッダがページをまたぐ場合も失われた長さと本文を同じ時点で返す。 */
    size_t offset = 0;
    for (unsigned i = 0; i < c->vector_count; ++i) {
        const struct io_vec *v = &c->vectors[i];
        for (size_t j = 0; j < v->size && offset < sizeof header + bytes; ++j, ++offset)
            v->data[j] = offset < sizeof header ? ((unsigned char *)&header)[offset] :
                         ring[(start + (offset - sizeof header)) % sizeof ring];
    }
    return sizeof header + bytes;
}

int64_t log_transfer(struct sys_context *c, bool write)
{
    struct lock_guard guard;
    guard_take(&guard, &lock, LOCK_RESOURCE, (uintptr_t)&lock);
    int64_t result;
    if (write) {
        size_t total = 0;
        for (unsigned i = 0; i < c->vector_count; ++i)
            total += c->vectors[i].size;
        result = LIMIT;
        if (total <= UINT64_MAX - cursor) {
            for (unsigned i = 0; i < c->vector_count; ++i)
                append(c->vectors[i].data, c->vectors[i].size);
            if (console_deadline() == UINT64_MAX) {
                __atomic_store_n(&retry, 0, __ATOMIC_RELEASE);
                kick(&boot_runtime()->scheduler->cpus[0]);
            }
            result = total;
        }
    } else {
        result = read_log(c);
    }
    guard_drop(&guard);
    return result;
}
