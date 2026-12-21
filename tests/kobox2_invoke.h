/* SPDX-License-Identifier: MIT */
#include "../abi/include/pacha/invoke.h"

/* ホスト上では実際のSYSCALLを発行せず、各試験で入出力の形と所有権を検査する。 */
static int64_t dispatch(uint64_t group, uint64_t op, int64_t fd, const void *in,
                        uint64_t size, void *out, uint64_t capacity);
#define pacha_invoke dispatch
