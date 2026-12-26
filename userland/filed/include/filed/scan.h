/* SPDX-License-Identifier: MIT */
#pragma once
#include "code_ranges.h"

struct scan_source {
    filed_rx_read_fn read;
    void *context;
    uint64_t size;
    uint64_t offset;
};

int scan_segment(unsigned char *, size_t, const struct scan_source *);

/* 前後のガードを含む入力のうち [first, end) だけを公開する。 */
enum { SCAN_BEFORE = 258, SCAN_AFTER = 48 };
int scan_segment_window(unsigned char *, size_t, const struct scan_source *, size_t first, size_t end);
