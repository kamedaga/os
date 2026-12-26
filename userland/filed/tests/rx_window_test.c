/* SPDX-License-Identifier: MIT */
#include <filed/scan.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { PAGE = 4096, SIZE = 3 * PAGE };
static unsigned char raw[SIZE], whole[SIZE], paged[SIZE];

static void compare(void)
{
    memcpy(whole, raw, SIZE);
    assert(!scan_segment(whole, SIZE, NULL));
    /* Supply the second page first. The decoder must see the original
     * neighbours even when another fault has already published its result. */
    for (int i = 2; i >= 0; --i) {
        unsigned char buf[SCAN_BEFORE + PAGE + SCAN_AFTER];
        size_t left = i ? SCAN_BEFORE : 0;
        size_t length = left + PAGE + (i == 2 ? 0 : SCAN_AFTER);
        memcpy(buf, raw + i * PAGE - left, length);
        assert(!scan_segment_window(buf, length, NULL, left, left + PAGE));
        memcpy(paged + i * PAGE, buf + left, PAGE);
    }
    assert(!memcmp(whole, paged, SIZE));
}

int main(void)
{
    static const unsigned char rustix[] = {
        0x48, 0x8d, 0x74, 0x24, 0xf8, 0x48, 0xc7, 0x06, 1, 0, 0, 0,
        0x8b, 0x3d, 0, 0, 0, 0, 0xb8, 1, 0, 0, 0, 0xba, 8, 0, 0, 0, 0x0f, 5,
    };
    for (int delta = -32; delta <= 32; ++delta) {
        memset(raw, 0x90, SIZE);
        int site = PAGE + delta;
        memcpy(raw + site - 28, rustix, sizeof rustix);
        compare();
        assert(whole[site] == 0xff && whole[site + 1] == 0xd0 && whole[site - 24] == 0xf0);
    }
    memset(raw, 0x90, SIZE);
    raw[PAGE - 2] = 0xb8;
    raw[PAGE - 1] = 0x0f;
    raw[PAGE] = 5;
    compare();
    assert(!memcmp(whole, raw, SIZE));
    assert(scan_segment_window(raw, SIZE, NULL, 1, 0) < 0);
    assert(scan_segment_window(raw, SIZE, NULL, 0, SIZE + 1) < 0);
    puts("Executable page boundary tests passed");
}
