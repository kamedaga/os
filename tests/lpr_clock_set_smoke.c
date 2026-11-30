// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

enum { target = 1835434556 }; /* 2028-02-29 10:55:56 UTC */

static void record(const char *path, const char *result, int status)
{
    FILE *out = fopen(path, "w");
    if (!out) return;
    fprintf(out, "%s status=%d errno=%d\n", result, status, errno);
    fflush(out);
    fsync(fileno(out));
    fclose(out);
    sync();
}

static int near_target(time_t start, time_t allowance)
{
    struct timespec now;
    return clock_gettime(CLOCK_REALTIME, &now) == 0 &&
        now.tv_sec >= start && now.tv_sec <= start + allowance;
}

static int set_clock(void)
{
    const struct timespec desired = { .tv_sec = target + 3600, .tv_nsec = 123456789 };
    struct timespec invalid = desired;
    invalid.tv_nsec = 1000000000;
    if (clock_settime(CLOCK_REALTIME, &invalid) != -1 || errno != EINVAL) return 1;
    if (clock_settime(CLOCK_MONOTONIC, &desired) != -1 || errno != EINVAL) return 2;
    if (syscall(SYS_clock_settime, CLOCK_REALTIME, 0x50000) != -1 || errno != EFAULT)
        return 3;
    struct timespec before, after;
    if (clock_gettime(CLOCK_MONOTONIC, &before) != 0) return 6;
    if (clock_settime(CLOCK_REALTIME, &desired) != 0 || !near_target(desired.tv_sec, 3))
        return 7;
    const struct timeval back = { .tv_sec = target, .tv_usec = 654321 };
    if (syscall(SYS_settimeofday, &back, NULL) != 0 || !near_target(target, 3))
        return 8;
    if (clock_gettime(CLOCK_MONOTONIC, &after) != 0 ||
        after.tv_sec < before.tv_sec || after.tv_sec - before.tv_sec > 3 ||
        (after.tv_sec == before.tv_sec && after.tv_nsec < before.tv_nsec))
        return 9;
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--check-unprivileged") == 0) {
        struct timespec now;
        if (geteuid() == 0 || clock_gettime(CLOCK_REALTIME, &now) != 0) return 4;
        if (clock_settime(CLOCK_REALTIME, &now) != -1 || errno != EPERM) return 5;
        puts("CLOCK_SET non-root EPERM PASS");
        return 0;
    }
    if (getpid() != 1) return 77;
    if (access("/clock-set-first-boot", F_OK) == 0) {
        const int status = !near_target(target, 90);
        record("/clock-set-result", status ? "RTC persistence FAIL" : "RTC persistence PASS", status);
    } else {
        const int status = set_clock();
        if (status) {
            record("/clock-set-result", "CLOCK_SET FAIL", status);
        } else {
            record("/clock-set-first-boot", "CLOCK_SET PASS", status);
            if (reboot(RB_AUTOBOOT) != 0)
                record("/clock-set-result", "reboot FAIL", 10);
        }
    }
    for (;;) pause();
}
