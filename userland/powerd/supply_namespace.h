/* SPDX-License-Identifier: MIT */
#pragma once
#include <stddef.h>
#include <pacha/abi.h>
int power_publish_supply(pacha_fd_t filed, pacha_fd_t netd, pacha_fd_t vmo, size_t bytes);
