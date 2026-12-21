/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../abi/include/pacha/invoke.h"

enum { DEVICE = 3, ENDPOINT = 4, ROUTE = 0 };
static unsigned mode, pending, notifications[2], fail_allocate, retry;
static int routed, stopping, allocated, endpoint, lock_depth;
static uint64_t notice;
static int64_t dispatch(uint64_t group, uint64_t op, int64_t fd, const void *input,
                        uint64_t bytes, void *output, uint64_t capacity)
{
    (void)bytes;
    (void)capacity;
    if (group == PACHA_SYS_FD) {
        assert(op == PACHA_FD_CLOSE);
        if (fd == ROUTE) {
            assert(!routed && allocated);
            allocated = 0;
        } else {
            assert(fd == ENDPOINT && stopping);
            endpoint = 0;
        }
        return 0;
    }
    if (group == PACHA_SYS_THREAD) {
        assert(op == PACHA_THREAD_YIELD);
        return 0;
    }
    if (group == PACHA_SYS_IPC) {
        if (op == PACHA_IPC_ENDPOINT) {
            assert(!endpoint);
            endpoint = 1;
            return ENDPOINT;
        }
        assert(fd == ENDPOINT && endpoint);
        if (op == PACHA_IPC_NOTIFY) {
            notice |= *(const uint64_t *)input;
            return 0;
        }
        assert(op == PACHA_IPC_TAKE && notice && !lock_depth);
        *(uint64_t *)output = notice;
        notice = 2;
        return 0;
    }
    assert(group == PACHA_SYS_DEVICE);
    if (op == PACHA_DEVICE_INSPECT) {
        assert(fd == DEVICE && *(const uint64_t *)input == PACHA_IRQ_INFO);
        *(struct pacha_resource *)output = (struct pacha_resource){
            .id = 7, .kind = PACHA_INTERRUPTS, .attributes = mode, .bytes = 8,
        };
        return 0;
    }
    if (op == PACHA_DEVICE_IRQ) {
        assert(fd == DEVICE && !allocated);
        assert(((const struct pacha_alloc *)input)->amount == mode);
        if (fail_allocate) return PACHA_QUOTA;
        allocated = 1;
        return ROUTE;
    }
    assert(fd == ROUTE && allocated);
    if (op == PACHA_DEVICE_ROUTE) {
        const struct pacha_route *r = input;
        assert(!routed && r->endpoint == ENDPOINT && r->mask == 1);
        if (retry) { --retry; return PACHA_AGAIN; }
        routed = 1;
        return 0;
    }
    assert(routed);
    if (op == PACHA_DEVICE_QUIESCE) {
        assert(*(const uint64_t *)input == PACHA_IRQ_PAUSE);
        routed = 0;
        pending = 0;
        return 0;
    }
    assert(op == PACHA_DEVICE_ACK);
    uint64_t amount = *(const uint64_t *)input;
    assert(amount <= pending);
    pending -= amount;
    return pending;
}

#define pacha_invoke dispatch
#include "../userland/kobox2_adapter/device_irq.c"

static struct ph_irq irq;
static unsigned long summary;
void ph_lock(atomic_uint *lock) { assert(lock && !lock_depth++); }
void ph_unlock(atomic_uint *lock) { assert(lock && lock_depth-- == 1); }
int ph_notifications_save(uint64_t *mask) { *mask = 1; return 0; }
int ph_notifications_restore(uint64_t mask) { assert(mask == 1); return 0; }
_Noreturn void ph_fail(const char *file, unsigned line, uint64_t rc)
{
    fprintf(stderr, "%s:%u IRQ error %ld\n", file, line, (long)rc);
    abort();
}

