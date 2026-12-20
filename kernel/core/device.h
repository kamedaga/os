#ifndef PACHA_DEVICE_H
#define PACHA_DEVICE_H
#include "fd.h"
#include "dma.h"
#include "../../abi/include/pacha/device.h"

/* 1機能に1ベクタを固定する。割込み前半が参照する表は起動時に確定し、
 * FDの寿命と独立している。空き状態でも遅着した割込みを安全に捨てられる。 */
#define DEVICE_SLOTS 128
struct device_slot {
    struct pacha_resource info, bars[6];
    struct pacha_range table, pending;
    uint32_t modes, entries;
    struct device *owner, *irq, *pool;
    const struct dma_ops *dma;
    bool held, dirty;
    uint32_t generation;
    uint64_t count;
};

/* 装置制御は編集区間で直列化する。失敗時にも未確認の装置を再公開しない。
 * routeは旧ベクタの排出中にAGAINを返す。resumeはレベル割込みの再開専用。 */
struct device_ops {
    int (*claim)(struct device_slot *);
    int (*release)(struct device_slot *);
    int (*access)(struct device_slot *, const struct pacha_access *, uint64_t *);
    bool (*drained)(struct device_slot *);
    int (*route)(struct device_slot *, uint64_t line);
    int (*mask)(struct device_slot *, uint64_t line);
    int (*resume)(struct device_slot *);
};
struct device_bus {
    struct object root;
    const struct device_ops *ops;
    struct device_slot *keyboard;
    struct device_slot *slots[DEVICE_SLOTS];
    unsigned count;
    bool pending, dma_pending;
    uint64_t operation;
};

enum device_kind { DEVICE_OWNER, DEVICE_MMIO, DEVICE_IRQ, DEVICE_POOL, DEVICE_MAP };
struct device {
    struct object object;
    struct charge body;
    struct sys_runtime *runtime;
    struct device_slot *slot;
    enum device_kind kind;
    uint32_t children;
    bool retired;
    struct pacha_range range;
    union {
        struct { uint64_t line, mask; struct endpoint *endpoint; };
        struct dma_domain domain;
        struct dma_mapping mapping;
    };
};

int device_install(struct sys_runtime *, struct device_bus *, struct fd_table *, uint32_t fd);
bool device_reap(struct device_bus *, struct device *);
void device_unmap(struct device *);
int device_mapping(const struct capability *, uint64_t offset, uint64_t length,
                   unsigned ceiling, bool private);
bool device_contains(uint64_t start, uint64_t bytes, uint64_t address, uint64_t length);

/* raiseだけが割込み前半から呼ばれる。配送と経路の変更は同じ編集区間で保護する。 */
void device_raise(struct device_bus *, unsigned index);
void device_deliver(struct device_bus *);
void device_disconnect(struct device_bus *, struct endpoint *);
int device_route(struct device_bus *, struct device *, struct endpoint *, uint64_t mask);
int64_t device_ack(struct device_bus *, struct device *, uint64_t count);
int device_pause(struct device_bus *, struct device *);
#endif
