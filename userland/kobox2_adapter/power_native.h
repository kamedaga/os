/* SPDX-License-Identifier: MIT */
#ifndef PACHA_KOBOX_POWER_NATIVE_H
#define PACHA_KOBOX_POWER_NATIVE_H
#include "platform_authority.h"
#include "package.h"
#include "boot/host.h"

int ph_power_grant_take(struct ph_bootstrap_receiver *bundle, const struct ph_package *package,
    const struct ph_platform_authority *authority);
int ph_power_prepare(struct kobox_linux_boot_layout *layout);
#endif
