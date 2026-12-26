#ifndef PACHA_X86_IOMMU_H
#define PACHA_X86_IOMMU_H
#include "pci.h"

struct descriptor { uint64_t lo, hi; };
/* 完了語の値はユニット内だけで一意。別のキューが同じ値を返しても
 * 対象装置の無効化完了やページ返却の根拠にはできない。 */
struct in_flight {
    struct pci_function *owner;
    uint64_t operation, deadline;
    uint32_t token;
};

struct iommu {
    struct in_flight flight;
    uintptr_t direct;
    unsigned levels;
    bool amd;
    bool add_without_invalidation;
    uint64_t leaf_flags;
    struct descriptor *queue;
    unsigned tail;
    uint64_t completion;
    volatile uint64_t *head, *doorbell;
    bool (*ready)(const struct iommu *);
    void (*publish)(struct pci_function *, uint64_t root, uint32_t token, bool live);
};

/* 起動時に各ユニットの担当機能を登録する。キュー操作と各装置の切替は編集区間で直列化する。 */
void iommu_install(struct iommu *, unsigned index, unsigned domains);
bool iommu_prepare(bool coherent);
void iommu_clean(const void *address, size_t bytes);
void iommu_post(struct iommu *, const struct descriptor *, unsigned count);
bool dma_available(void);
#endif
