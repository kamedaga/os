/* Modern VirtIO PCI input for the two functions in the North QEMU profile.
 * Device mappings and IRQ routes live for the lifetime of this service task. */
#include "service.h"
#include <pacha/native.h>
#include <pachaos/start.h>
#include <errno.h>
#include <stdio.h>
#include <stddef.h>
#include <string.h>

enum { PAGE = 4096, N = 64, COMMON = 1, NOTIFY = 2, CONFIG = 4 };
struct descriptor { uint64_t address; uint32_t length; uint16_t flags, next; };
struct input_event { uint16_t type, code; int32_t value; };
struct queue {
    struct descriptor desc[N];
    struct { uint16_t flags, index, ring[N], unused; } avail;
    struct {
        uint16_t flags, index;
        struct { uint32_t id, length; } ring[N];
    } used;
    struct input_event data[N];
};
_Static_assert(sizeof(struct queue) <= PAGE, "input DMA layout");

struct device {
    int fd, route;
    struct source *source;
    volatile uint8_t *common, *config, *notify;
    uint32_t multiplier, notify_bytes;
    volatile uint16_t *kick;
    volatile struct queue *queue;
    uint16_t consumed;
    inputd_input_event_t frame[N];
    unsigned count;
};
static struct device devices[INPUT_DEVICES];

static int pci(int fd, unsigned offset, uint32_t *value)
{
    struct pacha_access a = {.space = PACHA_PCI_CONFIG, .offset = offset, .width = 4};
    struct pacha_value v;
    int rc = pacha_sys_device_access(fd, a, &v);
    if (!rc) *value = v.value;
    return rc;
}

/* Map only the common, notify and device configuration pages. The MSI-X
 * table is managed by the kernel and must not be mapped by inputd. */
static int capabilities(struct device *d)
{
    uint32_t head;
    int rc = pci(d->fd, 0x34, &head);
    if (rc) return rc;
    unsigned pos = head & 255;
    for (int i = 0; pos && i < 48; ++i) {
        if (pos < 64 || pos % 4) return -EPROTO;
        uint32_t h, bar, off, len;
        unsigned cap = pos;
        if ((rc = pci(d->fd, cap, &h))) return rc;
        pos = (h >> 8) & 255;
        unsigned type = h >> 24;
        if ((h & 255) != 9 || (type != COMMON && type != NOTIFY && type != CONFIG)) continue;
        unsigned size = type == NOTIFY ? 20 : 16;
        if (((h >> 16) & 255) < size || cap + size > 256) return -EPROTO;
        if ((rc = pci(d->fd, cap+4, &bar)) || (rc = pci(d->fd, cap+8, &off)) ||
            (rc = pci(d->fd, cap+12, &len))) return rc;
        bar &= 255;
        if (bar >= 6 || off % PAGE || len < (type == COMMON ? 56 : type == CONFIG ? 136 : 2))
            return -EPROTO;
        struct pacha_resource r;
        rc = pacha_sys_device_inspect(d->fd, (struct pacha_value){bar}, &r);
        if (rc) return rc;
        if (r.kind != PACHA_MMIO_BAR || (uint64_t)off + PAGE > r.bytes) return -EPROTO;
        struct pacha_mmio map = {{-1, 0, PACHA_R_READ | PACHA_R_WRITE}, {r.start + off, PAGE}, PACHA_UC};
        int view = pacha_sys_device_mmio(d->fd, map);
        if (view < 0) return view;
        void *ptr = input_map(view, PAGE);
        pacha_sys_fd_close(view);
        if (!ptr) return -ENOMEM;
        if (type == COMMON) d->common = ptr;
        if (type == CONFIG) d->config = ptr;
        if (type == NOTIFY) {
            d->notify = ptr;
            d->notify_bytes = len < PAGE ? len : PAGE;
            if ((rc = pci(d->fd, cap+16, &d->multiplier))) return rc;
        }
    }
    return !pos && d->common && d->notify && d->config ? 0 : -EPROTO;
}

static unsigned query(volatile uint8_t *cfg, unsigned select, unsigned sub, void *out, unsigned size)
{
    cfg[0] = select;
    cfg[1] = sub;
    unsigned n = cfg[2];
    if (n > size) n = size;
    for (unsigned i = 0; i < n; i++) ((uint8_t *)out)[i] = cfg[8+i];
    return n;
}

