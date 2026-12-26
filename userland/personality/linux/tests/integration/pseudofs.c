#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <sys/xattr.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "pseudofs failed at %d errno=%d\n", __LINE__, errno); _exit(91); \
} } while (0)

static char buffer[16384];

static char *contents(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    size_t used = 0;
    for (;;) {
        ssize_t n = read(fd, buffer + used, sizeof buffer - used - 1);
        CHECK(n >= 0);
        if (!n) break;
        used += n;
    }
    CHECK(!close(fd));
    buffer[used] = 0;
    return buffer;
}

static int listed(const char *path, const char *name)
{
    DIR *dir = opendir(path);
    CHECK(dir);
    int found = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)))
        if (!strcmp(entry->d_name, name)) ++found;
    CHECK(!closedir(dir));
    return found == 1;
}

/* Linux x86_64 statx。ゲストの musl には statx の定義がない版もある。 */
static void check_mount(int dir, const char *name, int flags, int root)
{
    unsigned long info[32];
    const unsigned long mount_root = 0x2000;
    CHECK(!syscall(SYS_statx, dir, name, flags, 1, info));
    CHECK(info[7] & mount_root);
    CHECK(!!(info[1] & mount_root) == root);
}

static void mounts(void)
{
    CHECK(syscall(SYS_fsopen, "tmpfs", 1) == -1 && errno == EPERM);
    CHECK(syscall(SYS_fsopen, "tmpfs", 2) == -1 && errno == EINVAL);
    int root = open("/", O_PATH | O_DIRECTORY);
    CHECK(root >= 0);
    const int flags = AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT | 0x4000; /* AT_STATX_DONT_SYNC */
    for (const char **name = (const char *[]){"proc", "dev", "sys", NULL}; *name; ++name) {
        check_mount(root, *name, flags, 1);
        int fd = openat(root, *name, O_PATH | O_DIRECTORY | O_NOFOLLOW);
        CHECK(fd >= 0);
        check_mount(fd, "", AT_EMPTY_PATH, 1);
        check_mount(fd, NULL, AT_EMPTY_PATH, 1);
        if (!strcmp(*name, "dev")) check_mount(fd, "shm", flags, 1);
        CHECK(!close(fd));
    }
    CHECK(!close(root));
    check_mount(AT_FDCWD, "/sys/devices", flags, 0);
    CHECK(!strcmp(contents("/proc/cmdline"), "\n"));
    CHECK(strstr(contents("/proc/self/mountinfo"), " / / rw - "));
    CHECK(strstr(buffer, " / /sys/fs/cgroup rw,nosuid,nodev,noexec - cgroup2 "));
    int info = open("/proc/1/mountinfo", O_RDONLY);
    int poller = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event = {.events = EPOLLPRI};
    CHECK(info >= 0 && poller >= 0 && !epoll_ctl(poller, EPOLL_CTL_ADD, info, &event));
    CHECK(epoll_wait(poller, &event, 1, 0) == 0);
    CHECK(!close(info) && !close(poller));
    CHECK(syscall(SYS_mount, "proc", "/proc", "proc", 0, NULL) == -1 && errno == EPERM);
}

#define CG "/sys/fs/cgroup"

