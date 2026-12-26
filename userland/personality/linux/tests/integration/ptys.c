#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/inotify.h>
#include <sys/sysmacros.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

struct pair {
    int master;
    int slave;
    char path[64];
};

static void check(int ok, const char *what)
{
    if (!ok) {
        fprintf(stderr, "PTY test failed: %s (errno %d)\n", what, errno);
        exit(1);
    }
}

static void open_pair(struct pair *pair)
{
    pair->master = posix_openpt(O_RDWR | O_NOCTTY);
    check(pair->master >= 0, "posix_openpt");
    int locked;
    check(ioctl(pair->master, TIOCGPTLCK, &locked) == 0 && locked, "initial lock");
    check(grantpt(pair->master) == 0, "grantpt");
    check(ptsname_r(pair->master, pair->path, sizeof pair->path) == 0, "ptsname");
    check(open(pair->path, O_RDWR | O_NOCTTY) < 0 && errno == EIO, "locked slave");
    check(unlockpt(pair->master) == 0, "unlockpt");
    pair->slave = ioctl(pair->master, TIOCGPTPEER, O_RDWR | O_NOCTTY);
    check(pair->slave >= 0, "TIOCGPTPEER");
}

static int listed(const char *path)
{
    const char *name = strrchr(path, '/') + 1;
    DIR *dir = opendir("/dev/pts");
    check(dir != NULL, "opendir");
    struct dirent *entry;
    int found = 0;
    while ((entry = readdir(dir))) {
        if (!strcmp(entry->d_name, name)) {
            found = 1;
            break;
        }
    }
    closedir(dir);
    return found;
}

static void configure(const struct pair *pair, int rows)
{
    check(listed(pair->path), "devpts entry");
    char name[64];
    check(ttyname_r(pair->slave, name, sizeof name) == 0, "ttyname");
    check(!strcmp(pair->path, name), "slave path");

    struct stat path, slave;
    check(stat(name, &path) == 0, "stat");
    check(fstat(pair->slave, &slave) == 0, "fstat");
    check(S_ISCHR(path.st_mode) && path.st_rdev == slave.st_rdev &&
          path.st_ino == slave.st_ino, "devpts identity");

    /* 所有者の書き込みを落とし、グループの許可だけを残す。 */
    check(chmod(name, 0420) == 0, "restrict slave");
    if (getuid() == 0) {
        check(access(name, W_OK) == 0, "root slave write access");
    } else {
        check(access(name, W_OK) < 0 && errno == EACCES, "slave write access");
    }
    check(access(name, R_OK) == 0, "slave read access");
    check(chmod(name, 0620) == 0, "restore slave");
    check(access(name, R_OK | W_OK) == 0, "restored access");

    struct winsize size = {.ws_row = rows, .ws_col = 80};
    check(ioctl(pair->master, TIOCSWINSZ, &size) == 0, "set winsize");
    struct termios attr;
    check(tcgetattr(pair->slave, &attr) == 0, "tcgetattr");
    /* glibc の tcgetattr は c_cflag に入力速度を補うことがあるので、
     * 共通の 36 バイトは同じカーネル形式の TCGETS と比較する。 */
    unsigned int raw[9];
    check(!ioctl(pair->slave, TCGETS, raw), "TCGETS");
    unsigned int extended[12] = {[11] = 12345};
    check(!ioctl(pair->slave, 0x802c542aU, extended), "TCGETS2");
    check(!memcmp(extended, raw, sizeof raw) && extended[9] && extended[10] && extended[11] == 12345,
          "termios2 contents and length");
    check(ioctl(pair->slave, 0x802c542aU, NULL) < 0 && errno == EFAULT, "TCGETS2 null");
    unsigned old = extended[3];
    extended[3] ^= ECHO;
    check(!ioctl(pair->slave, 0x402c542bU, extended), "TCSETS2");
    check(!tcgetattr(pair->slave, &attr) && attr.c_lflag == (old ^ ECHO), "TCSETS2 echo");
    extended[3] = old;
    check(!ioctl(pair->slave, 0x402c542cU, extended), "TCSETSW2");
    check(!ioctl(pair->slave, 0x402c542dU, extended), "TCSETSF2");
    extended[2] = (extended[2] & ~CBAUD) | 0x1000;
    check(ioctl(pair->slave, 0x402c542bU, extended) == -1 && errno == EOPNOTSUPP, "BOTHER");
    check(!tcgetattr(pair->slave, &attr) && attr.c_lflag == old, "restored flags");
    cfmakeraw(&attr);
    check(tcsetattr(pair->slave, TCSANOW, &attr) == 0, "tcsetattr");

    char c;
    check(fcntl(pair->master, F_SETFL, O_NONBLOCK) == 0, "nonblocking");
    check(read(pair->master, &c, 1) < 0 && errno == EAGAIN, "empty read");
    int packet = 1;
    check(ioctl(pair->slave, TIOCPKT, &packet) < 0 && errno == ENOTTY, "slave packet mode");
    check(!ioctl(pair->master, TIOCPKT, &packet), "enable packet mode");
    packet = 0;
    check(!ioctl(pair->master, TIOCGPKT, &packet) && packet == 1, "query packet mode");
    check(write(pair->slave, "x", 1) == 1, "packet write");
    struct pollfd ready = {.fd = pair->master, .events = POLLIN};
    check(poll(&ready, 1, 5000) == 1, "packet poll");
    char data[2];
    check(read(pair->master, data, sizeof data) == 2 && !data[0] && data[1] == 'x', "packet read");
    packet = 0;
    check(!ioctl(pair->master, TIOCPKT, &packet), "disable packet mode");
}

