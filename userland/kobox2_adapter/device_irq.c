/* SPDX-License-Identifier: MIT */
#include "device_irq.h"
#include "../../abi/include/pacha/invoke.h"
#include <errno.h>

/* LinuxのCPU通知はロックの外で行う。受信側が直ちにnextを呼び得る。 */
extern const struct kobox_linux_task_host_operations ph_task_ops;
int ph_notifications_save(uint64_t *);
int ph_notifications_restore(uint64_t);
void ph_lock(atomic_uint *);
void ph_unlock(atomic_uint *);
struct ph_task *ph_thread_create(void *(*)(void *), void *);
int ph_thread_join(void *);
void ph_boot_log_irq_summary(unsigned long, unsigned long, unsigned long);
_Noreturn void ph_fail(const char *, unsigned, uint64_t);
#define PH_OK(x) do { int rc_ = (x); if (rc_) ph_fail(__FILE__, __LINE__, rc_); } while (0)

static int irq_status(int rc)
{
    switch (rc) {
    case PACHA_OK: return 0;
    case PACHA_DENIED: return -EACCES;
    case PACHA_INVALID: return -EINVAL;
    case PACHA_AGAIN: return -EAGAIN;
    case PACHA_BUSY: return -EBUSY;
    case PACHA_NO_MEMORY: return -ENOMEM;
    case PACHA_QUOTA: return -ENOSPC;
    default: return -EIO;
    }
}

enum { ARRIVED = 1, STOP = 2 };

static uint64_t irq_lock(struct ph_irq *irq) {
    uint64_t previous;
    PH_OK(ph_notifications_save(&previous));
    ph_lock(&irq->lock);
    return previous;
}

static void irq_unlock(struct ph_irq *irq, uint64_t previous, bool notify) {
    uint64_t ready = notify ? ph_irq_queue_ready_cpus(&irq->queue) : 0;
    ph_unlock(&irq->lock);
    /* Never hold the port lock across a notification: its receiver needs this
     * same lock in next/ack. A stale CPU doorbell is revalidated by next. */
    for (uint32_t cpu = 0; cpu < irq->config.cpu_count; ++cpu)
        if (ready & (UINT64_C(1) << cpu))
            PH_OK(ph_task_ops.cpu_notify(cpu, KOBOX_LINUX_TASK_DEVICE_IRQ));
    PH_OK(ph_notifications_restore(previous));
}

static int close_fd(int fd)
{
    return irq_status(pacha_invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, fd, NULL, 0, NULL, 0));
}

static int control(struct ph_irq *irq, int op, uint64_t amount)
{
    return pacha_invoke(PACHA_SYS_DEVICE, op, irq->route_fd, &amount, sizeof amount, NULL, 0);
}

static int pause_route(struct ph_irq *irq)
{
    if (!irq->routed) return 0;
    int rc = control(irq, PACHA_DEVICE_QUIESCE, PACHA_IRQ_PAUSE);
    if (rc) return irq_status(rc);
    irq->routed = false;
    irq->held = 0;
    return 0;
}

static int start_route(struct ph_irq *irq)
{
    if (irq->routed) return 0;
    struct pacha_route target = {.endpoint = irq->control_fd, .mask = ARRIVED};
    int rc;
    do {
        rc = pacha_invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_ROUTE, irq->route_fd,
                          &target, sizeof target, NULL, 0);
        if (rc == PACHA_AGAIN)
            pacha_invoke(PACHA_SYS_THREAD, PACHA_THREAD_YIELD, -1, NULL, 0, NULL, 0);
    } while (rc == PACHA_AGAIN);
    if (!rc) irq->routed = true;
    return irq_status(rc);
}

/* 端点の通知は合流する。未確認件数は現在のIRQ FDから読み、旧経路の通知は無視する。
 * INTxはハンドラが原因を消した後のunmaskまで物理線を再開しない。 */
static int sample(struct ph_irq *irq)
{
    if (!irq->routed) return 0;
    int count = control(irq, PACHA_DEVICE_ACK, 0);
    if (count < 0) return irq_status(count);
    if ((uint64_t)count <= irq->held) return 0;
    irq->received_events += count - irq->held;
    if (irq->mode == PACHA_INTX) {
        irq->held = count;
    } else {
        int left = control(irq, PACHA_DEVICE_ACK, count);
        if (left < 0) return irq_status(left);
    }
    return ph_irq_queue_raise(&irq->queue, 0, irq->slots[0].route.cookie);
}