static void cgroups(void)
{
    CHECK(listed("/sys/fs", "cgroup") && listed("/proc/self", "cgroup"));
    CHECK(strstr(contents("/proc/mounts"), "cgroup2 " CG " cgroup2 "));
    CHECK(!strcmp(contents("/proc/self/cgroup"), "0::/\n"));
    CHECK(listed(CG, "cgroup.procs") && !listed(CG, "cgroup.events"));
    CHECK(!*contents(CG "/cgroup.controllers"));
    int root = open(CG, O_PATH | O_DIRECTORY);
    CHECK(root >= 0);
    check_mount(root, "", AT_EMPTY_PATH, 1);
    struct statfs fs;
    CHECK(!fstatfs(root, &fs) && fs.f_type == 0x63677270);
    if (geteuid()) {
        CHECK(mkdirat(root, "test.slice", 0755) == -1 && errno == EACCES);
        CHECK(openat(root, "cgroup.procs", O_WRONLY) == -1 && errno == EACCES);
        CHECK(access(CG, W_OK) == -1 && errno == EACCES);
        CHECK(!close(root));
        return;
    }

    CHECK(!mkdirat(root, "test.slice", 0755));
    CHECK(mkdirat(root, "test.slice", 0755) == -1 && errno == EEXIST);
    CHECK(listed(CG, "test.slice"));
    check_mount(root, "test.slice", 0, 0);
    int dir = openat(root, "test.slice", O_RDONLY | O_DIRECTORY);
    CHECK(dir >= 0 && !mkdirat(dir, "test.scope", 0755));
    int events = openat(dir, "cgroup.events", O_RDONLY);
    CHECK(events >= 0 && read(events, buffer, 11) == 11 && !memcmp(buffer, "populated 0", 11));
    int monitor = inotify_init1(IN_NONBLOCK), epoll = epoll_create1(0);
    CHECK(monitor >= 0 && epoll >= 0);
    CHECK(inotify_add_watch(monitor, CG "/test.slice/memory.events", IN_MODIFY) == -1 &&
          errno == ENOENT);
    int wd = inotify_add_watch(monitor, CG "/test.slice/cgroup.events", IN_MODIFY);
    struct epoll_event watch = {.events = EPOLLIN, .data.fd = monitor};
    CHECK(wd >= 0 && !epoll_ctl(epoll, EPOLL_CTL_ADD, monitor, &watch));
    CHECK(!epoll_wait(epoll, &watch, 1, 0));
    struct inotify_event change;
    int move = openat(dir, "test.scope/cgroup.procs", O_WRONLY);
    CHECK(move >= 0);
    CHECK(write(move, "-1", 2) == -1 && errno == EINVAL);
    CHECK(write(move, "2147483647", 10) == -1 && errno == ESRCH);
    struct iovec parts[] = {{"0", 1}, {"\n", 1}};
    CHECK(writev(move, parts, 2) == 2);
    CHECK(epoll_wait(epoll, &watch, 1, 1000) == 1 && watch.data.fd == monitor);
    CHECK(read(monitor, &change, sizeof change) == sizeof change);
    CHECK(change.wd == wd && change.mask == IN_MODIFY);
    CHECK(!epoll_wait(epoll, &watch, 1, 0));
    CHECK(!strcmp(contents("/proc/self/cgroup"), "0::/test.slice/test.scope\n"));
    char pid[32];
    int n = snprintf(pid, sizeof pid, "%d\n", getpid());
    CHECK(!strcmp(contents(CG "/test.slice/test.scope/cgroup.procs"), pid));
    CHECK(unlinkat(dir, "test.scope", AT_REMOVEDIR) == -1 && errno == EBUSY);
    CHECK(!lseek(events, 0, SEEK_SET));
    CHECK(read(events, buffer, 11) == 11 && !memcmp(buffer, "populated 1", 11));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) _exit(0);
    int back = openat(root, "cgroup.procs", O_WRONLY);
    CHECK(back >= 0 && write(back, pid, n) == n && !close(back));
    siginfo_t info;
    CHECK(!waitid(P_PID, child, &info, WEXITED | WNOWAIT));
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/cgroup", child);
    CHECK(!strcmp(contents(path), "0::/test.slice/test.scope\n"));
    CHECK(!*contents(CG "/test.slice/test.scope/cgroup.procs"));
    CHECK(read(monitor, &change, sizeof change) == sizeof change);
    CHECK(change.wd == wd && change.mask == IN_MODIFY);
    CHECK(!lseek(events, 0, SEEK_SET));
    CHECK(read(events, buffer, 11) == 11 && !memcmp(buffer, "populated 0", 11));
    CHECK(!unlinkat(dir, "test.scope", AT_REMOVEDIR));
    CHECK(!strcmp(contents(path), "0::/test.slice/test.scope (deleted)\n"));
    CHECK(waitpid(child, NULL, 0) == child);
    CHECK(!rmdir(CG "/test.slice") && !mkdirat(root, "test.slice", 0755));
    CHECK(read(monitor, &change, sizeof change) == sizeof change);
    CHECK(change.wd == wd && change.mask == IN_IGNORED);
    CHECK(inotify_rm_watch(monitor, wd) == -1 && errno == EINVAL);
    CHECK(!close(monitor) && !close(epoll));
    CHECK(openat(dir, "cgroup.procs", O_RDONLY) == -1 && errno == ENOENT);
    CHECK(write(move, "0", 1) == -1 && errno == ENODEV);
    struct stat st;
    CHECK(!fstat(dir, &st) && !st.st_nlink);
    CHECK(!rmdir(CG "/test.slice"));
    CHECK(!close(events) && !close(move) && !close(dir) && !close(root));
}

