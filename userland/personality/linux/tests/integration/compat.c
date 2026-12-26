#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "compat failed at %d errno=%d\n", __LINE__, errno); _exit(93); \
} } while (0)

static void files(void)
{
    /* dpkg-preconfigure が / で行う stat(".") と同じ引数の渡し方。 */
    struct stat st;
    CHECK(!chdir("/"));
    CHECK(!syscall(SYS_newfstatat, (long)(unsigned int)AT_FDCWD, ".", &st, 0));
    CHECK(S_ISDIR(st.st_mode));
    CHECK(syscall(SYS_newfstatat, (long)(unsigned int)-2, ".", &st, 0) == -1 && errno == EBADF);

    int dir = open("/scratch", O_DIRECTORY | O_RDONLY);
    CHECK(dir >= 0);
    int fd = openat(dir, "source", O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(!fchmod(fd, 0640));
    CHECK(!fchown(fd, getuid(), getgid()));
    CHECK(!fallocate(fd, 0, 0, 4096));
    CHECK(!fdatasync(fd));
    CHECK(!flock(fd, LOCK_EX | LOCK_NB));
    CHECK(!flock(fd, LOCK_UN));
    CHECK(!linkat(dir, "source", dir, "hard", 0));
    CHECK(!renameat(dir, "hard", dir, "renamed"));
    CHECK(!symlinkat("renamed", dir, "soft"));
    char text[32];
    CHECK(readlinkat(dir, "soft", text, sizeof text) == 7 && !memcmp(text, "renamed", 7));
    CHECK(!fstatat(dir, "soft", &st, 0) && st.st_nlink == 2 && st.st_size == 4096);
    CHECK((st.st_mode & 0777) == 0640);
    struct timespec times[] = {{123, 0}, {456, 789}};
    CHECK(!utimensat(dir, "source", times, 0));
    CHECK(!fstat(fd, &st) && st.st_mtim.tv_sec == 456 && st.st_mtim.tv_nsec == 789);
    CHECK(!stat("/scratch/soft", &st) && st.st_mtim.tv_sec == 456 && st.st_mtim.tv_nsec == 789);
    unsigned long info[32] = {0};
    CHECK(!syscall(SYS_statx, dir, "soft", 0, 0x7ff, info));
    CHECK(info[5] == 4096 && info[14] == 456 && info[15] == 789);
    CHECK(!syscall(SYS_statx, AT_FDCWD, "/proc/self/status", 0, 0x7ff, info));
    struct statfs fs;
    CHECK(!fstatfs(fd, &fs) && fs.f_type == 0xef53);
    CHECK(!statfs("/scratch", &fs) && fs.f_blocks > 0);
    CHECK(!syncfs(fd));
    CHECK(!unlinkat(dir, "source", 0) && !unlinkat(dir, "soft", 0));
    CHECK(!unlinkat(dir, "renamed", 0));
    close(fd);
    close(dir);
}

/* 一回のシステムコールで共有窓を何度も使う。先頭だけが一致する破損と、
 * 同じ範囲への上書きを検出するため、位置ごとに異なる内容を照合する。 */
static void check_contents(int fd, const unsigned char *expected, size_t length)
{
    struct stat st;
    CHECK(!fstat(fd, &st));
    CHECK(st.st_size == (off_t)length);

    unsigned char bytes[4096];
    for (size_t at = 0; at < length;) {
        ssize_t n = pread(fd, bytes, sizeof bytes, at);
        CHECK(n > 0 && (size_t)n <= length - at);
        CHECK(!memcmp(bytes, expected + at, n));
        at += n;
    }
}

static void large_writes(void)
{
    static unsigned char data[128 * 1024];
    for (size_t i = 0; i < sizeof data; ++i) {
        data[i] = (i * 37) ^ (i >> 8) ^ (i >> 16);
    }

    int fd = open("/scratch/large", O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(write(fd, data, sizeof data) == sizeof data);
    static unsigned char full[sizeof data];
    CHECK(pread(fd, full, sizeof full, 0) == sizeof full && !memcmp(full, data, sizeof full));
    CHECK(!lseek(fd, 0, SEEK_SET));
    CHECK(read(fd, full, sizeof full) == sizeof full && !memcmp(full, data, sizeof full));
    check_contents(fd, data, sizeof data);

    /* 両端を残したまま途中から置換する。ファイル位置は末尾に残る。 */
    size_t start = 73;
    size_t length = sizeof data - start - 17;
    for (size_t i = start; i < start + length; ++i) {
        data[i] ^= 0xff;
    }
    CHECK(pwrite(fd, data + start, length, start) == (ssize_t)length);
    CHECK(lseek(fd, 0, SEEK_CUR) == sizeof data);
    check_contents(fd, data, sizeof data);

    CHECK(!ftruncate(fd, 0));
    CHECK(lseek(fd, 0, SEEK_SET) == 0);
    size_t split = 65537;
    struct iovec parts[] = {{data, split}, {data + split, sizeof data - split}};
    CHECK(writev(fd, parts, 2) == sizeof data);
    check_contents(fd, data, sizeof data);
    CHECK(!close(fd));
    CHECK(!unlink("/scratch/large"));
}

static void limits(void)
{
    struct rlimit original;
    CHECK(!getrlimit(RLIMIT_NOFILE, &original));
    int fd = open("/data", O_RDONLY);
    CHECK(fd >= 0 && dup2(fd, 19) == 19);
    int second = open("/data", O_RDONLY);
    CHECK(second >= 0);
    CHECK(!syscall(SYS_kcmp, getpid(), getpid(), 0, fd, 19));
    CHECK(syscall(SYS_kcmp, getpid(), getpid(), 0, fd, second) > 0);
    close(second);
    CHECK(syscall(SYS_kcmp, getpid(), getpid(), 0, fd, second) < 0 && errno == EBADF);
    struct rlimit small = {fd + 1, original.rlim_max};
    CHECK(!setrlimit(RLIMIT_NOFILE, &small));
    CHECK(dup(fd) < 0 && errno == EMFILE);
    CHECK(dup2(fd, 20) < 0 && errno == EBADF);
    CHECK(fcntl(19, F_GETFD) == 0);
    CHECK(!prlimit(0, RLIMIT_NOFILE, &original, &small) && small.rlim_cur == (unsigned)fd + 1);
    CHECK(!syscall(SYS_close_range, 19, ~0u, 4) && fcntl(19, F_GETFD) == FD_CLOEXEC);
    CHECK(!syscall(SYS_close_range, 19, ~0u, 0) && fcntl(19, F_GETFD) < 0 && errno == EBADF);
    close(fd);
}

static void system_info(void)
{
    CHECK(!syscall(SYS_unshare, CLONE_FS | CLONE_FILES));
    CHECK(syscall(SYS_unshare, CLONE_NEWNS) < 0 && errno == EPERM);
    CHECK(syscall(SYS_clone, CLONE_NEWNS | SIGCHLD, 0, 0, 0, 0) < 0 && errno == EPERM);
    unsigned long args[11] = {[0] = CLONE_NEWNS, [4] = SIGCHLD};
    CHECK(syscall(SYS_clone3, args, sizeof args) < 0 && errno == EPERM);
    CHECK(!syscall(SYS_membarrier, 0, 0));
    CHECK(syscall(SYS_getxattr, "/data", "user.test", NULL, 0) < 0 && errno == ENODATA);
    CHECK(syscall(SYS_flistxattr, -1, NULL, 0) < 0 && errno == EBADF);
    unsigned long mask[16] = {0};
    CHECK(syscall(SYS_sched_getaffinity, 0, sizeof mask, mask) > 0 && (mask[0] & 1));
    struct sched_param param;
    CHECK(!syscall(SYS_sched_getparam, 0, &param) && !param.sched_priority);
    CHECK(syscall(SYS_sched_getscheduler, 0) == SCHED_OTHER);
    struct timeval tv;
    CHECK(!syscall(SYS_gettimeofday, &tv, NULL));
    CHECK(syscall(SYS_time, NULL) >= tv.tv_sec);
    struct rusage usage;
    CHECK(!getrusage(RUSAGE_SELF, &usage));
    CHECK(usage.ru_utime.tv_usec || usage.ru_stime.tv_usec);
    unsigned int header[] = {0x20080522, 0}, caps[6];
    CHECK(!syscall(SYS_capget, header, caps));
    if (!geteuid()) {
        CHECK(caps[0] && caps[0] == caps[1] && !caps[2]);
        CHECK(caps[3] == caps[4] && !caps[5]);
    } else {
        for (int i = 0; i < 6; ++i) CHECK(!caps[i]);
    }
    /* 許可集合に含まれないビットの有効化は UID によらず失敗する。 */
    caps[0] |= 1;
    caps[1] &= ~1u;
    CHECK(syscall(SYS_capset, header, caps) < 0 && errno == EPERM);
}

static void batch(void)
{
    int fd[2];
    CHECK(!socketpair(AF_UNIX, SOCK_DGRAM, 0, fd));
    char bytes[] = "ab";
    struct iovec v[] = {{bytes, 1}, {bytes + 1, 1}};
    struct mmsghdr messages[2] = {0};
    for (int i = 0; i < 2; ++i) {
        messages[i].msg_hdr.msg_iov = v + i;
        messages[i].msg_hdr.msg_iovlen = 1;
    }
    CHECK(sendmmsg(fd[0], messages, 2, 0) == 2);
    memset(bytes, 0, 2);
    CHECK(recvmmsg(fd[1], messages, 2, MSG_WAITFORONE, NULL) == 2);
    CHECK(messages[0].msg_len == 1 && messages[1].msg_len == 1 && !memcmp(bytes, "ab", 2));
    close(fd[0]);
    close(fd[1]);
}

static void shared_memory(void)
{
    int key = 0x13579;
    int id = shmget(key, 12288, IPC_CREAT | IPC_EXCL | 0600);
    CHECK(id >= 0 && shmget(key, 0, 0) == id);
    CHECK(shmget(key, 1, IPC_CREAT | IPC_EXCL | 0600) < 0 && errno == EEXIST);
    char *base = shmat(id, NULL, 0);
    CHECK(base != (void *)-1);
    base[8192] = 42;
    int child = fork();
    CHECK(child >= 0);
    if (!child) {
        struct shmid_ds ds;
        CHECK(!shmctl(id, IPC_STAT, &ds) && ds.shm_nattch == 2 && ds.shm_segsz == 12288);
        CHECK(base[8192] == 42);
        base[0] = 17;
        CHECK(!shmdt(base));
        char *ro = shmat(id, NULL, SHM_RDONLY);
        CHECK(ro != (void *)-1 && ro[0] == 17);
        CHECK(mprotect(ro, 4096, PROT_READ | PROT_WRITE) < 0);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(base[0] == 17);
    struct shmid_ds ds;
    CHECK(!shmctl(id, IPC_STAT, &ds) && ds.shm_nattch == 1);
    CHECK(!shmctl(id, IPC_RMID, NULL));
    CHECK(shmget(key, 0, 0) < 0 && errno == ENOENT);
    CHECK(!munmap(base + 4096, 4096));
    char *other = mmap(base + 4096, 4096, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    CHECK(other == base + 4096);
    other[0] = 5;
    CHECK(!shmdt(base) && other[0] == 5);
    CHECK(shmctl(id, IPC_STAT, &ds) < 0 && errno == EINVAL);
    CHECK(!munmap(other, 4096));
}

static void private_memory(void)
{
    char *base = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(base != MAP_FAILED);
    base[0] = 123;
    unsigned char vec;
    CHECK(!mincore(base, 4096, &vec) && (vec & 1));
    char *next = mremap(base, 4096, 16384, MREMAP_MAYMOVE);
    CHECK(next != MAP_FAILED && next[0] == 123 && !next[8192]);
    struct rlimit old;
    CHECK(!getrlimit(RLIMIT_MEMLOCK, &old));
    CHECK(!setrlimit(RLIMIT_MEMLOCK, &(struct rlimit){4096, old.rlim_max}));
    CHECK(!mlock(next, 4096) && !mlock(next + 4, 1));
    CHECK(mlock(next, 8192) < 0 && errno == ENOMEM);
    CHECK(madvise(next, 4096, MADV_DONTNEED) < 0 && errno == EINVAL && next[0] == 123);
    CHECK(!munlock(next, 4096));
    CHECK(!mlock(next + 12288, 4096));
    CHECK(!mincore(next + 12288, 4096, &vec) && (vec & 1));
    CHECK(!munlock(next + 12288, 4096));
    CHECK(!setrlimit(RLIMIT_MEMLOCK, &old));
    CHECK(!madvise(next, 4096, MADV_DONTNEED) && !next[0]);
    CHECK(mremap(next, 16384, 4096, 0) == next);
    CHECK(!munmap(next, 4096));
    CHECK(mincore(next, 4096, &vec) < 0 && errno == ENOMEM);
}

static void child_events(void)
{
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        pause();
        _exit(99);
    }
    int fd = syscall(SYS_pidfd_open, pid, 0);
    CHECK(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    unsigned int fields[18] = {8};
    CHECK(!syscall(SYS_ioctl, fd, 0xc048ff0b, fields));
    CHECK(fields[0] == 7 && fields[4] == pid && fields[5] == pid && fields[6] == getpid());
    CHECK(fields[7] == getuid() && fields[8] == getgid());
    struct pollfd item = {.fd = fd, .events = POLLIN};
    CHECK(!poll(&item, 1, 0));
    CHECK(!syscall(SYS_pidfd_send_signal, fd, SIGKILL, NULL, 0));
    CHECK(poll(&item, 1, 2000) == 1 && (item.revents & POLLIN));
    siginfo_t info;
    CHECK(!syscall(SYS_waitid, 3, fd, &info, WEXITED, NULL));
    CHECK(info.si_pid == pid && info.si_status == SIGKILL);
    CHECK(poll(&item, 1, 0) == 1 && (item.revents & POLLIN));
    close(fd);
}

static void timers(void)
{
    sigset_t set, old;
    sigemptyset(&set);
    sigaddset(&set, SIGALRM);
    CHECK(!sigprocmask(SIG_BLOCK, &set, &old));
    struct itimerval timer = {.it_value.tv_usec = 30000, .it_interval.tv_usec = 30000};
    CHECK(!setitimer(ITIMER_REAL, &timer, NULL));
    CHECK(!getitimer(ITIMER_REAL, &timer) && timer.it_interval.tv_usec == 30000);
    struct timespec limit = {1, 0};
    CHECK(sigtimedwait(&set, NULL, &limit) == SIGALRM);
    CHECK(sigtimedwait(&set, NULL, &limit) == SIGALRM);
    CHECK(!setitimer(ITIMER_REAL, &(struct itimerval){0}, &timer));
    CHECK(timer.it_interval.tv_usec == 30000);
    CHECK(!sigprocmask(SIG_SETMASK, &old, NULL));
}

static void notifications(void)
{
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    CHECK(fd >= 0);
    unsigned mask = IN_CREATE | IN_MODIFY | IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE;
    int wd = inotify_add_watch(fd, "/scratch", mask | IN_ONLYDIR);
    CHECK(wd > 0);
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        int file = open("/scratch/a", O_CREAT | O_EXCL | O_RDWR, 0600);
        CHECK(file >= 0 && write(file, "a", 1) == 1);
        close(file);
        CHECK(!rename("/scratch/a", "/scratch/b"));
        CHECK(!unlink("/scratch/b"));
        _exit(0);
    }
    struct pollfd item = {fd, POLLIN, 0};
    CHECK(poll(&item, 1, 2000) == 1 && item.revents == POLLIN);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    _Alignas(8) char buf[1024];
    CHECK(read(fd, buf, 1) < 0 && errno == EINVAL);
    int bytes = read(fd, buf, sizeof buf);
    unsigned cookie = 0;
    for (int at = 0; at < bytes;) {
        struct inotify_event *e = (void *)(buf + at);
        CHECK(e->wd == wd && (mask & e->mask));
        CHECK(!strcmp(e->name, (e->mask & (IN_MOVED_TO | IN_DELETE)) ? "b" : "a"));
        mask &= ~e->mask;
        if (e->mask == IN_MOVED_FROM) cookie = e->cookie;
        if (e->mask == IN_MOVED_TO) CHECK(cookie && cookie == e->cookie);
        at += sizeof *e + e->len;
    }
    CHECK(!mask && !poll(&item, 1, 0));
    CHECK(!inotify_rm_watch(fd, wd));
    CHECK(read(fd, buf, sizeof buf) == sizeof(struct inotify_event));
    CHECK(((struct inotify_event *)buf)->mask == IN_IGNORED);
    CHECK(read(fd, buf, sizeof buf) < 0 && errno == EAGAIN);
    close(fd);
}

/* 先頭を 1 ページずらし、端数のある EOF とその後ろを同時に置き換える。 */
static void private_file(void)
{
    const char *path = "/scratch/mapped";
    const size_t page = 4096;
    const size_t length = 1024 * 1024;
    const size_t last = length - 2 * page + 16;
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(pwrite(fd, "A", 1, page) == 1);
    /* ファイル先頭以外から写像し、固定ページの管理単位をまたいで読む。 */
    for (unsigned char i = 56; i < 80; ++i)
        CHECK(pwrite(fd, &i, 1, (i + 1) * page) == 1);
    CHECK(pwrite(fd, "Z", 1, page + last) == 1);
    CHECK(!close(fd));
    fd = open(path, O_RDONLY);
    CHECK(fd >= 0);

    char *dst = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(dst != MAP_FAILED);
    dst[0] = 'B';
    int reserve = MAP_PRIVATE | MAP_FIXED_NOREPLACE;
    CHECK(mmap(dst, length, PROT_READ, reserve, fd, page) == MAP_FAILED);
    CHECK(errno == EEXIST && dst[0] == 'B');
    CHECK(mmap(dst, length, PROT_READ, MAP_FIXED | MAP_PRIVATE, fd, page) == dst);
    CHECK(!close(fd));
    unsigned char resident;
    CHECK(!mincore(dst, page, &resident) && !(resident & 1));
    CHECK(dst[0] == 'A' && dst[last] == 'Z');
    for (int i = 56; i < 80; ++i)
        CHECK(dst[i * page] == i);
    CHECK(!mincore(dst, page, &resident) && (resident & 1));
    CHECK(!dst[last + 1] && !dst[length - page - 1] && !dst[length - 1]);
    CHECK(mprotect(dst, page, PROT_READ | PROT_EXEC) < 0);
    CHECK(!mprotect(dst, length, PROT_READ | PROT_WRITE));
    dst[0] = 'C';
    int child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(dst[0] == 'C');
        dst[0] = 'D';
        dst[73 * page] = 'X';
        dst[last] = 'Y';
        dst[length - 1] = 'X';
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && !status);
    CHECK(dst[0] == 'C' && dst[last] == 'Z' && !dst[length - 1]);
    CHECK(dst[73 * page] == 73);
    CHECK(!munmap(dst, length));
    fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    char *tail = mmap(NULL, length, PROT_READ, MAP_PRIVATE, fd, 2 * length);
    CHECK(tail != MAP_FAILED && !tail[0] && !tail[length - 1]);
    CHECK(!munmap(tail, length));
    char byte;
    CHECK(fd >= 0 && pread(fd, &byte, 1, page) == 1 && byte == 'A');
    CHECK(!close(fd));
    CHECK(!unlink(path));
}

/* 同じファイルを 2 箇所で実行し、更新後も旧世代の写像だけを維持する。 */
static void executable_file(void)
{
    const char *path = "/scratch/code";
    unsigned char code[] = {0xb8, 42, 0, 0, 0, 0xc3};
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0700);
    CHECK(fd >= 0 && write(fd, code, sizeof code) == sizeof code);
    CHECK(!close(fd));
    int rx = PROT_READ | PROT_EXEC;
    fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    int (*first)(void) = mmap(NULL, 4096, rx, MAP_PRIVATE, fd, 0);
    int (*second)(void) = mmap(NULL, 4096, rx, MAP_PRIVATE, fd, 0);
    CHECK(!close(fd));
    CHECK(first != MAP_FAILED && second != MAP_FAILED && first != second);
    CHECK(first() == 42 && second() == 42);
    CHECK(mprotect(first, 4096, PROT_READ | PROT_WRITE) < 0);
    CHECK(!mprotect(first, 4096, PROT_READ));
    CHECK(mprotect(first, 4096, PROT_READ | PROT_WRITE) < 0);
    CHECK(!mprotect(first, 4096, rx));
    fd = open(path, O_WRONLY);
    code[1] = 43;
    CHECK(fd >= 0 && write(fd, code, sizeof code) == sizeof code);
    CHECK(!close(fd));
    fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    CHECK(mmap(second, 4096, rx, MAP_PRIVATE | MAP_FIXED, fd, 0) == second);
    CHECK(!close(fd));
    CHECK(first() == 42 && second() == 43);
    /* getpid の syscall 位置は同じ表から 2 つの仮想番地へ展開される。 */
    unsigned char get_pid[] = {0xb8, SYS_getpid, 0, 0, 0, 0x0f, 0x05, 0xc3};
    fd = open(path, O_WRONLY);
    CHECK(fd >= 0 && write(fd, get_pid, sizeof get_pid) == sizeof get_pid);
    CHECK(!close(fd));
    fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    CHECK(mmap(first, 4096, rx, MAP_PRIVATE | MAP_FIXED, fd, 0) == first);
    CHECK(mmap(second, 4096, rx, MAP_PRIVATE | MAP_FIXED, fd, 0) == second);
    CHECK(!close(fd));
    CHECK(first() == getpid() && second() == getpid());
    CHECK(!munmap(first, 4096));
    CHECK(!munmap(second, 4096));
    CHECK(!unlink(path));
}

int main(void)
{
    system_info();
    limits();
    batch();
    files();
    large_writes();
    private_memory();
    private_file();
    executable_file();
    shared_memory();
    child_events();
    timers();
    notifications();
    puts("Linux compatibility operations passed");
    return 0;
}
