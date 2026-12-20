#include "hardware.h"

/* 起動中のRTCから得た秒・分・時・日・月・年。未設定・破損時は0を返して
 * 実時刻を無効にする。単調時刻はCMOSの状態に依存しない。 */
uint64_t rtc_timestamp(uint8_t mode, const uint8_t fields[6])
{
    const unsigned days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    unsigned v[6];
    for (unsigned i = 0; i < 6; ++i)
        v[i] = fields[i];
    if ((mode & 2) && (v[2] & 128))
        return 0;
    bool pm = v[2] & 128;
    v[2] &= 127;
    if (!(mode & 4))
        for (unsigned j = 0; j < 6; ++j) {
            if (v[j] % 16 > 9 || v[j] >= 160)
                return 0;
            v[j] = v[j] / 16 * 10 + v[j] % 16;
        }
    if (!(mode & 2)) {
        if (!v[2] || v[2] > 12)
            return 0;
        v[2] = v[2] % 12 + (pm ? 12 : 0);
    }
    if (v[0] > 59 || v[1] > 59 || v[2] > 23 || !v[3] || !v[4] || v[4] > 12 || v[5] > 99)
        return 0;
    /* 2000〜2099年では4の倍数がすべて閏年。1970年から2000年まで10957日。 */
    uint64_t total = 10957 + v[5] * 365 + (v[5] + 3) / 4;
    for (unsigned m = 1; m <= v[4]; ++m) {
        unsigned length = days[m - 1] + (m == 2 && !(v[5] % 4));
        if (m < v[4])
            total += length;
        else if (v[3] > length)
            return 0;
    }
    return (total + v[3] - 1) * 86400 + v[2] * 3600 + v[1] * 60 + v[0];
}

/*@ requires ns >= 1 && 1 <= rate <= UINT32_MAX;
    assigns \nothing;
    ensures 1 <= \result <= UINT32_MAX;
    ensures ns * rate > UINT32_MAX * 1000000 ==> \result == UINT32_MAX;
    ensures ns * rate <= UINT32_MAX * 1000000 ==>
        (\result - 1) * 1000000 < ns * rate <= \result * 1000000;
*/
uint32_t apic_countdown(uint64_t ns, uint64_t rate)
{
    /* 0は停止を意味する。端数を切り上げ、遠すぎる期限は途中で再評価する。 */
    uint64_t limit = (uint64_t)UINT32_MAX * 1000000;
    if (ns > limit / rate)
        return UINT32_MAX;
    return (uint32_t)((ns * rate + 999999) / 1000000);
}
