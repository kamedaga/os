#define _GNU_SOURCE
#include "../../../../sessiond/include/plan.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <sys/wait.h>
#include <unistd.h>

static void check(int ok, int line)
{
    if (!ok) {
        fprintf(stderr, "isolation check failed at %d errno=%d\n", line, errno);
        _exit(line);
    }
}

#define CHECK(test) check((test), __LINE__)

static int capabilities(void)
{
    unsigned header[2] = {0x20080522, 0};
    unsigned data[6] = {0};
    return syscall(SYS_capget, header, data);
}

static int list_capsules(void)
{
    struct cap_plan request = {.op = CAP_LIST};
    return prctl(CAP_COMMAND, &request, sizeof request, 0, 0);
}

static void labels(void)
{
    static const char name[] = "security.selinux";
    static const char initial[] = "system_u:object_r:pty_t";
    static const char session[] = "system_u:object_r:user_pty_t";
    static const char invalid[] = "system_u:object_r:private_t";
    static const char unbound[] = "system_u:object_r:unbound_pty_t";
    char value[256];

    CHECK(fgetxattr(0, name, NULL, 0) == sizeof initial);
    CHECK(fgetxattr(0, name, value, 1) < 0 && errno == ERANGE);
    CHECK(listxattr("/dev/tty", value, sizeof value) == sizeof name);
    CHECK(!strcmp(value, name));

    int fd = open("/dev/tty", O_RDWR);
    CHECK(fd >= 0);
    CHECK(fsetxattr(fd, name, invalid, sizeof invalid, 0) < 0 && errno == EACCES);
    CHECK(fsetxattr(fd, name, unbound, sizeof unbound, 0) < 0 && errno == EACCES);
    CHECK(fgetxattr(fd, name, value, sizeof value) == sizeof initial);
    CHECK(!strcmp(value, initial));

    CHECK(!setxattr("/dev/tty", name, session, strlen(session), XATTR_REPLACE));
    CHECK(fgetxattr(fd, name, value, sizeof value) == sizeof session);
    CHECK(!strcmp(value, session));
    CHECK(write(fd, "!", 1) == -1 && errno == EACCES);
    CHECK(!fsetxattr(0, name, initial, sizeof initial, 0));
    CHECK(getxattr("/dev/tty", name, value, sizeof value) == sizeof initial);
    CHECK(!strcmp(value, initial));
    CHECK(!close(fd));
}

/* 親と同じ UID と端末を保持したまま、子だけドメインを切り替える。 */
static void restricted(int desktop)
{
    const char reader[] = "system_u:system_r:reader_t";
    int fd = open("/proc/self/attr/current", O_WRONLY);
    CHECK(fd >= 0);
    CHECK(write(fd, reader, sizeof reader) == sizeof reader);
    CHECK(!close(fd));
    CHECK(capabilities() == -1 && errno == EACCES);
    if (desktop) {
        CHECK(list_capsules() == -1 && errno == EACCES);
    }

    struct winsize size;
    struct stat stat;
    char c;
    CHECK(write(1, "!", 1) == -1 && errno == EACCES);
    CHECK(read(0, &c, 1) == -1 && errno == EACCES);
    CHECK(ioctl(0, TIOCGWINSZ, &size) == -1 && errno == EACCES);
    CHECK(ioctl(0, TIOCGPGRP, &fd) == -1 && errno == EACCES);
    CHECK(fstat(0, &stat) == -1 && errno == EACCES);
    CHECK(open("/dev/tty", O_RDWR) == -1 && errno == EACCES);
    struct pollfd pollfd = {.fd = 0, .events = POLLIN};
    CHECK(poll(&pollfd, 1, 0) == 1 && (pollfd.revents & POLLERR));
}

/* もう一方のセッションが同じ検査を終えるまでラベルを維持する。 */
static void hold_label(void)
{
    static const char name[] = "security.selinux";
    static const char held[] = "system_u:object_r:held_pty_t";
    char original[256];
    ssize_t length = fgetxattr(0, name, original, sizeof original);
    CHECK(length > 0);
    CHECK(!fsetxattr(0, name, held, sizeof held, 0));
    puts("First PTY label active");
    fflush(stdout);

    char line[16];
    CHECK(read(0, line, sizeof line) > 0);
    char current[256];
    CHECK(fgetxattr(0, name, current, sizeof current) == sizeof held);
    CHECK(!strcmp(current, held));
    CHECK(!fsetxattr(0, name, original, length, 0));
    puts("First PTY label restored");
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "hold")) {
        hold_label();
        return 0;
    }

    int desktop = argc == 2 && strcmp(argv[1], "dual");
    if (desktop && !strcmp(argv[1], "hidden")) {
        CHECK(open("/sys/fs/selinux/status", O_RDONLY) < 0);
    }
    CHECK(!capabilities());
    if (desktop) {
        CHECK(!list_capsules());
    }

    labels();
    int child = fork();
    CHECK(child >= 0);
    if (!child) {
        restricted(desktop);
        _exit(0);
    }

    int status;
    CHECK(waitpid(child, &status, 0) == child);
    if (status) {
        fprintf(stderr, "restricted child failed with status %d\n", status);
        return 1;
    }

    CHECK(!capabilities());
    struct winsize size;
    CHECK(!ioctl(0, TIOCGWINSZ, &size));
    puts("SELinux Capsule isolation passed");
    return 0;
}
