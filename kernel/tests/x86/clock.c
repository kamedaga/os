#include "hardware.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    /* 2000年2月29日の境界と、正午・深夜を区別する。 */
    uint8_t binary[6] = {0, 0, 0, 29, 2, 0};
    uint8_t bcd[6] = {0x00, 0x00, 0x12, 0x29, 0x02, 0x00};
    const uint64_t midnight = 951782400;
    assert(rtc_timestamp(6, binary) == midnight);
    assert(rtc_timestamp(0, bcd) == midnight);
    bcd[2] = 0x92;
    assert(rtc_timestamp(0, bcd) == midnight + 12 * 3600);
    assert(!rtc_timestamp(2, bcd));
    bcd[2] = 0x1a;
    assert(!rtc_timestamp(2, bcd));
    binary[5] = 1;
    assert(!rtc_timestamp(6, binary));
    binary[3] = 28;
    assert(rtc_timestamp(6, binary) == midnight + 365 * 86400);
    binary[0] = 60;
    assert(!rtc_timestamp(6, binary));

    const uint64_t delays[] = {1, 999999, 1000000, 1000001, 5000000000, UINT64_MAX};
    const uint64_t rates[] = {1, 10, 1000000, UINT32_MAX};
    for (unsigned i = 0; i < sizeof delays / sizeof delays[0]; ++i)
        for (unsigned j = 0; j < sizeof rates / sizeof rates[0]; ++j) {
            /* 実装が避ける64ビット積の桁あふれを、試験側だけ広い型で計算する。 */
            __uint128_t cycles = ((__uint128_t)delays[i] * rates[j] + 999999) / 1000000;
            assert(apic_countdown(delays[i], rates[j]) == (cycles > UINT32_MAX ? UINT32_MAX : cycles));
        }
    puts("RTC conversion and one-shot countdown boundary tests passed");
}
