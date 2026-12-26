#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "unix failed at %d errno=%d\n", __LINE__, errno); _exit(92); \
} } while (0)

static void joined(int pid)
{
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
}

static int send_fds(int socket, const int *fds, unsigned count)
{
    unsigned char control[CMSG_SPACE(8 * sizeof(int))] __attribute__((aligned(8)));
    struct iovec v[] = {{"a", 1}, {"bc", 2}};
    struct msghdr m = {.msg_iov = v, .msg_iovlen = 2, .msg_control = control,
                       .msg_controllen = CMSG_SPACE(count * sizeof(int))};
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    *c = (struct cmsghdr){.cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS,
                          .cmsg_len = CMSG_LEN(count * sizeof(int))};
    memcpy(CMSG_DATA(c), fds, count * sizeof(int));
    return sendmsg(socket, &m, MSG_NOSIGNAL);
}

#ifndef SO_PASSRIGHTS
#define SO_PASSRIGHTS 83
#endif
#ifndef SO_PASSPIDFD
#define SO_PASSPIDFD 76
#endif
#ifndef SCM_PIDFD
#define SCM_PIDFD 4
#endif

static void socket_options(void)
{
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, pair));
    int alias = dup(pair[1]), event = eventfd(7, EFD_NONBLOCK);
    CHECK(alias >= 0 && event >= 0);
    int one = 1, zero = 0, requested = 4096, value = 0;
    socklen_t size = sizeof value;
    CHECK(!setsockopt(alias, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one));
    CHECK(!getsockopt(pair[1], SOL_SOCKET, SO_REUSEADDR, &value, &size) && value == 1);
    CHECK(!setsockopt(alias, SOL_SOCKET, SO_RCVBUF, &requested, sizeof requested));
    CHECK(!getsockopt(pair[1], SOL_SOCKET, SO_RCVBUF, &value, &size) && value == 8192);
    CHECK(!getsockopt(alias, SOL_SOCKET, SO_PASSRIGHTS, &value, &size) && value == 1);
    CHECK(!setsockopt(alias, SOL_SOCKET, SO_PASSRIGHTS, &zero, sizeof zero));
    CHECK(send_fds(pair[0], &event, 1) == -1 && errno == EPERM);
    char buf[3];
    CHECK(read(pair[1], buf, sizeof buf) == -1 && errno == EAGAIN);
    CHECK(!setsockopt(alias, SOL_SOCKET, SO_PASSRIGHTS, &one, sizeof one));
    CHECK(!setsockopt(alias, SOL_SOCKET, SO_PASSCRED, &one, sizeof one));
    CHECK(!setsockopt(alias, SOL_SOCKET, SO_PASSPIDFD, &one, sizeof one));
    CHECK(send_fds(pair[0], &event, 1) == 3);
    unsigned char control[128] __attribute__((aligned(8)));
    struct iovec v = {buf, sizeof buf};
    struct msghdr msg = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = control,
                         .msg_controllen = sizeof control};
    CHECK(recvmsg(pair[1], &msg, 0) == 3 && !(msg.msg_flags & MSG_CTRUNC));
    int pidfd = -1, received = -1, pid = -1;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        CHECK(c->cmsg_level == SOL_SOCKET);
        if (c->cmsg_type == SCM_PIDFD) memcpy(&pidfd, CMSG_DATA(c), sizeof pidfd);
        if (c->cmsg_type == SCM_RIGHTS) memcpy(&received, CMSG_DATA(c), sizeof received);
        if (c->cmsg_type == SCM_CREDENTIALS) pid = ((struct ucred *)CMSG_DATA(c))->pid;
    }
    CHECK(pid == getpid() && pidfd >= 0 && fcntl(pidfd, F_GETFD) == FD_CLOEXEC);
    unsigned fields[18] = {8};
    CHECK(!syscall(SYS_ioctl, pidfd, 0xc048ff0b, fields) && fields[4] == (unsigned)pid);
    eventfd_t count;
    CHECK(received >= 0 && !eventfd_read(received, &count) && count == 7);
    CHECK(!close(pidfd) && !close(received) && !close(event));
    CHECK(write(pair[0], "abc", 3) == 3);
    msg.msg_controllen = CMSG_SPACE(sizeof(struct ucred));
    CHECK(recvmsg(alias, &msg, 0) == 3 && (msg.msg_flags & MSG_CTRUNC));
    CHECK(!setsockopt(alias, SOL_SOCKET, SO_PASSPIDFD, &zero, sizeof zero));
    CHECK(!setsockopt(alias, SOL_SOCKET, SO_PASSCRED, &zero, sizeof zero));
    CHECK(!setsockopt(alias, SOL_SOCKET, SO_TIMESTAMP, &one, sizeof one));
    CHECK(!getsockopt(pair[1], SOL_SOCKET, SO_TIMESTAMP, &value, &size) && value == 1);
    struct timeval before, after, peek, stamp;
    CHECK(!gettimeofday(&before, NULL) && write(pair[0], "now", 3) == 3);
    CHECK(!gettimeofday(&after, NULL));
    msg.msg_controllen = sizeof control;
    CHECK(recvmsg(alias, &msg, MSG_PEEK) == 3);
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    CHECK(c && c->cmsg_type == SCM_TIMESTAMP && c->cmsg_len == CMSG_LEN(sizeof peek));
    memcpy(&peek, CMSG_DATA(c), sizeof peek);
    usleep(2000);
    CHECK(recvmsg(pair[1], &msg, 0) == 3 && CMSG_FIRSTHDR(&msg) == c);
    memcpy(&stamp, CMSG_DATA(c), sizeof stamp);
    CHECK(!timercmp(&stamp, &peek, !=) && !timercmp(&stamp, &before, <) &&
          !timercmp(&stamp, &after, >));
    CHECK(!close(alias) && !close(pair[0]) && !close(pair[1]));
}

