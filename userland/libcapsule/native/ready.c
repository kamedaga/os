#include <pacha/capsule.h>
#include <pachaos/start.h>

/* 起動ごとに異なるEventを1回だけ通知する。通知後は子のFDを保持しない。 */
int capsule_ready(void)
{
    uint64_t one = 1;
    struct pacha_range value = {(uintptr_t)&one, sizeof one};
    struct pacha_list list = {(uintptr_t)&value, 1};
    int64_t n = pacha_sys_io_write(PACHA_READY_FD, list);
    if (n < 0) return n;
    if (n != sizeof one) return PACHA_IO_ERROR;
    return pacha_sys_fd_close(PACHA_READY_FD);
}
