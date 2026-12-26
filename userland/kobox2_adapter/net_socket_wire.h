/* SPDX-License-Identifier: MIT */
#pragma once
#include "../../kobox2/linux-sandbox/kobox/boot/net_socket.h"

enum {
    PH_NET_ATTACH = 0x310,
    PH_NET_REQUEST,
    PH_NET_BYTES = (sizeof(struct kobox_net_call) + 4095) & ~4095u,
};
