/* SPDX-License-Identifier: MIT */
#ifndef PACHA_KOBOX_DEVICE_DMA_H
#define PACHA_KOBOX_DEVICE_DMA_H

#include "boot/dma_host.h"
#include <stdatomic.h>

struct ph_dma_mapping {
    uint64_t iova;
    uint64_t ram_offset;
    size_t length;
    int32_t fd;
    unsigned int scatter;
    uint64_t group, total;
#if defined(PH_DMA_PROFILE) && PH_DMA_PROFILE
    unsigned int profile_direction;
#endif
};

struct ph_dma_config {
    int32_t device_fd;
    uint64_t native_device;
    uint64_t generation;
    void *ram;
    int32_t ram_fd;
    size_t ram_length;
    /* ドライバの希望値。0なら従来の小さい窓を使用する。 */
    uint64_t window_bytes;
    /* 以下は実際に確保したpoolの範囲。 */
    uint64_t aperture_start;
    uint64_t aperture_end;
    struct ph_dma_mapping *mappings;
    size_t mapping_capacity;
};

struct ph_dma {
    struct kobox_linux_dma_host host;
    struct ph_dma_config config;
    atomic_uint lock;
    int pool;
    uint64_t batch_bytes;
    size_t live;
    unsigned int admitted;
    unsigned int enabled;
    unsigned int drained;
    struct ph_dma *image_next; /* Owner's immutable attached-domain registry. */
#if defined(PH_DMA_PROFILE) && PH_DMA_PROFILE
    /* Diagnostic only, serialized by this port's existing lock. */
    uint64_t profile_counts[2][3][6][2];
#endif
};

/* RAMと管理用配列は所有者から借りる。マップFDの複製は禁止。
 * 全呼出しを止めてからrevokeし、最後のunmap後にdestroyする。 */
int ph_dma_init(struct ph_dma *dma, const struct ph_dma_config *config);
int ph_dma_revoke(struct ph_dma *dma, uint64_t generation);
int ph_dma_destroy(struct ph_dma *dma);

/* Failure-path snapshot only. Scattered views are counted separately because
 * their page list is not retained after the native mapping has been made. */
int ph_dma_cache_overlap(struct ph_dma *dma, size_t ram_offset, size_t length,
    size_t *direct_count, size_t *scatter_count, uint64_t *sample_iova);

#endif
