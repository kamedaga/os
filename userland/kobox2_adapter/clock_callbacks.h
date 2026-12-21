/* SPDX-License-Identifier: MIT */
#ifndef PACHA_KOBOX_CLOCK_CALLBACKS_H
#define PACHA_KOBOX_CLOCK_CALLBACKS_H

#include "runtime_native.h"
#include "tail_trace.h"
#include "../../abi/include/pacha/task.h"

/* LinuxのFPレジスタが使用中でも呼ばれる。変換と低速経路は整数だけで処理する。 */
static const struct ph_clock_scale *clock_page;

static KOBOX_GPR_LEAF int convert_ticks(const struct ph_clock_scale *page,
                                        uint64_t ticks, uint64_t *ns)
{
    if (!page || !page->ticks_per_ms || ticks < page->origin) return 1;
    uint64_t elapsed = ticks - page->origin;
    uint64_t ms = elapsed / page->ticks_per_ms;
    uint64_t fraction = elapsed % page->ticks_per_ms;
    if (ms >= UINT64_MAX / 1000000 || fraction > UINT64_MAX / 1000000) return 1;
    *ns = ms * 1000000 + fraction * 1000000 / page->ticks_per_ms;
    return 0;
}

static KOBOX_GPR_LEAF int clock_page_monotonic(uint64_t *ns)
{
    if (!clock_page) return 1;
    uint32_t hi, lo;
    __asm__ volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) :: "memory");
    return convert_ticks(clock_page, ((uint64_t)hi << 32) | lo, ns);
}

static KOBOX_GPR_LEAF int monotonic(uint64_t *ns)
{
    if (!clock_page_monotonic(ns)) return 0;
    uint64_t begin = ph_tail_begin();
    int rc = ph_read_clock(PACHA_MONOTONIC, ns);
    ph_tail_end(5, PACHA_MONOTONIC, begin);
    return rc;
}

static __attribute__((unused)) void clock_page_map(void)
{
#ifndef PH_CLOCK_PAGE_DISABLED
    static struct ph_clock_scale scale;
    if (!ph_clock_scale(&scale)) clock_page = &scale;
#endif
}

static KOBOX_GPR_LEAF int realtime(uint64_t *ns)
{
    return ph_read_clock(PACHA_REALTIME, ns);
}

#endif