static int identify(struct device *d, struct source *source, unsigned index)
{
    struct input_identity *id = &source->id;
    if (query(d->config, 3, 0, id, 8) != 8) return -EPROTO;
    query(d->config, 1, 0, id->name, sizeof id->name - 1);
    query(d->config, 0x10, 0, &id->properties, sizeof id->properties);
    if (!query(d->config, 0x11, 1, id->keys, sizeof id->keys)) return -ENODEV;
    id->types = 3; /* EV_SYN and EV_KEY */
    if (query(d->config, 0x11, 2, &id->relative, sizeof id->relative)) id->types |= 4;
    if (index == INPUT_KEYBOARD) return (id->keys[0] & (1u << 30)) ? 0 : -ENODEV;
    if (!(id->keys[4] & (1u << 16))) return -ENODEV; /* BTN_LEFT */
    if ((id->relative & 3) == 3) return 0;

    struct input_position *pos = &source->position;
    if (!query(d->config, 0x11, 3, &pos->axes, sizeof pos->axes) || pos->axes != 3)
        return -ENODEV;
    for (unsigned axis = 0; axis < 2; ++axis) {
        struct input_axis *range = &pos->range[axis];
        if (query(d->config, 0x12, axis, range, sizeof *range) != sizeof *range ||
            range->minimum >= range->maximum)
            return -EPROTO;
    }
    id->types |= 1u << 3; /* EV_ABS */
    return 0;
}

#define REG(d, offset, type) (*(volatile type *)((d)->common + (offset)))
#define R8(d, offset) REG(d, offset, uint8_t)
#define R16(d, offset) REG(d, offset, uint16_t)
#define R32(d, offset) REG(d, offset, uint32_t)

static int negotiate(struct device *d)
{
    R8(d, 20) = 0;
    if (R8(d, 20)) return -EBUSY;
    R8(d, 20) = 1;
    R8(d, 20) = 3;
    R32(d, 0) = 1;
    /* VERSION_1 and ACCESS_PLATFORM. Only IOVAs may be sent to the device. */
    if ((R32(d, 4) & 3) != 3) return -ENOTSUP;
    R32(d, 8) = 0;
    R32(d, 12) = 0;
    R32(d, 8) = 1;
    R32(d, 12) = 3;
    R8(d, 20) = 11;
    return R8(d, 20) == 11 ? 0 : -EPROTO;
}

static void address(struct device *d, unsigned offset, uint64_t iova)
{
    R32(d, offset) = iova;
    R32(d, offset+4) = iova >> 32;
}

static int queues(struct device *d)
{
    struct pacha_alloc alloc = {{-1, 0, PACHA_R_DMA | PACHA_R_CONFIG}, 2 * PAGE};
    int pool = pacha_sys_device_pool(d->fd, alloc);
    if (pool < 0) return pool;
    struct pacha_buffer buffer = {{{-1, 0, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_DMA},
                                    2 * PAGE}, PAGE};
    int mem = pacha_sys_device_buffer(d->fd, buffer);
    if (mem < 0) return mem;
    struct pacha_dma_source src = {mem, 2, 0};
    struct pacha_dma map = {{-1, 0, PACHA_R_CONFIG}, {(uintptr_t)&src, 1}, PACHA_BIDIRECTIONAL, 0};
    struct pacha_dma_result dma;
    int rc = pacha_sys_device_map(pool, map, &dma);
    if (rc) return rc;
    d->queue = input_map(mem, 2 * PAGE);
    pacha_sys_fd_close(mem);
    if (!d->queue) return -ENOMEM;
    volatile struct queue *q = d->queue;
    for (unsigned i = 0; i < N; i++) {
        q->desc[i].address = dma.iova + offsetof(struct queue, data) + i * sizeof q->data[0];
        q->desc[i].length = sizeof q->data[0];
        q->desc[i].flags = 2; /* device writable */
        q->avail.ring[i] = i;
    }
    __atomic_store_n(&q->avail.index, N, __ATOMIC_RELEASE);
    /* Queue 1 is the status queue. Keep it empty until LEDs are supported. */
    for (unsigned i = 0; i < 2; i++) {
        R16(d, 22) = i;
        if (R16(d, 24) < N || R16(d, 28)) return -EPROTO;
        R16(d, 24) = N;
        if (!i) {
            R16(d, 26) = 0;
            if (R16(d, 26) != 0) return -EIO;
            uint64_t offset = (uint64_t)R16(d, 30) * d->multiplier;
            if (offset % 2 || offset + 2 > d->notify_bytes) return -EPROTO;
            d->kick = (volatile uint16_t *)(d->notify + offset);
        }
        uint64_t base = dma.iova + i * PAGE;
        address(d, 32, base);
        address(d, 40, base + offsetof(struct queue, avail));
        address(d, 48, base + offsetof(struct queue, used));
        R16(d, 28) = 1;
    }
    return 0;
}