static void system_identity(void)
{
    const char *boot = "/proc/sys/kernel/random/boot_id";
    char id[38];
    CHECK(strlen(contents(boot)) == 37 && buffer[36] == '\n');
    CHECK(buffer[8] == '-' && buffer[13] == '-' && buffer[14] == '4' &&
          buffer[18] == '-' && strchr("89ab", buffer[19]) && buffer[23] == '-');
    memcpy(id, buffer, sizeof id);
    const char *path = "/proc/sys/kernel/hostname";
    struct utsname original, current;
    CHECK(!uname(&original));
    int fd = open(path, O_RDONLY), ep = epoll_create1(0);
    struct epoll_event ev = {.events = EPOLLPRI, .data.fd = fd};
    CHECK(fd >= 0 && ep >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev));
    CHECK(!epoll_wait(ep, &ev, 1, 0));
    if (getuid()) {
        CHECK(sethostname("denied", 6) == -1 && errno == EPERM);
        CHECK(!epoll_wait(ep, &ev, 1, 0));
    } else {
        CHECK(sethostname(original.nodename, 65) == -1 && errno == EINVAL);
        int outer = epoll_create1(EPOLL_CLOEXEC);
        struct epoll_event parent = {.events = EPOLLIN, .data.fd = ep};
        CHECK(outer >= 0 && !epoll_ctl(outer, EPOLL_CTL_ADD, ep, &parent));
        int child = fork();
        CHECK(child >= 0);
        if (!child) {
            CHECK(!strcmp(contents(boot), id));
            CHECK(!sethostname("session-test", 12));
            _exit(0);
        }
        CHECK(epoll_wait(outer, &parent, 1, 2000) == 1 && parent.data.fd == ep);
        CHECK(epoll_wait(ep, &ev, 1, 0) == 1 && (ev.events & EPOLLPRI) && ev.data.fd == fd);
        CHECK(!epoll_wait(outer, &parent, 1, 0));
        CHECK(!close(outer));
        int status;
        CHECK(waitpid(child, &status, 0) == child && !status);
        CHECK(!epoll_wait(ep, &ev, 1, 0));
        CHECK(!uname(&current) && !strcmp(current.nodename, "session-test"));
        CHECK(read(fd, buffer, 32) == 13 && !memcmp(buffer, "session-test\n", 13));
        CHECK(!sethostname(original.nodename, strlen(original.nodename)));
    }
    CHECK(!uname(&current) && !strcmp(original.nodename, current.nodename));
    CHECK(!close(ep) && !close(fd));
}

static void oom_adjustment(void)
{
    const char *name = "/proc/self/oom_score_adj";
    CHECK(listed("/proc/self", "oom_score_adj") && !strcmp(contents(name), "0\n"));
    int fd = open(name, O_RDWR);
    CHECK(fd >= 0);
    CHECK(write(fd, "1001", 4) == -1 && errno == EINVAL);
    CHECK(write(fd, "1x", 2) == -1 && errno == EINVAL);
    if (getuid()) CHECK(write(fd, "-1", 2) == -1 && errno == EACCES);
    else CHECK(write(fd, "-1000", 5) == 5 && !strcmp(contents(name), "-1000\n"));
    struct iovec values[] = {{"1", 1}, {"23\n", 3}};
    CHECK(writev(fd, values, 2) == 4);
    CHECK(!lseek(fd, 0, SEEK_SET) && read(fd, buffer, 4) == 4 && !memcmp(buffer, "123\n", 4));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(!strcmp(contents(name), "123\n"));
        int own = open(name, O_WRONLY);
        CHECK(own >= 0 && write(own, "400", 3) == 3 && !close(own));
        CHECK(!strcmp(contents(name), "400\n"));
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && status == 0);
    CHECK(!strcmp(contents(name), "123\n") && write(fd, "0", 1) == 1);
    CHECK(!close(fd));
}