/* 送信者で閉じた後も、受信キューが master の寿命を保持する。 */
static int transfer_master(int master)
{
    int sockets[2];
    check(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, "socketpair");
    _Alignas(struct cmsghdr) unsigned char control[CMSG_SPACE(sizeof(int))] = {0};
    char c = 'x';
    struct iovec iov = {&c, 1};
    struct msghdr msg = {
        .msg_iov = &iov,
        .msg_iovlen = 1,
        .msg_control = control,
        .msg_controllen = sizeof control,
    };
    struct cmsghdr *cms = CMSG_FIRSTHDR(&msg);
    cms->cmsg_level = SOL_SOCKET;
    cms->cmsg_type = SCM_RIGHTS;
    cms->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cms), &master, sizeof master);
    check(sendmsg(sockets[0], &msg, 0) == 1, "send master");
    close(master);
    memset(control, 0, sizeof control);
    check(recvmsg(sockets[1], &msg, MSG_CMSG_CLOEXEC) == 1, "receive master");
    cms = CMSG_FIRSTHDR(&msg);
    check(cms && cms->cmsg_type == SCM_RIGHTS && cms->cmsg_len == CMSG_LEN(sizeof(int)),
          "master control message");
    memcpy(&master, CMSG_DATA(cms), sizeof master);
    check(fcntl(master, F_GETFD) == FD_CLOEXEC, "received descriptor flags");
    int flags = fcntl(master, F_GETFL);
    check(flags >= 0 && (flags & O_NONBLOCK), "shared status flags");
    close(sockets[0]);
    close(sockets[1]);
    return master;
}

static _Noreturn void child_io(int input, int output, int rows, char id)
{
    int tty = open("/dev/tty", O_RDWR);
    check(tty >= 0, "open controlling tty");
    check(tcgetpgrp(tty) == getpid(), "controlling tty foreground");
    check(tcgetsid(input) == getpid(), "slave session");
    struct winsize size;
    check(ioctl(tty, TIOCGWINSZ, &size) == 0 && size.ws_row == rows, "private winsize");
    check(write(output, &id, 1) == 1, "slave write");
    char answer;
    check(read(input, &answer, 1) == 1 && answer == id, "slave read");
    _exit(0);
}

