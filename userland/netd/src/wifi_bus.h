/* SPDX-License-Identifier: MIT */
#ifndef NETD_WIFI_BUS_H
#define NETD_WIFI_BUS_H
#include <pacha/abi.h>
void netd_wifi_bus_tick(pacha_fd_t endpoint, uint64_t ticks);
#endif