struct ph_task *ph_thread_create(void *(*entry)(void *), void *context)
{
    assert(entry == collect_irqs && context == &irq);
    return (struct ph_task *)context;
}
int ph_thread_join(void *context)
{
    assert(context == &irq && notice == STOP);
    stopping = 1;
    collect_irqs(&irq);
    return 0;
}
void ph_boot_log_irq_summary(unsigned long got, unsigned long sent, unsigned long ack)
{
    assert(got == summary && sent == 1 && ack == 1);
}
static int notify(uint32_t cpu, enum kobox_linux_task_notification reason)
{
    assert(cpu < 2 && reason == KOBOX_LINUX_TASK_DEVICE_IRQ && !lock_depth);
    ++notifications[cpu];
    return 0;
}
const struct kobox_linux_task_host_operations ph_task_ops = {.cpu_notify = notify};

int main(void)
{
    uint64_t sequence = 0;
    struct ph_irq_config cfg = {
        .device_fd = DEVICE, .native_device = 7, .generation = 8, .cpu_count = 2,
        .cookie_sequence = &sequence,
    };
    mode = PACHA_INTX;
    assert(ph_irq_init(&irq, &cfg) == -EOPNOTSUPP);
    cfg.allow_intx = true;
    for (mode = PACHA_INTX; mode <= PACHA_MSIX; mode <<= 1) {
        stopping = 0;
        assert(!ph_irq_init(&irq, &cfg));
        struct kobox_linux_irq_host *h = &irq.host;
        struct kobox_linux_irq_route r;
        assert(h->managed && h->allocate(&irq, KOBOX_IRQ_MSI, 0, 1, 0, &r) == -EOPNOTSUPP);
        fail_allocate = 1;
        assert(h->allocate(&irq, KOBOX_IRQ_MANAGED, 0, 1, 0, &r) == -ENOSPC);
        fail_allocate = 0;
        retry = 1;
        assert(!h->allocate(&irq, KOBOX_IRQ_MANAGED, 0, 1, 0, &r));
        assert(r.cookie && (routed == (mode != PACHA_INTX)) && allocated && !r.address && !r.data);
        assert(ph_irq_destroy(&irq) == -EBUSY);
        assert(retry == (mode == PACHA_INTX));
        assert(!h->mask(&irq, 0, r.cookie, 0) && routed && !retry);
        summary = pending = mode == PACHA_INTX ? 1 : 3;
        notice = ARRIVED;
        collect_irqs(&irq);
        assert(pending == (mode == PACHA_INTX));
        assert(!h->affinity(&irq, 0, r.cookie, 1) && notifications[1]);
        struct kobox_linux_irq_event event;
        assert(h->next(&irq, 0, &event) == -EAGAIN);
        assert(!h->next(&irq, 1, &event) && event.cookie == r.cookie);
        assert(h->release(&irq, 0, r.cookie) == -EBUSY);
        assert(!h->mask(&irq, 0, r.cookie, 1));
        assert(!h->ack(&irq, 0, r.cookie));
        assert(pending == (mode == PACHA_INTX));
        assert(!h->mask(&irq, 0, r.cookie, 0) && !pending);
        assert(!h->mask(&irq, 0, r.cookie, 1));
        assert(!h->quiesce(&irq, 0, r.cookie) && !routed);
        assert(!h->release(&irq, 0, r.cookie) && !allocated);
        uint64_t stale = r.cookie;
        assert(!h->allocate(&irq, KOBOX_IRQ_MANAGED, 0, 1, 0, &r));
        assert(r.cookie != stale && h->ack(&irq, 0, stale) == -ESTALE);
        notice = ARRIVED;
        collect_irqs(&irq);
        assert(h->next(&irq, 0, &event) == -EAGAIN);
        assert(ph_irq_revoke(&irq, 9) == -ESTALE);
        assert(!ph_irq_revoke(&irq, 8));
        assert(h->mask(&irq, 0, r.cookie, 0) == -ENODEV);
        assert(!h->release(&irq, 0, r.cookie));
        notice = 0;
        assert(!ph_irq_destroy(&irq) && !endpoint);
    }
    puts("PASS managed IRQ delivery, affinity, INTx ACK ordering and stale notifications");
}