static void processes(void)
{
    char expected[64];
    snprintf(expected, sizeof expected, "Uid:\t%u\t", getuid());
    CHECK(strstr(contents("/proc/1/status"), expected));
    CHECK(!strcmp(contents("/proc/1/comm"), "sh\n"));
    CHECK(!strcmp(contents("/proc/self/cmdline"), "/bin/pseudofs"));
    CHECK(strstr(contents("/proc/self/maps"), "[stack]"));
    CHECK(strstr(contents("/proc/mounts"), "/sys sysfs"));
    CHECK(listed("/proc", "1") && listed("/proc/self", "fd"));
    int dir = open("/proc/self", O_RDONLY | O_DIRECTORY);
    CHECK(dir >= 0);
    int fd = openat(dir, "comm", O_RDONLY);
    CHECK(fd >= 0 && read(fd, buffer, 3) == 3 && !memcmp(buffer, "pse", 3));
    int other = dup(fd);
    CHECK(other >= 0 && read(other, buffer, 3) == 3 && !memcmp(buffer, "udo", 3));
    CHECK(!close(fd) && !close(other));
    ssize_t n = readlinkat(dir, "exe", buffer, sizeof buffer);
    CHECK(n == 13 && !memcmp(buffer, "/bin/pseudofs", 13));
    CHECK(!close(dir));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) _exit(0);
    siginfo_t info;
    CHECK(!waitid(P_PID, child, &info, WEXITED | WNOWAIT));
    snprintf(expected, sizeof expected, "/proc/%d/status", child);
    CHECK(strstr(contents(expected), "State:\tZ"));
    CHECK(waitpid(child, NULL, 0) == child);
    CHECK(open(expected, O_RDONLY) == -1 && errno == ENOENT);
}

static void credential_acl(void)
{
    if (getuid()) return;
    int fd = open("/run/acl-test", O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0);
    const char *name = "system.posix_acl_access";
    /* Linux POSIX ACL xattr: version, then (tag, permissions, ID). */
    struct entry { unsigned short tag, permissions; unsigned id; };
    struct { unsigned version; struct entry entries[5]; } acl = {
        2, {{1, 6, -1}, {2, 4, 1000}, {4, 0, -1}, {16, 4, -1}, {32, 0, -1}}
    };
    CHECK(!fsetxattr(fd, name, &acl, sizeof acl, 0));
    CHECK(fgetxattr(fd, name, buffer, sizeof buffer) == sizeof acl);
    CHECK(!memcmp(&acl, buffer, sizeof acl));
    CHECK(!fremovexattr(fd, name));
    CHECK(fgetxattr(fd, name, buffer, sizeof buffer) == -1 && errno == ENODATA);
    CHECK(!close(fd) && !unlink("/run/acl-test"));
}

static void ofd_locks(void)
{
    char path[80];
    snprintf(path, sizeof path, "/scratch/ofd-%u", getuid());
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    int copy = dup(fd), other = open(path, O_RDWR);
    CHECK(fd >= 0 && copy >= 0 && other >= 0);
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_pid = 1};
    CHECK(fcntl(fd, F_OFD_SETLK, &lock) == -1 && errno == EINVAL);
    lock.l_pid = 0;
    CHECK(!fcntl(fd, F_OFD_SETLKW, &lock));
    CHECK(!close(fd));
    struct flock query = lock;
    CHECK(!fcntl(copy, F_OFD_GETLK, &query) && query.l_type == F_UNLCK);
    query = lock;
    CHECK(!fcntl(other, F_OFD_GETLK, &query) && query.l_type == F_WRLCK && query.l_pid == -1);
    CHECK(fcntl(other, F_OFD_SETLK, &lock) == -1 && errno == EAGAIN);
    CHECK(fcntl(other, F_SETLK, &lock) == -1 && errno == EAGAIN);
    CHECK(!close(copy));
    CHECK(!fcntl(other, F_OFD_SETLKW, &lock));
    CHECK(!close(other) && !unlink(path));
}

/* libICE uses the x86-64 creat syscall before linking its lock file. */
static void create_lock(void)
{
    char path[64], lock[64];
    snprintf(path, sizeof path, "/scratch/auth-%u-c", getuid());
    snprintf(lock, sizeof lock, "/scratch/auth-%u-l", getuid());
    int fd = syscall(SYS_creat, path, 0600);
    CHECK(fd >= 0 && (fcntl(fd, F_GETFL) & O_ACCMODE) == O_WRONLY);
    CHECK(write(fd, "x", 1) == 1 && !close(fd));
    CHECK(!link(path, lock));
    fd = syscall(SYS_creat, path, 0600);
    CHECK(fd >= 0 && !close(fd));
    struct stat st;
    CHECK(!stat(lock, &st) && !st.st_size && st.st_nlink == 2);
    CHECK(!unlink(path) && !unlink(lock));
}

