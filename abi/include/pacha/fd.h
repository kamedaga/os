#ifndef PACHA_ABI_FD_H
#define PACHA_ABI_FD_H
#include "base.h"

enum pacha_type {
    PACHA_FACTORY = 1, PACHA_TASK, PACHA_THREAD, PACHA_REPLY, PACHA_MEMORY, PACHA_PAGER,
    PACHA_ENDPOINT, PACHA_PIPE_READ, PACHA_PIPE_WRITE, PACHA_EVENT, PACHA_TIMER,
    PACHA_SUBSCRIPTION, PACHA_DEVICE, PACHA_LOG, PACHA_POWER
};
#define PACHA_R_DUP (UINT64_C(1) << 0)
#define PACHA_R_TRANSFER (UINT64_C(1) << 1)
#define PACHA_R_SET_FLAGS (UINT64_C(1) << 2)
#define PACHA_R_WAIT (UINT64_C(1) << 3)
#define PACHA_R_INSPECT (UINT64_C(1) << 4)
#define PACHA_R_USE (UINT64_C(1) << 5)
#define PACHA_R_DELEGATE (UINT64_C(1) << 6)
#define PACHA_R_REVOKE (UINT64_C(1) << 7)
#define PACHA_R_CONTROL (UINT64_C(1) << 8)
#define PACHA_R_START (UINT64_C(1) << 9)
#define PACHA_R_CONTEXT (UINT64_C(1) << 10)
#define PACHA_R_SCHEDULE (UINT64_C(1) << 11)
#define PACHA_R_SPAWN (UINT64_C(1) << 12)
#define PACHA_R_MAP (UINT64_C(1) << 13)
#define PACHA_R_EXEC (UINT64_C(1) << 14)
#define PACHA_R_READ (UINT64_C(1) << 15)
#define PACHA_R_WRITE (UINT64_C(1) << 16)
#define PACHA_R_REPLY (UINT64_C(1) << 17)
#define PACHA_R_MAP_EXEC (UINT64_C(1) << 18)
#define PACHA_R_PAGER (UINT64_C(1) << 19)
#define PACHA_R_SHARE (UINT64_C(1) << 20)
#define PACHA_R_BIND (UINT64_C(1) << 21)
#define PACHA_R_RECV (UINT64_C(1) << 22)
#define PACHA_R_SUPPLY (UINT64_C(1) << 23)
#define PACHA_R_WRITEBACK (UINT64_C(1) << 24)
#define PACHA_R_SEND (UINT64_C(1) << 25)
#define PACHA_R_CALL (UINT64_C(1) << 26)
#define PACHA_R_CONFIG (UINT64_C(1) << 27)
#define PACHA_R_CANCEL (UINT64_C(1) << 28)
#define PACHA_R_SIGNAL (UINT64_C(1) << 29)
#define PACHA_R_RESIZE (UINT64_C(1) << 30)
#define PACHA_R_DISCARD (UINT64_C(1) << 31)
#define PACHA_R_CLAIM (UINT64_C(1) << 32)
#define PACHA_R_DMA (UINT64_C(1) << 33)
#define PACHA_R_IRQ (UINT64_C(1) << 34)
#define PACHA_R_MAP_READ PACHA_R_READ
#define PACHA_R_MAP_WRITE PACHA_R_WRITE

enum pacha_flags { PACHA_CLOEXEC = 1, PACHA_NO_INHERIT = 2 };
struct pacha_fd_info { uint32_t type, flags; uint64_t rights; };
struct pacha_dup { uint32_t number, flags; uint64_t rights; };
struct pacha_flag_change { uint32_t mask, value; };
struct pacha_table_info { uint32_t capacity, free; };
/* io.read/writeのlistはrangeの列。全要素の合計はPACHA_IO_BYTES以下。 */
enum pacha_condition { PACHA_READABLE = 1, PACHA_WRITABLE = 2, PACHA_EXITED = 4 };
struct pacha_watch { int32_t fd; uint32_t conditions; };
struct pacha_once { struct pacha_list watches; uint64_t deadline; };
struct pacha_bind { struct pacha_create create; struct pacha_list watches; };
#endif