static int allocate_routes(void *context, enum kobox_linux_irq_mode mode,
    uint32_t index, uint32_t count, uint32_t cpu, struct kobox_linux_irq_route *routes)
{
    struct ph_irq *irq = context;
    if (!routes || index || count != 1) return -EINVAL;
    if (mode != KOBOX_IRQ_MANAGED) return -EOPNOTSUPP;
    uint64_t previous = irq_lock(irq);
    int rc = irq->admitted ? ph_irq_queue_reserve(&irq->queue, 0, 1, cpu) : -ENODEV;
    if (!rc) {
        struct pacha_alloc request = {{-1, 0, PACHA_R_CONFIG | PACHA_R_WAIT}, irq->mode};
        int fd = pacha_invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_IRQ, irq->config.device_fd,
                              &request, sizeof request, NULL, 0);
        if (fd < 0) {
            PH_OK(ph_irq_queue_release(&irq->queue, 0, irq->slots[0].route.cookie));
            rc = irq_status(fd);
        } else {
            irq->route_fd = fd;
            /* NVMeは管理キューを作る時点で割込み方式を参照する。Linuxのハンドラが
             * 登録されるまではキュー側で配送をマスクしたままにする。 */
            if (irq->mode != PACHA_INTX) rc = start_route(irq);
            if (rc) {
                PH_OK(close_fd(fd));
                irq->route_fd = -1;
                PH_OK(ph_irq_queue_release(&irq->queue, 0, irq->slots[0].route.cookie));
            } else
                *routes = irq->slots[0].route;
        }
    }
    irq_unlock(irq, previous, false);
    return rc;
}

static int release_route(void *context, uint64_t hwirq, uint64_t cookie)
{
    struct ph_irq *irq = context;
    uint64_t previous = irq_lock(irq);
    struct ph_irq_slot *slot = ph_irq_queue_lookup(&irq->queue, hwirq, cookie);
    int rc = !slot ? -ESTALE : slot->servicing ? -EBUSY : pause_route(irq);
    if (!rc) {
        slot->masked = 1;
        rc = close_fd(irq->route_fd);
        if (!rc) {
            irq->route_fd = -1;
            rc = ph_irq_queue_release(&irq->queue, hwirq, cookie);
        }
    }
    irq_unlock(irq, previous, false);
    return rc;
}

static int mask_route(void *context, uint64_t hwirq, uint64_t cookie, unsigned masked)
{
    struct ph_irq *irq = context;
    uint64_t previous = irq_lock(irq);
    struct ph_irq_slot *slot = ph_irq_queue_lookup(&irq->queue, hwirq, cookie);
    int rc = !slot ? -ESTALE : masked > 1 ? -EINVAL : 0;
    if (!rc && !masked) {
        rc = irq->admitted ? start_route(irq) : -ENODEV;
        if (!rc && irq->held && !slot->pending && !slot->servicing) {
            int left = control(irq, PACHA_DEVICE_ACK, irq->held);
            if (left < 0) rc = irq_status(left);
            else irq->held = 0;
        }
    }
    if (!rc) rc = ph_irq_queue_mask(&irq->queue, hwirq, cookie, masked);
    irq_unlock(irq, previous, !rc);
    return rc;
}

static int ack_route(void *context, uint64_t hwirq, uint64_t cookie) {
    struct ph_irq *irq = context;
    uint64_t previous = irq_lock(irq);
    int result = ph_irq_queue_ack(&irq->queue, hwirq, cookie);
    if (!result) ++irq->acknowledged_events;
    irq_unlock(irq, previous, !result);
    return result;
}

static int quiesce_route(void *context, uint64_t hwirq, uint64_t cookie) {
    struct ph_irq *irq = context;
    uint64_t previous = irq_lock(irq);
    struct ph_irq_slot *slot = ph_irq_queue_lookup(&irq->queue, hwirq, cookie);
    int result = -ESTALE;
    if (slot) {
        result = -EBUSY;
        if (slot->masked && !slot->servicing) {
            result = pause_route(irq);
            if (!result) result = ph_irq_queue_quiesce(&irq->queue, hwirq, cookie);
        }
    }
    irq_unlock(irq, previous, false);
    return result;
}

static int active_route(void *context, uint64_t hwirq, uint64_t cookie, unsigned int *active) {
    struct ph_irq *irq = context;
    uint64_t previous = irq_lock(irq);
    int result = ph_irq_queue_active(&irq->queue, hwirq, cookie, active);
    /* An accepted native edge may precede the collector's next wake. Include
     * it in the pending-state query, not only already queued doorbells. */
    if (!result && irq->routed) {
        result = sample(irq);
        if (!result) result = ph_irq_queue_active(&irq->queue, hwirq, cookie, active);
    }
    irq_unlock(irq, previous, !result);
    return result;
}

static int affinity_route(void *context, uint64_t hwirq, uint64_t cookie, uint32_t cpu) {
    struct ph_irq *irq = context;
    uint64_t previous = irq_lock(irq);
    int result = ph_irq_queue_affinity(&irq->queue, hwirq, cookie, cpu);
    irq_unlock(irq, previous, !result);
    return result;
}

static int retrigger_route(void *context, uint64_t hwirq, uint64_t cookie) {
    struct ph_irq *irq = context;
    uint64_t previous = irq_lock(irq);
    struct ph_irq_slot *slot = ph_irq_queue_lookup(&irq->queue, hwirq, cookie);
    int result = -ESTALE;
    if (slot) result = irq->admitted ?
        ph_irq_queue_raise(&irq->queue, hwirq, cookie) : -ENODEV;
    irq_unlock(irq, previous, !result);
    return result;
}

