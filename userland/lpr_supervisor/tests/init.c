#include <pacha/capsule.h>
#include <pachaos/start.h>
#include <stdio.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "init failed at %d\n", __LINE__); return 90; } } while (0)

static _Alignas(16) unsigned char stack[16384];

static void orphan(void)
{
    for (;;) pacha_sys_wait_sleep((struct pacha_value){PACHA_FOREVER});
}

int main(void)
{
    struct pacha_fd_info info;
    CHECK(!pacha_sys_fd_inspect(PACHA_LIBC_SELF, &info));
    CHECK(info.rights == (PACHA_R_MAP | PACHA_R_SPAWN | PACHA_R_EXEC | PACHA_R_INSPECT | PACHA_R_SIGNAL));
    CHECK(pacha_sys_fd_inspect(5, &info) == PACHA_BAD_FD);
    CHECK(pacha_sys_fd_inspect(6, &info) == PACHA_BAD_FD);

    /* 監督役に知らせずに子を起動し、親からの参照も閉じる。 */
    struct pacha_create create = {PACHA_NO_FD, 0, PACHA_R_SPAWN};
    int child = pacha_sys_task_clone(PACHA_LIBC_SELF, create);
    CHECK(child >= 0);
    uint64_t mask = UINT64_MAX;
    struct pacha_new_thread thread = {
        .create = {PACHA_NO_FD, 0, PACHA_R_START},
        .entry = (uintptr_t)orphan, .stack = (uintptr_t)stack + sizeof stack - 8,
        .affinity = {(uintptr_t)&mask, 1},
    };
    int fd = pacha_sys_thread_create(child, thread);
    CHECK(fd >= 0);
    CHECK(!pacha_sys_thread_start(fd));
    CHECK(!pacha_sys_fd_close(fd));
    CHECK(!pacha_sys_fd_close(child));
    CHECK(!capsule_ready());
    struct pacha_time now;
    CHECK(!pacha_sys_time_read((struct pacha_value){PACHA_MONOTONIC}, &now));
#ifdef SURVIVOR
    pacha_sys_wait_sleep((struct pacha_value){now.ns + 800000000});
    fprintf(stderr, "init: second session still running\n");
    orphan();
#else
    pacha_sys_wait_sleep((struct pacha_value){now.ns + 300000000});
    return 37;
#endif
}
