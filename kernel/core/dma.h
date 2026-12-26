#ifndef PACHA_DMA_H
#define PACHA_DMA_H
#include "pages.h"
#include "../../abi/include/pacha/device.h"

struct device;
struct device_slot;
struct sys_context;
struct sys_runtime;

/* 最初の2MiBを空け、未設定のアドレス0への転送を常に拒否する。 */
#define DMA_BASE UINT64_C(0x200000)
#define DMA_BATCH_BYTES UINT64_C(0x200000)
#define DMA_MAX_ALIGNMENT UINT64_C(0x200000)
_Static_assert(DMA_BASE % DMA_MAX_ALIGNMENT == 0, "DMA base must support all IOVA alignments");

enum dma_state { DMA_OFF, DMA_STARTING, DMA_ON, DMA_STOPPING, DMA_HELD };
struct dma_domain {
    enum dma_state state;
    uint64_t start_id, stop_id, limit;
    struct device *maps;
    /* 稼働中の無効化完了までは対象と操作番号を固定する。NULLなら追加分の公開。 */
    struct device *removing;
    uint64_t update_id;
    void *tables;
};
struct dma_mapping {
    struct device *next;
    struct page_pin *pins;
    uint32_t count, sources;
    bool published;
    struct shared_memory *memory[PACHA_BATCH];
    enum pacha_direction direction;
};

/* 全表切替時だけバスマスタを遮断する。DMA_ONでは葉だけ更新する。switch_tableはNULLで遮断表へ戻し、
 * 無効化が完了した操作番号を返す。未完了なら待たずにAGAINを返す。
 * masterは変換の確定後にだけ呼び、MSIとDMAの送信許可を合成する。 */
struct dma_ops {
    /* 変換表がDMA_BASEから表せる長さ。実際の表はpool作成時の要求量で課金する。 */
    uint64_t window_bytes;
    size_t (*bytes)(const struct device_slot *, uint64_t limit);
    int (*switch_table)(struct device_slot *, const struct dma_domain *, uint64_t op, uint64_t *done);
    int (*master)(struct device_slot *, bool active);
    void (*retry)(void);
};
int dma_attach(struct sys_context *, struct device *);
int dma_enable(struct device_slot *, bool enable);
int dma_detach(struct device *, bool last);
bool dma_held(const struct device_slot *);
bool dma_pending(const struct sys_runtime *);
void dma_service(struct sys_runtime *);
#endif