static int next_event(void *context, uint32_t cpu, struct kobox_linux_irq_event *event) {
    struct ph_irq *irq = context;
    uint64_t previous = irq_lock(irq);
    int result = ph_irq_queue_next(&irq->queue, cpu, event);
    if (!result) ++irq->dispatched_events;
    irq_unlock(irq, previous, false);
    return result;
}

static void *collect_irqs(void *context)
{
    struct ph_irq *irq = context;
    struct pacha_take take = {ARRIVED | STOP, PACHA_FOREVER};
    for (;;) {
        uint64_t bits;
        PH_OK(pacha_invoke(PACHA_SYS_IPC, PACHA_IPC_TAKE, irq->control_fd,
                           &take, sizeof take, &bits, sizeof bits));
        if (bits & STOP) return NULL;
        uint64_t previous = irq_lock(irq);
        PH_OK(sample(irq));
        irq_unlock(irq, previous, true);
    }
}

int ph_irq_init(struct ph_irq *irq, const struct ph_irq_config *config)
{
    if (!irq || !config || irq->config.generation || config->device_fd < 0 ||
        !config->generation || !config->cpu_count || config->cpu_count > KOBOX_LINUX_MEMORY_LOGICAL_CPUS ||
        !config->cookie_sequence) return -EINVAL;
    struct pacha_resource info;
    uint64_t index = PACHA_IRQ_INFO;
    int rc = pacha_invoke(PACHA_SYS_DEVICE, PACHA_DEVICE_INSPECT, config->device_fd,
                          &index, sizeof index, &info, sizeof info);
    if (rc) return irq_status(rc);
    if (info.kind != PACHA_INTERRUPTS || info.id != config->native_device) return -ENODEV;
    if ((info.attributes & PACHA_MSIX) && info.bytes) irq->mode = PACHA_MSIX;
    else if (info.attributes & PACHA_MSI) irq->mode = PACHA_MSI;
    else if (config->allow_intx && (info.attributes & PACHA_INTX)) irq->mode = PACHA_INTX;
    else return -EOPNOTSUPP;

    struct pacha_alloc request = {{-1, 0, PACHA_R_SEND | PACHA_R_WAIT}, 1};
    int endpoint = pacha_invoke(PACHA_SYS_IPC, PACHA_IPC_ENDPOINT, -1,
                                &request, sizeof request, NULL, 0);
    if (endpoint < 0) return irq_status(endpoint);
    irq->config = *config;
    irq->control_fd = endpoint;
    irq->route_fd = -1;
    PH_OK(ph_irq_queue_init(&irq->queue, irq->slots, PH_IRQ_ROUTES,
                            config->cpu_count, config->cookie_sequence));
    irq->host = (struct kobox_linux_irq_host){
        .size = sizeof(irq->host), .context = irq, .managed = 1, .allocate = allocate_routes,
        .release = release_route, .mask = mask_route, .ack = ack_route,
        .quiesce = quiesce_route, .active = active_route, .affinity = affinity_route,
        .retrigger = retrigger_route, .next = next_event,
    };
    irq->admitted = 1;
    irq->collector = ph_thread_create(collect_irqs, irq);
    if (!irq->collector) {
        PH_OK(close_fd(endpoint));
        *irq = (struct ph_irq){0};
        return -ENOMEM;
    }
    return 0;
}

int ph_irq_revoke(struct ph_irq *irq, uint64_t generation)
{
    if (!irq || !irq->config.generation || irq->config.generation != generation) return -ESTALE;
    uint64_t previous = irq_lock(irq);
    irq->admitted = 0;
    irq->slots[0].masked = 1;
    int rc = pause_route(irq);
    irq_unlock(irq, previous, false);
    return rc;
}

int ph_irq_snapshot(struct ph_irq *irq, uint64_t *received,
    uint64_t *dispatched, uint64_t *acknowledged) {
    if (!irq || !received || !dispatched || !acknowledged ||
        !irq->config.generation) return -EINVAL;
    uint64_t previous = irq_lock(irq);
    *received = irq->received_events;
    *dispatched = irq->dispatched_events;
    *acknowledged = irq->acknowledged_events;
    irq_unlock(irq, previous, false);
    return 0;
}

int ph_irq_destroy(struct ph_irq *irq) {
    if (!irq || !irq->config.generation) return -EINVAL;
    uint64_t previous = irq_lock(irq);
    for (unsigned int i = 0; i < PH_IRQ_ROUTES; ++i) {
        if (irq->slots[i].route.cookie) {
            irq_unlock(irq, previous, false);
            return -EBUSY;
        }
    }
    irq->admitted = 0;
    irq->stopping = 1;
    uint64_t stop = STOP;
    PH_OK(pacha_invoke(PACHA_SYS_IPC, PACHA_IPC_NOTIFY, irq->control_fd,
                       &stop, sizeof stop, NULL, 0));
    irq_unlock(irq, previous, false);
    PH_OK(ph_thread_join(irq->collector));
    ph_boot_log_irq_summary(irq->received_events,
        irq->dispatched_events, irq->acknowledged_events);
    PH_OK(close_fd(irq->control_fd));
    *irq = (struct ph_irq){0};
    return 0;
}
