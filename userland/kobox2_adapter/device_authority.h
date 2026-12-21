/* SPDX-License-Identifier: MIT */
#ifndef PACHA_KOBOX_DEVICE_AUTHORITY_H
#define PACHA_KOBOX_DEVICE_AUTHORITY_H

#include "../../abi/include/pacha/rights.h"

/* PCIの1機能だけを委譲する。バスの列挙、再委譲、複製の権限は渡さない。 */
#define PH_DEVICE_FUNCTION_RIGHTS (PACHA_R_INSPECT | PACHA_R_CONFIG | PACHA_R_MAP | PACHA_R_DMA | PACHA_R_IRQ)

struct ph_device_authority {
    uint64_t generation, object_id, native_device;
    uint32_t slot_id, node_id;
};

#endif