static int start(struct device *d, struct source *s)
{
    struct pacha_alloc alloc = {{-1, 0, PACHA_R_CONFIG | PACHA_R_WAIT}, PACHA_MSIX_ENTRY(0)};
    d->route = pacha_sys_device_irq(d->fd, alloc);
    if (d->route < 0) return d->route;
    s->irq = pacha_sys_ipc_endpoint((struct pacha_alloc){{-1, 0, PACHA_R_SEND | PACHA_R_WAIT}, 1});
    if (s->irq < 0) return s->irq;
    int rc = queues(d);
    if (rc) return rc;
    struct pacha_route route = {.endpoint = s->irq, .mask = 1};
    do rc = pacha_sys_device_route(d->route, route); while (rc == PACHA_AGAIN);
    if (rc) return rc;
    do rc = pacha_sys_device_enable(d->fd, (struct pacha_value){1}); while (rc == PACHA_AGAIN);
    if (rc) return rc;
    R8(d, 20) = 15;
    *d->kick = 0;
    return 0;
}

int input_sources(struct source sources[INPUT_DEVICES])
{
    struct pacha_table_info table;
    int rc = pacha_sys_fd_table((struct pacha_value){48}, &table);
    if (rc) return rc;
    for (unsigned i = 0; i < INPUT_DEVICES; ++i) {
        struct device *d = devices + i;
        d->source = sources + i;
        d->fd = i == INPUT_KEYBOARD ? PACHA_BOOT_KEYBOARD : PACHA_BOOT_MOUSE;
        const char *stage = "PCI";
        rc = capabilities(d);
        if (!rc) { stage = "features"; rc = negotiate(d); }
        if (!rc) { stage = "identity"; rc = identify(d, &sources[i], i); }
        if (!rc) { stage = "queues"; rc = start(d, &sources[i]); }
        if (rc) {
            fprintf(stderr, "inputd: device %u %s failed (%d)\n", i, stage, rc);
            return rc;
        }
        fprintf(stderr, "inputd: event%u %s ready\n", i, sources[i].id.name);
    }
    return 0;
}

int input_drain(struct source *s)
{
    struct device *d = s == devices[INPUT_KEYBOARD].source ?
                       &devices[INPUT_KEYBOARD] : &devices[INPUT_POINTER];
    if (s != d->source) return -ENODEV;
    struct pacha_value bits;
    int rc = pacha_sys_ipc_take(s->irq, (struct pacha_take){1, 0}, &bits);
    if (rc) return rc == PACHA_AGAIN || rc == PACHA_TIMEOUT ? 0 : rc;
    int count = pacha_sys_device_ack(d->route, (struct pacha_value){0});
    if (count < 0) return count;
    if (count) {
        rc = pacha_sys_device_ack(d->route, (struct pacha_value){count});
        if (rc < 0) return rc;
    }
    volatile struct queue *q = d->queue;
    /* MSI-X arrivals can merge. Consume one snapshot and return buffers
     * only after copying every event, including a split SYN_REPORT frame. */
    uint16_t end = __atomic_load_n(&q->used.index, __ATOMIC_ACQUIRE);
    if ((uint16_t)(end - d->consumed) > N) return -EPROTO;
    if (end == d->consumed) return 0;
    uint64_t seen = 0;
    uint32_t notify_mask = 0;
    while (d->consumed != end) {
        unsigned slot = d->consumed % N;
        unsigned id = q->used.ring[slot].id;
        if (id >= N || q->used.ring[slot].length != sizeof(struct input_event) ||
            (seen & (UINT64_C(1) << id))) return -EPROTO;
        seen |= UINT64_C(1) << id;
        struct input_event e = q->data[id];
        if (d->count == N) return -EOVERFLOW;
        d->frame[d->count++] = (inputd_input_event_t){.type=e.type, .code=e.code, .value=e.value};
        if (!e.type && !e.code) {
            input_frame(s, d->frame, d->count, &notify_mask);
            d->count = 0;
        }
        q->avail.ring[slot] = id;
        d->consumed++;
    }
    input_notify(notify_mask);
    __atomic_store_n(&q->avail.index, (uint16_t)(end + N), __ATOMIC_RELEASE);
    if (!(__atomic_load_n(&q->used.flags, __ATOMIC_ACQUIRE) & 1u))
        *d->kick = 0;
    return 0;
}