static void isolated_netlink(void)
{
    struct nl_address { unsigned short family, pad; unsigned port, groups; };
    struct nl_address address = {.family = AF_NETLINK};
    struct header { unsigned length; unsigned short type, flags; unsigned seq, port; };
    struct { struct header header; unsigned data; } query = {{20, 18, 0x301, 42, 0}, 0};
    struct { struct header header; int status; struct header request; } reply;
    int route = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, 0);
    int uevent = socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK, 15);
    CHECK(route >= 0 && uevent >= 0);
    address.port = getpid();
    CHECK(!bind(route, (void *)&address, sizeof address));
    CHECK(!bind(uevent, (void *)&address, sizeof address));
    int one = 1, value = 8192;
    socklen_t size = sizeof value;
    CHECK(!setsockopt(route, SOL_SOCKET, SO_SNDBUF, &value, size));
    CHECK(!getsockopt(route, SOL_SOCKET, SO_SNDBUF, &value, &size) && value == 16384);
    CHECK(!setsockopt(route, SOL_NETLINK, 1, &one, size));
    CHECK(!getsockopt(route, SOL_NETLINK, 9, &value, &size) && value == 1);
    CHECK(!setsockopt(route, SOL_NETLINK, 3, &one, size));
    CHECK(!getsockopt(route, SOL_NETLINK, 3, &value, &size) && value == 1);
    CHECK(send(route, &query, sizeof query, 0) == sizeof query);
    unsigned char ancillary[CMSG_SPACE(sizeof value)] __attribute__((aligned(8)));
    struct iovec iov = {&reply, sizeof reply};
    struct msghdr msg = {.msg_name = &address, .msg_namelen = sizeof address,
                         .msg_control = ancillary, .msg_controllen = sizeof ancillary,
                         .msg_iov = &iov, .msg_iovlen = 1};
    CHECK(recvmsg(route, &msg, 0) == 20);
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    CHECK(cmsg && cmsg->cmsg_level == SOL_NETLINK && cmsg->cmsg_type == 3);
    CHECK(cmsg->cmsg_len == CMSG_LEN(sizeof value));
    memcpy(&value, CMSG_DATA(cmsg), sizeof value);
    CHECK(!value);
    CHECK(address.family == AF_NETLINK && !address.port && !address.groups);
    CHECK(reply.header.type == 3 && reply.header.seq == 42 && !reply.status);
    CHECK(recv(uevent, &reply, sizeof reply, 0) == -1 && errno == EAGAIN);
    query.header.type = 16;
    query.header.flags = 1;
    CHECK(send(route, &query, sizeof query, 0) == sizeof query);
    CHECK(recv(route, &reply, sizeof reply, 0) == sizeof reply);
    CHECK(reply.header.type == 2 && reply.status == -EOPNOTSUPP);
    CHECK(send(route, &query, 4, 0) == -1 && errno == EINVAL);
    CHECK(!close(route) && !close(uevent));
}