/* systemd publishes seat state with an unnamed file and linkat. */
static void publish_tmpfile(void)
{
    char path[64];
    snprintf(path, sizeof path, "/scratch/publish-%u", getuid());
    int fd = open("/scratch", O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
    CHECK(fd >= 0);
    CHECK(write(fd, "seat", 4) == 4);
    CHECK(linkat(fd, "", AT_FDCWD, path, 0) == -1 && errno == ENOENT);
    CHECK(!linkat(fd, "", AT_FDCWD, path, AT_EMPTY_PATH));
    struct stat file, named;
    CHECK(!fstat(fd, &file) && !stat(path, &named));
    CHECK(file.st_ino == named.st_ino && named.st_nlink == 1);
    CHECK((named.st_mode & 0777) == 0600 && named.st_uid == geteuid());
    CHECK(linkat(fd, "", AT_FDCWD, path, AT_EMPTY_PATH) == -1 && errno == EEXIST);
    CHECK(!close(fd));
    CHECK(!strcmp(contents(path), "seat"));
    CHECK(!unlink(path));
}

static void reopen_file(void)
{
    char path[80], renamed[80], link[64];
    snprintf(path, sizeof path, "/scratch/reopen-%u", getuid());
    snprintf(renamed, sizeof renamed, "/scratch/renamed-%u", getuid());
    int file = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(file >= 0 && write(file, "abc", 3) == 3);
    int handle = open(path, O_PATH | O_NOFOLLOW);
    CHECK(handle >= 0);
    snprintf(link, sizeof link, "/proc/self/fd/%d", handle);
    int copy = open(link, O_RDWR | O_CLOEXEC);
    CHECK(copy >= 0 && fcntl(copy, F_GETFD) == FD_CLOEXEC);
    CHECK(read(copy, buffer, 3) == 3 && !memcmp(buffer, "abc", 3));
    CHECK(!lseek(copy, 0, SEEK_SET) && write(copy, "d", 1) == 1);
    CHECK(read(handle, buffer, 1) == -1 && errno == EBADF);
    CHECK(!close(copy));
    snprintf(link, sizeof link, "/proc/self/fd/%d", file);
    CHECK(!strcmp(contents(link), "dbc"));
    CHECK(lseek(file, 0, SEEK_CUR) == 3);
    CHECK(!rename(path, renamed));
    int other = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(other >= 0 && write(other, "x", 1) == 1);
    CHECK(open(link, O_RDWR) == -1 && errno == ESTALE);
    struct stat st;
    CHECK(!chmod(link, 0640) && !fstat(file, &st) && (st.st_mode & 0777) == 0640);
    CHECK(!fstat(other, &st) && (st.st_mode & 0777) == 0600);
    CHECK(!syscall(452 /* fchmodat2 */, handle, "", 0600, AT_EMPTY_PATH));
    CHECK(!fstat(file, &st) && (st.st_mode & 0777) == 0600);
    CHECK(!strcmp(contents(path), "x"));
    CHECK(!close(handle) && !close(file) && !close(other));
    CHECK(!unlink(path) && !unlink(renamed));
}

static void devices(void)
{
    CHECK(open("/dev/dri/card0", O_RDWR) == -1 && errno == ENOENT);
    CHECK(open("/dev/dri/renderD128", O_RDWR) == -1 && errno == ENOENT);
    CHECK(open("/sys/dev/char/226:0/device/drm", O_RDONLY) == -1 && errno == ENOENT);
    CHECK(access("/sys/class/drm/card0/uevent", F_OK) == -1 && errno == ENOENT);
    CHECK(access("/run/udev/data/c226:0", F_OK) == -1 && errno == ENOENT);
    CHECK(access("/run/udev/tags/master-of-seat/c226:0", F_OK) == -1 && errno == ENOENT);
    int fd = open("/dev/null", O_RDWR);
    CHECK(fd >= 0 && write(fd, "x", 1) == 1 && !read(fd, buffer, 1));
    char name[64];
    snprintf(name, sizeof name, "/proc/self/fd/%d", fd);
    CHECK(readlink(name, buffer, sizeof buffer) == 9 && !memcmp(buffer, "/dev/null", 9));
    int alias = open(name, O_RDWR);
    CHECK(alias >= 0 && !close(fd) && !read(alias, buffer, 1) && !close(alias));
    CHECK(readlink(name, buffer, sizeof buffer) == -1 && errno == ENOENT);
    fd = open("/dev/zero", O_RDONLY);
    CHECK(fd >= 0 && read(fd, buffer, 32) == 32);
    for (int i = 0; i < 32; ++i) CHECK(!buffer[i]);
    char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    CHECK(p != MAP_FAILED && !p[0] && !munmap(p, 4096) && !close(fd));
    fd = open("/dev/full", O_WRONLY);
    CHECK(fd >= 0 && write(fd, "x", 1) == -1 && errno == ENOSPC && !close(fd));
    fd = open("/dev/urandom", O_RDONLY);
    CHECK(fd >= 0 && read(fd, buffer, 32) == 32 && !close(fd));
    CHECK(listed("/dev", "tty"));
}

static void published(void)
{
    CHECK(listed("/dev", "provider"));
    CHECK(!strcmp(contents("/dev/provider"), "published"));
    CHECK(listed("/sys", "bus"));
    CHECK(listed("/sys/devices", "system"));

    DIR *dir = opendir("/sys/bus/pci/devices");
    CHECK(dir);
    struct dirent *entry;
    do {
        entry = readdir(dir);
        CHECK(entry);
    } while (entry->d_name[0] == '.');
    ssize_t n = readlinkat(dirfd(dir), entry->d_name, buffer, sizeof buffer - 1);
    CHECK(n > 0);
    buffer[n] = 0;
    CHECK(strstr(buffer, entry->d_name));
    const char *prefix = "../../../devices/";
    CHECK(strstr(buffer, prefix) == buffer);
    char parent[32];
    snprintf(parent, sizeof parent, "pci%.7s", entry->d_name);
    CHECK(listed("/sys/devices", parent));
    char path[320];
    snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/class", entry->d_name);
    CHECK(!strcmp(contents(path), "0x010802\n"));
    CHECK(open(path, O_WRONLY) < 0 && errno == EROFS);
    snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/uevent", entry->d_name);
    CHECK(strstr(contents(path), entry->d_name));
    CHECK(!closedir(dir));
}

static void statistics(void)
{
    unsigned long total, free_kb, available;
    CHECK(sscanf(contents("/proc/meminfo"), "MemTotal: %lu kB MemFree: %lu kB MemAvailable: %lu",
                 &total, &free_kb, &available) == 3);
    CHECK(free_kb && free_kb <= total && available == free_kb);
    CHECK(strstr(contents("/proc/cpuinfo"), "model name"));
    unsigned long user, kernel, idle, irq;
    CHECK(sscanf(contents("/proc/stat"), "cpu %lu 0 %lu %lu 0 %lu", &user, &kernel, &idle, &irq) == 4);
    CHECK(user + kernel > 0 && strstr(buffer, "\ncpu0 "));
    unsigned long seconds, fraction, idle_sec, idle_frac;
    CHECK(sscanf(contents("/proc/uptime"), "%lu.%lu %lu.%lu",
                 &seconds, &fraction, &idle_sec, &idle_frac) == 4);
    CHECK(seconds && idle_sec * 100 + idle_frac >= idle);
}

int main(int argc, char **argv)
{
    if (argc == 1) {
        execl("/proc/self/exe", "/bin/pseudofs", "again", NULL);
        CHECK(0);
    }
    CHECK(argc == 2 && !strcmp(argv[1], "again"));
    mounts();
    cgroups();
    system_identity();
    oom_adjustment();
    processes();
    credential_acl();
    ofd_locks();
    create_lock();
    publish_tmpfile();
    reopen_file();
    devices();
    statistics();
    published();
    struct statfs fs;
    CHECK(!statfs("/proc", &fs) && fs.f_type == 0x9fa0);
    CHECK(!chdir("/sys/devices/system/cpu"));
    CHECK(!strcmp(contents("cpu0/online"), "1\n"));
    CHECK(!chdir("/"));
    CHECK(listed("/sys/devices/system/cpu", "cpu0"));
    CHECK(!strcmp(contents("/sys/devices/system/cpu/cpu0/online"), "1\n"));
    CHECK(open("/sys/devices/system/cpu/online", O_WRONLY) == -1 && errno == EROFS);
    CHECK(open("/sys/devices/unknown", O_RDONLY) == -1 && errno == ENOENT);
    printf("Linux virtual files passed uid=%u online=%s", getuid(),
           contents("/sys/devices/system/cpu/online"));
    return 0;
}