static pid_t start_child(const struct pair *own, const struct pair *other, const char *program)
{
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (pid) {
        return pid;
    }

    close(own->master);
    close(other->master);
    close(other->slave);
    check(setsid() == getpid(), "setsid");
    check(ioctl(own->slave, TIOCSCTTY, 0) == 0, "TIOCSCTTY");
    check(tcsetpgrp(own->slave, getpid()) == 0, "set foreground");

    /* 一方だけ SSH サーバーのように slave を標準入出力にして exec する。 */
    if (program) {
        check(dup2(own->slave, 0) == 0, "dup slave stdin");
        check(dup2(own->slave, 1) == 1, "dup slave stdout");
        close(own->slave);
        execlp(program, program, "--child", (char *)NULL);
        check(0, "exec child");
    }
    child_io(own->slave, own->slave, 41, 'B');
}

static void check_master(int master, pid_t pid, char id)
{
    struct pollfd pfd = {.fd = master, .events = POLLIN};
    check(poll(&pfd, 1, 5000) == 1 && (pfd.revents & POLLIN), "master poll");
    check(tcgetsid(master) == pid, "master session");
    check(tcgetpgrp(master) == pid, "master foreground");
    char received;
    check(read(master, &received, 1) == 1 && received == id, "master read");
    check(write(master, &id, 1) == 1, "master write");
}

static void finish(const struct pair *pair, pid_t child)
{
    int status;
    check(waitpid(child, &status, 0) == child, "waitpid");
    check(WIFEXITED(status) && !WEXITSTATUS(status), "child status");
    close(pair->master);
    for (int i = 0; i < 100 && listed(pair->path); ++i) {
        usleep(1000);
    }
    check(!listed(pair->path), "devpts cleanup");
}

static void virtual_console(void)
{
    struct stat st;
    check(stat("/dev/tty7", &st) == 0 && S_ISCHR(st.st_mode) &&
          st.st_rdev == makedev(4, 7), "VT device");
    check(stat("/dev/tty64", &st) == -1 && errno == ENOENT, "VT range");
    check(stat("/dev/pts/16777223", &st) == -1 && errno == ENOENT, "no devpts alias");
    if (geteuid()) {
        check(open("/dev/tty7", O_RDWR | O_NOCTTY) == -1 && errno == EACCES, "VT ownership");
        return;
    }
    int notify = inotify_init1(IN_NONBLOCK);
    int watch = inotify_add_watch(notify, "/dev/tty7", IN_CLOSE_WRITE);
    check(watch >= 0, "VT watch");
    int tty = open("/dev/tty7", O_RDWR | O_NOCTTY);
    check(tty >= 0 && isatty(tty), "open VT");
    check(fstat(tty, &st) == 0 && st.st_rdev == makedev(4, 7), "VT descriptor");
    check(close(tty) == 0, "VT close");
    struct inotify_event event;
    check(read(notify, &event, sizeof event) == sizeof event &&
          event.wd == watch && event.mask == IN_CLOSE_WRITE, "VT close notification");
    close(notify);
    int path = open("/dev/tty7", O_PATH | O_CLOEXEC);
    check(path >= 0 && fchownat(path, "", 0, 5, AT_EMPTY_PATH) == 0, "VT reset owner");
    check(fstat(path, &st) == 0 && st.st_gid == 5, "VT ownership after close");
    close(path);
    check(chown("/dev/tty7", 0, 0) == 0, "restore VT group");
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--child")) {
        child_io(0, 1, 27, 'A');
    }

    virtual_console();
    struct pair a, b;
    open_pair(&a);
    check(openpty(&b.master, &b.slave, b.path, NULL, NULL) == 0, "openpty");
    check(strcmp(a.path, b.path) != 0, "unique slave names");
    configure(&a, 27);
    configure(&b, 41);
    a.master = transfer_master(a.master);

    /* 同時に制御端末を取得した二つのセッションを親から操作する。 */
    pid_t first = start_child(&a, &b, argv[0]);
    pid_t second = start_child(&b, &a, NULL);
    close(a.slave);
    close(b.slave);
    check_master(a.master, first, 'A');
    finish(&a, first);
    check(listed(b.path), "independent lifetime");
    check_master(b.master, second, 'B');
    finish(&b, second);
    puts("Linux multiple PTYs passed");
    return 0;
}