static void uevents(void)
{
    struct nl_address { unsigned short family, pad; unsigned port, groups; };
    struct nl_address address = {.family = AF_NETLINK, .groups = 2};
    int rx = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, 15);
    int tx = socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK, 15);
    CHECK(rx >= 0 && tx >= 0);
    CHECK(!bind(rx, (void *)&address, sizeof address));
    socklen_t size = sizeof address;
    CHECK(!getsockname(rx, (void *)&address, &size));
    CHECK(size == sizeof address && address.family == AF_NETLINK && address.groups == 2);
    CHECK(address.port == (unsigned)getpid());
    CHECK(bind(tx, (void *)&address, size) == -1 && errno == EADDRINUSE);
    address.port = address.groups = 0;
    CHECK(!bind(tx, (void *)&address, size));
    CHECK(!getsockname(tx, (void *)&address, &size));
    CHECK(address.port && address.port != (unsigned)getpid());
    unsigned port = address.port;
    int value, one = 1;
    socklen_t length = sizeof value;
    CHECK(!getsockopt(rx, SOL_SOCKET, SO_DOMAIN, &value, &length) && value == AF_NETLINK);
    CHECK(!getsockopt(rx, SOL_SOCKET, SO_TYPE, &value, &length) && value == SOCK_RAW);
    CHECK(!getsockopt(rx, SOL_SOCKET, SO_PROTOCOL, &value, &length) && value == 15);
    CHECK(!setsockopt(rx, SOL_SOCKET, SO_PASSCRED, &one, sizeof one));
    struct instruction { unsigned short code; unsigned char jt, jf; unsigned k; } filter[] = {
        {0x20, 0, 0, 0}, {0x54, 0, 0, 0xff000000}, {0x15, 0, 1, 0x61000000},
        {6, 0, 0, 4}, {6, 0, 0, 0},
    };
    struct { unsigned short count; struct instruction *code; } program = {5, filter};
    CHECK(!setsockopt(rx, SOL_SOCKET, SO_ATTACH_FILTER, &program, sizeof program));
    filter[2].jt = 20;
    CHECK(setsockopt(rx, SOL_SOCKET, SO_ATTACH_FILTER, &program, sizeof program) == -1 &&
          errno == EINVAL);
    address.port = 0;
    address.groups = 1;
    CHECK(sendto(tx, "abcde", 5, 0, (void *)&address, size) == -1 && errno == EPERM);
    address.groups = 2;
    if (getuid()) {
        CHECK(sendto(tx, "abcde", 5, 0, (void *)&address, size) == -1 && errno == EPERM);
    } else {
        char data[8];
        CHECK(sendto(tx, "wrong", 5, 0, (void *)&address, size) == 5);
        CHECK(read(rx, data, sizeof data) == -1 && errno == EAGAIN);
        CHECK(sendto(tx, "abcde", 5, 0, (void *)&address, size) == 5);
        struct pollfd pfd = {.fd = rx, .events = POLLIN};
        CHECK(poll(&pfd, 1, 500) == 1 && pfd.revents == POLLIN);
        unsigned char control[64] __attribute__((aligned(8)));
        struct iovec v = {data, sizeof data};
        struct msghdr msg = {.msg_name = &address, .msg_namelen = size, .msg_iov = &v,
                             .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof control};
        CHECK(recvmsg(rx, &msg, 0) == 4 && !memcmp(data, "abcd", 4));
        CHECK(address.family == AF_NETLINK && address.port == port && address.groups == 2);
        struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
        CHECK(c && c->cmsg_type == SCM_CREDENTIALS &&
              ((struct ucred *)CMSG_DATA(c))->pid == getpid());
    }
    CHECK(!setsockopt(rx, SOL_SOCKET, SO_DETACH_FILTER, &one, sizeof one));
    CHECK(!close(tx) && !close(rx));
}

