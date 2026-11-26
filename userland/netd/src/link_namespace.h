/* SPDX-License-Identifier: MIT */
#pragma once
#include "link.h"
#include <pacha/abi.h>

int netd_link_namespace_publish(pacha_fd_t filed, uint64_t pci,
    const struct netd_link_info *link, int wireless);
void netd_link_namespace_remove(pacha_fd_t filed);
