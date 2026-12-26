#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/if_tun.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

static void check(int ok, const char *operation)
{
    if (!ok) {
        fprintf(stderr, "tunnel-check: %s failed (errno %d)\n", operation, errno);
        exit(1);
    }
}

static int open_tunnel(void)
{
    return open("/dev/net/tun", O_RDWR | O_NONBLOCK | O_CLOEXEC);
}

static void attach(int fd, int type)
{
    unsigned features = 0;
    check(ioctl(fd, TUNGETFEATURES, &features) == 0, "TUNGETFEATURES");
    check((features & type) != 0, "device type");

    /* 利用端が指定した種類は利用者側から変更できない。 */
    int other = type == IFF_TUN ? IFF_TAP : IFF_TUN;
    struct ifreq request = {.ifr_flags = other | IFF_NO_PI};
    check(ioctl(fd, TUNSETIFF, &request) < 0 && errno == EINVAL, "wrong type");

    request.ifr_flags = type | IFF_NO_PI;
    check(ioctl(fd, TUNSETIFF, &request) == 0, "TUNSETIFF");
    struct ifreq current = {0};
    check(ioctl(fd, TUNGETIFF, &current) == 0, "TUNGETIFF");
    check(current.ifr_name[0] && !strcmp(current.ifr_name, request.ifr_name), "interface name");
    check((current.ifr_flags & type) != 0, "attached type");
}

static void readiness(int fd)
{
    struct pollfd stream = {.fd = fd, .events = POLLOUT};
    check(poll(&stream, 1, 0) == 1 && (stream.revents & POLLOUT), "poll");
    int queue = epoll_create1(EPOLL_CLOEXEC);
    check(queue >= 0, "epoll_create1");
    struct epoll_event event = {.events = EPOLLOUT, .data.fd = fd};
    check(epoll_ctl(queue, EPOLL_CTL_ADD, fd, &event) == 0, "epoll_ctl");
    check(epoll_wait(queue, &event, 1, 1000) == 1, "epoll_wait");
    check(event.data.fd == fd && (event.events & EPOLLOUT), "epoll readiness");
    close(queue);
}

static void inherited_device(int fd, int type)
{
    pid_t child = fork();
    check(child >= 0, "fork");
    if (!child) {
        struct ifreq current = {0};
        check(ioctl(fd, TUNGETIFF, &current) == 0, "inherited TUNGETIFF");
        check((current.ifr_flags & type) != 0, "inherited type");
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child, "waitpid");
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "inherited descriptor");
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        return 2;
    }
    int fd = open_tunnel();
    if (!strcmp(argv[1], "deny")) {
        check(fd < 0 && (errno == EPERM || errno == EACCES), "denied open");
        puts("TUN access denied");
        return 0;
    }
    check(fd >= 0, "open");
    struct stat st;
    check(fstat(fd, &st) == 0 && S_ISCHR(st.st_mode), "character device");
    check(st.st_rdev == makedev(10, 200), "device number");
    check((fcntl(fd, F_GETFL) & O_NONBLOCK) != 0, "nonblocking");
    int type = !strcmp(argv[1], "tun") ? IFF_TUN : IFF_TAP;
    attach(fd, type);
    inherited_device(fd, type);

    int copy = dup(fd);
    check(copy >= 0 && close(fd) == 0, "dup and close");
    check(open_tunnel() < 0 && errno == EBUSY, "exclusive open");
    readiness(copy);
    check(close(copy) == 0, "last close");
    puts("TUN device FD passed");
    return 0;
}