static void pass_monitor(void)
{
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_DGRAM, 0, pair));
    int child = fork();
    CHECK(child >= 0);
    if (!child) {
        int monitor = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
        CHECK(monitor >= 0 && inotify_add_watch(monitor, "/scratch", IN_CREATE) >= 0);
        CHECK(send_fds(pair[0], &monitor, 1) == 3);
        CHECK(!close(monitor));
        _exit(0);
    }
    joined(child);
    char data[3];
    struct iovec iov = {data, sizeof data};
    unsigned char control[CMSG_SPACE(sizeof(int))] __attribute__((aligned(8)));
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control,
                         .msg_controllen = sizeof control};
    CHECK(recvmsg(pair[1], &msg, MSG_CMSG_CLOEXEC) == 3);
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    CHECK(c && c->cmsg_type == SCM_RIGHTS && c->cmsg_len == CMSG_LEN(sizeof(int)));
    int fd;
    memcpy(&fd, CMSG_DATA(c), sizeof fd);
    CHECK(fcntl(fd, F_GETFD) == FD_CLOEXEC && (fcntl(fd, F_GETFL) & O_NONBLOCK));
    char path[64];
    snprintf(path, sizeof path, "/scratch/watch-%u", getuid());
    int file = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    CHECK(file >= 0 && !close(file));
    char buffer[128] __attribute__((aligned(8)));
    CHECK(read(fd, buffer, sizeof buffer) >= (ssize_t)sizeof(struct inotify_event));
    struct inotify_event *event = (void *)buffer;
    CHECK(event->mask == IN_CREATE && !strcmp(event->name, path + strlen("/scratch/")));
    CHECK(!unlink(path) && !close(fd) && !close(pair[0]) && !close(pair[1]));
}

static void rights(void)
{
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair));
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        close(pair[0]);
        unsigned char control[128] __attribute__((aligned(8)));
        char buf[8] = {0};
        struct iovec v = {buf, 2};
        struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = control,
                           .msg_controllen = sizeof control};
        CHECK(recvmsg(pair[1], &m, MSG_PEEK | MSG_CMSG_CLOEXEC) == 2);
        int peek[5];
        CHECK(CMSG_FIRSTHDR(&m) && CMSG_FIRSTHDR(&m)->cmsg_len == CMSG_LEN(sizeof peek));
        memcpy(peek, CMSG_DATA(CMSG_FIRSTHDR(&m)), sizeof peek);
        for (unsigned i = 0; i < 5; ++i) CHECK(!close(peek[i]));
        m.msg_controllen = sizeof control;
        CHECK(recvmsg(pair[1], &m, MSG_CMSG_CLOEXEC) == 2 && !memcmp(buf, "ab", 2));
        CHECK(!(m.msg_flags & MSG_CTRUNC));
        struct cmsghdr *c = CMSG_FIRSTHDR(&m);
        int fd[5];
        CHECK(c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS);
        CHECK(c->cmsg_len == CMSG_LEN(sizeof fd));
        memcpy(fd, CMSG_DATA(c), sizeof fd);
        for (unsigned i = 0; i < 5; ++i) CHECK(fcntl(fd[i], F_GETFD) == FD_CLOEXEC);
        CHECK(read(pair[1], buf, 1) == 1 && buf[0] == 'c');
        CHECK(read(fd[0], buf, 3) == 3 && !memcmp(buf, "ach", 3));
        CHECK(read(fd[1], buf, 2) == 2 && !memcmp(buf, "xy", 2));
        CHECK(write(fd[2], "p", 1) == 1);
        CHECK(eventfd_write(fd[3], 17) == 0);
        CHECK(write(fd[4], "s", 1) == 1);
        for (unsigned i = 0; i < 5; ++i) CHECK(!close(fd[i]));
        close(pair[1]);
        _exit(0);
    }
    close(pair[1]);
    /* fork 後に初めて作る。送信時に番号だけをコピーしても子では使えない。 */
    int p[2], sp[2];
    CHECK(!pipe(p) && !socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sp));
    int file = open("/data", O_RDONLY), memory = memfd_create("transfer", 0);
    int event = eventfd(0, EFD_NONBLOCK);
    CHECK(file >= 0 && memory >= 0 && event >= 0);
    CHECK(lseek(file, 1, SEEK_SET) == 1);
    CHECK(write(memory, "xyz", 3) == 3 && !lseek(memory, 0, SEEK_SET));
    int fds[] = {file, memory, p[1], event, sp[1]};
    CHECK(send_fds(pair[0], fds, 5) == 3);
    close(p[1]);
    close(sp[1]);
    joined(pid);
    char ch;
    eventfd_t value;
    CHECK(read(file, &ch, 1) == 1 && ch == 'a');
    CHECK(read(memory, &ch, 1) == 1 && ch == 'z');
    CHECK(read(p[0], &ch, 1) == 1 && ch == 'p');
    CHECK(!eventfd_read(event, &value) && value == 17);
    CHECK(read(sp[0], &ch, 1) == 1 && ch == 's');
    CHECK(!read(pair[0], &ch, 1));
    close(file); close(memory); close(event); close(pair[0]); close(sp[0]); close(p[0]);
}

