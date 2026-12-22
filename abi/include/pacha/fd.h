#ifndef PACHA_ABI_FD_H
#define PACHA_ABI_FD_H
#include "base.h"
#include "rights.h"

enum pacha_type {
    PACHA_FACTORY = 1, PACHA_JOB, PACHA_TASK, PACHA_THREAD, PACHA_REPLY, PACHA_MEMORY, PACHA_PAGER,
    PACHA_ENDPOINT, PACHA_PIPE_READ, PACHA_PIPE_WRITE, PACHA_EVENT, PACHA_TIMER,
    PACHA_SUBSCRIPTION, PACHA_DEVICE, PACHA_LOG, PACHA_POWER
};
enum pacha_flags { PACHA_CLOEXEC = 1, PACHA_NO_INHERIT = 2 };
struct pacha_fd_info { uint32_t type, flags; uint64_t rights; };
struct pacha_dup { uint32_t number, flags; uint64_t rights; };
struct pacha_flag_change { uint32_t mask, value; };
struct pacha_table_info { uint32_t capacity, free; };
enum pacha_event_mode { PACHA_EVENT_DRAIN = 0, PACHA_EVENT_SEMAPHORE = 1 };
struct pacha_event_create {
    struct pacha_create create;
    uint64_t initial;
    uint32_t mode, reserved;
};
/* io.read/writeのlistはrangeの列。全要素の合計はPACHA_IO_BYTES以下。 */
enum pacha_condition { PACHA_READABLE = 1, PACHA_WRITABLE = 2, PACHA_EXITED = 4, PACHA_PEER_CLOSED = 8 };
struct pacha_watch { int32_t fd; uint32_t conditions; };
struct pacha_once { struct pacha_list watches; uint64_t deadline; };
enum pacha_watch_op { PACHA_WATCH_ADD = 1, PACHA_WATCH_MOD, PACHA_WATCH_DEL };
enum pacha_watch_flag { PACHA_EDGE = 1, PACHA_ONESHOT = 2, PACHA_EXCLUSIVE = 4 };
struct pacha_watch_control {
    uint32_t operation;
    int32_t fd;
    uint32_t conditions, flags;
    uint64_t cookie;
};
struct pacha_event { uint64_t cookie; uint32_t events, reserved; };
#endif
