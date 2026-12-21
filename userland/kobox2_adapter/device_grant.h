/* SPDX-License-Identifier: MIT */
#ifndef PACHA_KOBOX_DEVICE_GRANT_H
#define PACHA_KOBOX_DEVICE_GRANT_H

#include "device_authority.h"
#include "package.h"

struct ph_device_grant {
    uint64_t generation, object_id, native_device;
    int32_t fd;
    unsigned owned;
};

/* 検証済みの資源記述とカーネルの機器ID、DMA範囲、実際のFD権限を照合する。
 * 成功時だけ受信側から所有権を移し、close後も世代は保持する。 */
int ph_device_grant_take(struct ph_device_grant *out, struct ph_bootstrap_receiver *bundle,
    const struct ph_package *package, const struct ph_device_authority *authority);
/* Only after all Linux users/derived MMIO/DMA/IRQ ports have been stopped and
 * destroyed. Closing this handle alone is not device revoke/reset. Failed
 * close retains ownership for retry. */
int ph_device_grant_close(struct ph_device_grant *grant, uint64_t generation);

#endif