static void listener(void)
{
    struct sockaddr_un addr = {.sun_family = AF_UNIX, .sun_path = "/scratch/service.sock"};
    int server = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(server >= 0 && !bind(server, (void *)&addr, sizeof addr));
    struct stat st;
    CHECK(!stat(addr.sun_path, &st) && S_ISSOCK(st.st_mode));
    CHECK(!listen(server, 4));
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        close(server);
        int client = socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK(client >= 0 && !connect(client, (void *)&addr, sizeof addr));
        CHECK(send(client, "hello", 5, 0) == 5 && !shutdown(client, SHUT_WR));
        char c;
        CHECK(read(client, &c, 1) == 1 && c == '!');
        close(client);
        _exit(0);
    }
    int peer = accept4(server, NULL, NULL, SOCK_CLOEXEC);
    CHECK(peer >= 0 && fcntl(peer, F_GETFD) == FD_CLOEXEC);
    CHECK(!unlink(addr.sun_path));
    struct ucred cred;
    socklen_t length = sizeof cred;
    CHECK(!getsockopt(peer, SOL_SOCKET, SO_PEERCRED, &cred, &length));
    CHECK(cred.pid == pid && cred.uid == getuid());
    int ep = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLIN, .data.fd = peer};
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, peer, &event));
    CHECK(epoll_wait(ep, &event, 1, 2000) == 1 && event.data.fd == peer);
    char buf[8];
    CHECK(recv(peer, buf, sizeof buf, MSG_PEEK) == 5 && !memcmp(buf, "hello", 5));
    CHECK(read(peer, buf, sizeof buf) == 5 && !read(peer, buf, sizeof buf));
    CHECK(write(peer, "!", 1) == 1);
    joined(pid);
    close(ep); close(peer); close(server);
}

static void packets(void)
{
    struct sockaddr_un addr = {.sun_family = AF_UNIX, .sun_path = "\0ab\0cd"};
    int a = socket(AF_UNIX, SOCK_DGRAM, 0), b = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    CHECK(a >= 0 && b >= 0 && !bind(b, (void *)&addr, 8));
    CHECK(bind(a, (void *)&addr, 8) < 0 && errno == EADDRINUSE);
    CHECK(!connect(a, (void *)&addr, 8));
    char buf[8];
    CHECK(read(b, buf, 1) < 0 && errno == EAGAIN);
    CHECK(send(a, "123", 3, 0) == 3 && recv(b, buf, 1, MSG_TRUNC) == 3 && buf[0] == '1');
    int p[2];
    CHECK(!pipe(p));
    int bad[] = {p[1], -1};
    CHECK(send_fds(a, bad, 2) < 0 && errno == EBADF);
    CHECK(read(b, buf, 1) < 0 && errno == EAGAIN);
    CHECK(send_fds(a, &p[1], 1) == 3);
    close(p[1]);
    struct iovec v = {buf, sizeof buf};
    struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1};
    CHECK(recvmsg(b, &m, 0) == 3 && (m.msg_flags & MSG_CTRUNC));
    CHECK(!read(p[0], buf, 1));
    close(p[0]); close(a); close(b);
}

