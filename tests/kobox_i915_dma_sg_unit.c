/* SPDX-License-Identifier: GPL-2.0-only */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#define SZ_4M (4u << 20)
#define PAGE_ALIGNED(a) (((a) & 4095) == 0)
#define DMA_ATTR_SKIP_CPU_SYNC 1u
#define DMA_ATTR_NO_KERNEL_MAPPING 2u
#define PCI_VENDOR_ID_INTEL 0x8086
#define PCI_BASE_CLASS_DISPLAY 3
#define GFP_NOWAIT 0
#define __GFP_NOWARN 0
#define struct_size(p, f, n) (sizeof(*p) + sizeof(*(p)->f) * (n))
#define kzalloc(n, gfp) calloc(1, n)
#define kfree free
struct device { unsigned vendor, class; };
#define dev_is_pci(d) true
#define to_pci_dev(d) (d)
#define dev_is_dma_coherent(d) true
enum dma_data_direction { DMA_BIDIRECTIONAL };
struct scatterlist {
    unsigned offset, length, dma_len;
    unsigned long dma_address;
    unsigned page;
    struct scatterlist *next;
};
struct sg_table { struct scatterlist *sgl; };
#define sg_dma_address(s) ((s)->dma_address)
#define sg_dma_len(s) ((s)->dma_len)
#define sg_page(s) ((s)->page)
#define sg_next(s) ((s)->next)
#define sg_dma_is_swiotlb(s) false
#define is_pci_p2pdma_page(p) false
#define for_each_sg(s, e, n, i) for ((e)=(s), (i)=0; (i)<(unsigned)(n); ++(i), (e)=sg_next(e))
static void sg_set_page(struct scatterlist *sg, unsigned page, unsigned length, unsigned offset)
{
    sg->page = page;
    sg->length = length;
    sg->offset = offset;
}
static int sg_alloc_table(struct sg_table *table, int n, unsigned flags)
{
    (void)flags;
    table->sgl = calloc(n, sizeof(*table->sgl));
    assert(table->sgl);
    for (int i = 0; i + 1 < n; ++i) table->sgl[i].next = &table->sgl[i+1];
    return 0;
}
static void sg_free_table(struct sg_table *table) { free(table->sgl); }

struct xarray { unsigned long key; void *value; };
#define DEFINE_XARRAY(name) struct xarray name
#define xa_empty(x) (!(x)->value)
static bool reject_insert;
static int xa_insert(struct xarray *xa, unsigned long key, void *value, unsigned flags)
{
    (void)flags;
    assert(!xa->value);
    if (reject_insert) return -ENOMEM;
    xa->key = key;
    xa->value = value;
    return 0;
}
static void *xa_erase(struct xarray *xa, unsigned long key)
{
    if (key != xa->key) return NULL;
    void *value = xa->value;
    xa->value = NULL;
    return value;
}

#include "i915_dma_sg.inc"

static int calls, fail_call, maps, unmaps;
static const unsigned attrs = DMA_ATTR_SKIP_CPU_SYNC | DMA_ATTR_NO_KERNEL_MAPPING;
int __real_iommu_dma_map_sg(struct device *dev, struct scatterlist *sg, int n,
                           enum dma_data_direction dir, unsigned long flags)
{
    (void)dev; (void)dir;
    assert(flags == attrs);
    ++calls;
    if (calls == fail_call) return -EIO;
    if (n > 4) return -ENOMEM;
    unsigned length = 0;
    for (int i=0; i<n; ++i) length += sg[i].length;
    sg->dma_len = length;
    sg->dma_address = (sg->page + 1ul) << 20;
    ++maps;
    return 1;
}
void __real_iommu_dma_unmap_sg(struct device *dev, struct scatterlist *sg, int n,
                              enum dma_data_direction dir, unsigned long flags)
{
    (void)dev; (void)dir; (void)flags;
    unsigned length = 0;
    for (int i=0; i<n; ++i) length += sg[i].length;
    assert(sg->dma_address == (sg->page + 1ul) << 20 && sg->dma_len == length);
    ++unmaps;
}
static void exercise(int failure, bool reject)
{
    struct device dev = {PCI_VENDOR_ID_INTEL, PCI_BASE_CLASS_DISPLAY << 16};
    struct sg_table original;
    /* One extra entry verifies the caller can pass a prefix of a table. */
    sg_alloc_table(&original, 11, 0);
    for (unsigned i=0; i<11; ++i)
        sg_set_page(&original.sgl[i], i, 1u << 20, 0);
    original.sgl[10].dma_len = 123;
    calls = maps = unmaps = 0;
    fail_call = failure;
    reject_insert = reject;
    int result = __wrap_iommu_dma_map_sg(&dev, original.sgl, 10, DMA_BIDIRECTIONAL, attrs);
    if (failure || reject) {
        assert(result == -ENOMEM && xa_empty(&i915_split_lists));
        assert(maps == (reject ? 3 : failure == 4 ? 1 : 0));
    } else {
        assert(result == 3 && original.sgl[0].dma_len == (2u << 20) &&
               original.sgl[1].dma_len == SZ_4M && original.sgl[2].dma_len == SZ_4M);
        assert(original.sgl[1].dma_address == (3ul << 20) && !original.sgl[3].dma_len);
        __wrap_iommu_dma_unmap_sg(&dev, original.sgl, 10, DMA_BIDIRECTIONAL, 0);
    }
    assert(unmaps == maps && original.sgl[10].dma_len == 123);
    sg_free_table(&original);
}
int main(void)
{
    exercise(0, false);
    exercise(4, false);
    exercise(0, true);
    return 0;
}
