#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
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
    sender_exit();
    credentials();
    cycle();
    listener();
    packets();
    rights();
    puts("Linux UNIX sockets and SCM_RIGHTS passed");
    return 0;
}
