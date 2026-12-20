#include "local.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static struct cpu cpu;
static struct scheduler scheduler = {.cpus = &cpu};
static struct sys_runtime runtime = {.scheduler = &scheduler};
static struct lock_guard *held;
static unsigned kicks, available, sent;
static uint64_t time_ns;
static unsigned char serial[32];

extern void kernel_record(const unsigned char *, size_t);
uint64_t now(void) { return time_ns; }
struct sys_runtime *boot_runtime(void) { return &runtime; }
void kick(struct cpu *dest) { assert(dest == &cpu); ++kicks; }

void guard_take(struct lock_guard *g, struct klock *lock, enum lock_rank rank, uint64_t id)
{
    assert(!held && lock && rank == LOCK_RESOURCE && id == (uintptr_t)lock);
    held = g;
}

void guard_drop(struct lock_guard *g)
{
    assert(held == g);
    held = NULL;
}

bool console_try(uint8_t byte)
{
    assert(held);
    if (!available)
        return false;
    --available;
    assert(sent < sizeof serial);
    serial[sent++] = byte;
    return true;
}

static int64_t output(unsigned char *p, size_t n)
{
    struct io_vec parts[] = {{p, 1}, {p + 1, n - 1}};
    struct sys_context c = {.vectors = parts, .vector_count = 2};
    return log_transfer(&c, true);
}

static int64_t input(unsigned char *p, size_t n, uint64_t start)
{
    /* 非整列の末尾にヘッダの先頭3バイトだけが収まる場合を再現する。 */
    struct io_vec parts[] = {{p, 3}, {p + 3, n - 3}};
    struct sys_context c = {.vectors = parts, .vector_count = 2, .output.size = n};
    c.in.log_read.cursor = start;
    return log_transfer(&c, false);
}

int main(void)
{
    static const unsigned char banner[] = "[00000.000] Welcome to the PachaOS Microkernel!\n";
    kernel_record(banner, sizeof banner - 1);
    assert(console_deadline() == UINT64_MAX);
    unsigned char msg[] = "X\nY";
    assert(output(msg, 3) == 3 && kicks == 1);
    available = 2;
    console_service();
    assert(sent == 2 && !memcmp(serial, "X\r", 2));
    available = 2;
    console_service();
    assert(sent == 2);
    time_ns = console_deadline();
    console_service();
    assert(sent == 4 && !memcmp(serial, "X\r\nY", 4) && console_deadline() == UINT64_MAX);

    /* UARTが応答しなくても、未読部分の上書きと読取り位置は独立している。 */
    unsigned char data[20000], out[20000];
    for (unsigned i = 0; i < sizeof data; ++i)
        data[i] = i % 251;
    assert(output(data, sizeof data) == sizeof data && kicks == 2);
    for (unsigned i = 0; i < 32; ++i) {
        time_ns = console_deadline();
        assert(time_ns != UINT64_MAX);
        console_service();
    }
    assert(console_deadline() == UINT64_MAX && sent == 4);
    struct pacha_log_header h;
    memset(out, 0xaa, sizeof out);
    assert(input(out, sizeof h, 0) == LIMIT && out[0] == 0xaa);
    assert(input(out, sizeof out, 0) == sizeof h + 16384);
    memcpy(&h, out, sizeof h);
    assert(h.next == sizeof data + (sizeof banner - 1) + 3 && h.lost == h.next - 16384);
    assert(!memcmp(out + sizeof h, data + sizeof data - 16384, 16384));
    assert(out[sizeof h + 16384] == 0xaa);
    assert(input(out, sizeof out, h.next) == AGAIN);
    assert(input(out, sizeof out, h.next + 1) == INVALID);
    assert(output(msg, 3) == 3 && kicks == 3);
    available = 4;
    console_service();
    assert(sent == 8 && !memcmp(serial + 4, "X\r\nY", 4) && !held);
    puts("Log wraparound, partial UART progress and retry recovery tests passed");
}
