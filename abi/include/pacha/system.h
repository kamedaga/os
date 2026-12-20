#ifndef PACHA_ABI_SYSTEM_H
#define PACHA_ABI_SYSTEM_H
#include "base.h"
struct pacha_system_info { uint64_t cpus, pages, page_bytes; };
struct pacha_log_read { uint64_t cursor, capacity; };
/* TSCの差をticks_per_msで換算する。epoch_nsは単調時刻0のUTC。
 * RTCを確定できない場合だけepoch_nsは0になる。 */
struct pacha_clock_page { uint64_t origin, ticks_per_ms, epoch_ns; };
/* log_readはヘッダーに続けてnextまでのバイト列を返す。 */
struct pacha_log_header { uint64_t next, lost; };
enum pacha_power { PACHA_POWEROFF, PACHA_REBOOT };
#endif