static void sender_exit(void)
{
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    int child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(pair[0]);
        int file = open("/data", O_RDONLY);
        CHECK(file >= 0 && send_fds(pair[1], &file, 1) == 3);
        close(file);
        _exit(0);
    }
    close(pair[1]);
    joined(child);
    char buf[8];
    struct iovec v = {buf, sizeof buf};
    unsigned char control[CMSG_SPACE(sizeof(int))] __attribute__((aligned(8)));
    struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = control,
                       .msg_controllen = sizeof control};
    CHECK(recvmsg(pair[0], &m, 0) == 3 && !(m.msg_flags & MSG_CTRUNC));
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    CHECK(c && c->cmsg_type == SCM_RIGHTS && c->cmsg_len == CMSG_LEN(sizeof(int)));
    int file;
    memcpy(&file, CMSG_DATA(c), sizeof file);
    CHECK(read(file, buf, 7) == 7 && !memcmp(buf, "PachaOS", 7));
    close(file);
    close(pair[0]);
}

static void credentials(void)
{
    int pair[2], enabled = 1;
    CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair));
    CHECK(!setsockopt(pair[1], SOL_SOCKET, SO_PASSCRED, &enabled, sizeof enabled));
    int fd = open("/dev/null", O_RDWR);
    CHECK(fd >= 0 && send_fds(pair[0], &fd, 1) == 3);
    int original = dup(fd);
    close(fd);
    close(pair[0]);
    char buf[8];
    struct iovec v = {buf, sizeof buf};
    unsigned char control[128] __attribute__((aligned(8)));
    struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = control,
                       .msg_controllen = sizeof control};
    CHECK(recvmsg(pair[1], &m, 0) == 3 && !(m.msg_flags & MSG_CTRUNC));
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    CHECK(c && c->cmsg_type == SCM_CREDENTIALS && c->cmsg_len == CMSG_LEN(sizeof(struct ucred)));
    struct ucred cred;
    memcpy(&cred, CMSG_DATA(c), sizeof cred);
    CHECK(cred.pid == getpid() && cred.uid == getuid() && cred.gid == getgid());
    c = CMSG_NXTHDR(&m, c);
    CHECK(c && c->cmsg_type == SCM_RIGHTS && c->cmsg_len == CMSG_LEN(sizeof fd));
    memcpy(&fd, CMSG_DATA(c), sizeof fd);
    CHECK(!syscall(SYS_kcmp, getpid(), getpid(), 0, original, fd));
    close(original);
    CHECK(!fcntl(fd, F_GETFD) && write(fd, "x", 1) == 1 && !read(fd, buf, 1));
    close(fd);
    close(pair[1]);
}

static void cycle(void)
{
    int pair[2], pipefd[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    CHECK(!pipe2(pipefd, O_NONBLOCK));
    /* 二つのキューが相互に保持する FD と未読の書込端を残す。 */
    int fds[] = {pair[0], pipefd[1]};
    CHECK(send_fds(pair[0], fds, 2) == 3);
    CHECK(send_fds(pair[1], &pair[1], 1) == 3);
    close(pipefd[1]);
    close(pair[0]);
    close(pair[1]);
    struct pollfd reader = {.fd = pipefd[0], .events = POLLIN};
    CHECK(poll(&reader, 1, 2000) == 1 && (reader.revents & POLLHUP));
    char byte;
    CHECK(!read(pipefd[0], &byte, 1));
    close(pipefd[0]);
}

static void hold_name(void)
{
    struct sockaddr_un addr = {.sun_family = AF_UNIX, .sun_path = "\0same"};
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd >= 0 && !bind(fd, (void *)&addr, 7) && !listen(fd, 1));
    puts("UNIX name reserved");
    fflush(stdout);
    CHECK(getchar() == '\n');
    close(fd);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "hold")) { hold_name(); return 0; }
    pass_monitor();
    isolated_netlink();
    uevents();
    socket_options();
    sender_exit();
    credentials();
    cycle();
    listener();
    packets();
    rights();
    puts("Linux UNIX sockets and SCM_RIGHTS passed");
    return 0;
}
