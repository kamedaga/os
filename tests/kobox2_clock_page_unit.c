/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include "../userland/kobox2_adapter/clock_callbacks.h"

int ph_read_clock(uint64_t id, uint64_t *ns)
{
    *ns = 100 + id;
    return 0;
}

int ph_clock_scale(struct ph_clock_scale *scale) { (void)scale; return -1; }

int main(void)
{
    uint64_t ns;
    clock_page_map();
    assert(!monotonic(&ns) && ns == 100);
    assert(!realtime(&ns) && ns == 101);
    struct ph_clock_scale page = {.origin = 1000, .ticks_per_ms = 2500000};
    assert(!convert_ticks(&page, 1000, &ns) && !ns);
    assert(!convert_ticks(&page, 3751000, &ns) && ns == 1500000);
    assert(convert_ticks(&page, 999, &ns));
    page.ticks_per_ms = 0;
    assert(convert_ticks(&page, 5000, &ns));
    page.ticks_per_ms = 1;
    assert(convert_ticks(&page, UINT64_MAX, &ns));
    puts("Kobox2 clock page passed");
}
