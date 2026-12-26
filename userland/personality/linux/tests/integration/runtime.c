#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sched.h>
#include <grp.h>
#include <sys/stat.h>
#include <sys/fsuid.h>
#include <signal.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <pthread.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "runtime failed at %d errno=%d\n", __LINE__, errno); _exit(90); \
} } while (0)

static _Thread_local int local = 17;
static int channel[2];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static int ready;

static void *watch_socket(void *arg)
{
    struct pollfd p = {.fd = *(int *)arg, .events = POLLIN};
    CHECK(poll(&p, 1, 3000) == 1 && (p.revents & POLLIN));
    return NULL;
}

static void concurrent_poll(void)
{
    int pair[2];
    pthread_t workers[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    for (int i = 0; i < 2; i++) CHECK(!pthread_create(&workers[i], NULL, watch_socket, pair));
    usleep(20000);
    CHECK(write(pair[1], "x", 1) == 1);
    /* どちらの poll も同じ未読データを観測できる。 */
    for (int i = 0; i < 2; i++) CHECK(!pthread_join(workers[i], NULL));
    CHECK(!close(pair[0]) && !close(pair[1]));
}

static void *wait_socket(void *arg)
{
    int queue = *(int *)arg;
    struct epoll_event event;
    CHECK(epoll_wait(queue, &event, 1, 3000) == 1);
    CHECK(event.data.u64 == 42 && (event.events & EPOLLIN));
    return NULL;
}

static void epoll_and_waitpid(void)
{
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    int queue = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event = {.events = EPOLLIN, .data.u64 = 42};
    CHECK(queue >= 0 && !epoll_ctl(queue, EPOLL_CTL_ADD, pair[0], &event));
    /* 同じ epoll FD を待つスレッドが、親の waitpid の通知を消費してはならない。
     * データを読み出すまで、どちらもレベル通知を受け取れる。 */
    for (int i = 0; i < 3; ++i) {
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            usleep(30000);
            _exit(17);
        }
        pthread_t waiters[2];
        for (int j = 0; j < 2; ++j)
            CHECK(!pthread_create(&waiters[j], NULL, wait_socket, &queue));
        int status;
        CHECK(waitpid(child, &status, 0) == child);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 17);
        CHECK(write(pair[1], "x", 1) == 1);
        for (int j = 0; j < 2; ++j) CHECK(!pthread_join(waiters[j], NULL));
        char byte;
        CHECK(read(pair[0], &byte, 1) == 1 && byte == 'x');
        CHECK(!epoll_wait(queue, &event, 1, 0));
    }
    CHECK(!close(queue) && !close(pair[0]) && !close(pair[1]));
}

static void *worker(void *arg)
{
    (void)arg;
    CHECK(local == 17);
    local = syscall(SYS_gettid);
    char path[64], expected[64];
    int size = snprintf(expected, sizeof expected, "%d/task/%d", getpid(), local);
    CHECK(readlink("/proc/thread-self", path, sizeof path) == size);
    CHECK(!memcmp(path, expected, size));
    snprintf(path, sizeof path, "/proc/self/task/%d/status", local);
    CHECK(!access(path, R_OK));
    pthread_mutex_lock(&lock);
    ++ready;
    pthread_cond_broadcast(&changed);
    while (ready < 2) pthread_cond_wait(&changed, &lock);
    pthread_mutex_unlock(&lock);
    CHECK(write(channel[1], &local, sizeof local) == sizeof local);
    return (void *)(long)local;
}

static void threads(void)
{
    pthread_t workers[2];
    CHECK(!pipe(channel));
    for (int i = 0; i < 2; ++i)
        CHECK(!pthread_create(&workers[i], NULL, worker, NULL));
    int ids[2];
    for (int i = 0; i < 2; ++i)
        CHECK(read(channel[0], &ids[i], sizeof(int)) == sizeof(int));
    CHECK(ids[0] != ids[1] && local == 17);
    for (int i = 0; i < 2; ++i) {
        void *result;
        CHECK(!pthread_join(workers[i], &result));
        CHECK((long)result == ids[0] || (long)result == ids[1]);
    }
    for (int i = 0; i < 2; ++i) {
        char path[64];
        snprintf(path, sizeof path, "/proc/self/task/%d", ids[i]);
        CHECK(access(path, F_OK) == -1 && errno == ENOENT);
    }
    close(channel[0]);
    close(channel[1]);
}

static void *abandon(void *arg)
{
    CHECK(!pthread_mutex_lock(arg));
    return NULL;
}

static void futexes(void)
{
    pthread_mutexattr_t attr;
    pthread_mutex_t mutex;
    pthread_t owner;
    CHECK(!pthread_mutexattr_init(&attr));
    CHECK(!pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST));
    CHECK(!pthread_mutex_init(&mutex, &attr));
    CHECK(!pthread_mutexattr_destroy(&attr));
    CHECK(!pthread_create(&owner, NULL, abandon, &mutex));
    CHECK(!pthread_join(owner, NULL));
    CHECK(pthread_mutex_lock(&mutex) == EOWNERDEAD);
    CHECK(!pthread_mutex_consistent(&mutex));
    CHECK(!pthread_mutex_unlock(&mutex));
    CHECK(!pthread_mutex_destroy(&mutex));

    int from = 7, to = 0;
    struct timespec past = {0};
    CHECK(syscall(SYS_futex, &from, 9, 7, &past, NULL, ~0u) == -1 && errno == ETIMEDOUT);
    CHECK(syscall(SYS_futex, &from, 4, 1, 1, &to, 6) == -1 && errno == EAGAIN);
    CHECK(syscall(SYS_futex, &from, 3, 1, 1, &to, 0) == 0);
}

static void clone3_thread(void)
{
    /* 子は親と異なるスタックを持つ。libc の syscall ラッパーから
     * return すると戻り番地がないので、子だけ直接 exit する。 */
    int tid = -1;
    void *stack = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(stack != MAP_FAILED);
    struct {
        unsigned long flags, pidfd, child_tid, parent_tid, signal, stack, size, tls;
    } args = {
        .flags = CLONE_VM | CLONE_THREAD | CLONE_FILES | CLONE_FS | CLONE_SIGHAND |
                 CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID,
        .parent_tid = (uintptr_t)&tid, .child_tid = (uintptr_t)&tid,
        .stack = (uintptr_t)stack, .size = 65536,
    };
    long result;
    __asm__ volatile("syscall\n"
                     "test %%rax, %%rax\n"
                     "jnz 1f\n"
                     "xor %%edi, %%edi\n"
                     "mov %3, %%eax\n"
                     "syscall\n"
                     "ud2\n"
                     "1:"
                     : "=a"(result)
                     : "D"(&args), "S"(sizeof args), "i"(SYS_exit), "0"(SYS_clone3)
                     : "memory", "cc", "rcx", "r11");
    CHECK(result > 0);
    while (__atomic_load_n(&tid, __ATOMIC_ACQUIRE))
        CHECK(syscall(SYS_futex, &tid, 0, result, NULL) == 0 || errno == EAGAIN);
    CHECK(!munmap(stack, 65536));
}

static void seal_after_unmap(void)
{
    int fd = memfd_create("seal-after-unmap", MFD_ALLOW_SEALING);
    CHECK(fd >= 0 && !ftruncate(fd, 8192));
    int alias = dup(fd);
    CHECK(alias >= 0);
    int rw = PROT_READ | PROT_WRITE;
    char *shared = mmap(NULL, 8192, rw, MAP_SHARED, fd, 0);
    char *copy = mmap(NULL, 4096, rw, MAP_PRIVATE, fd, 0);
    CHECK(shared != MAP_FAILED && copy != MAP_FAILED);
    shared[0] = 'a';
    CHECK(!mprotect(shared + 4096, 4096, PROT_READ));
    CHECK(!munmap(shared, 4096));
    int seals = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
    CHECK(fcntl(alias, F_ADD_SEALS, seals) == -1 && errno == EBUSY);
    CHECK(fcntl(fd, F_GET_SEALS) == 0);
    CHECK(!munmap(shared + 4096, 4096));
    CHECK(!fcntl(alias, F_ADD_SEALS, seals) && fcntl(fd, F_GET_SEALS) == seals);
    CHECK(pwrite(fd, "b", 1, 0) == -1 && errno == EPERM);
    CHECK(mmap(NULL, 4096, rw, MAP_SHARED, alias, 0) == MAP_FAILED && errno == EPERM);
    copy[0] = 'c';
    char c;
    CHECK(pread(fd, &c, 1, 0) == 1 && c == 'a');
    CHECK(!munmap(copy, 4096) && !close(alias) && !close(fd));
}

static void private_memfd_code(void)
{
    int fd = memfd_create("private-code", MFD_CLOEXEC);
    unsigned char code[] = {0xb8, SYS_getpid, 0, 0, 0, 0x0f, 0x05, 0xc3};
    CHECK(fd >= 0 && pwrite(fd, code, sizeof code, 4096) == sizeof code);
    int rx = PROT_READ | PROT_EXEC;
    CHECK(mmap(NULL, 4096, rx, MAP_SHARED, fd, 4096) == MAP_FAILED && errno == EACCES);
    CHECK(mmap(NULL, 4096, rx | PROT_WRITE, MAP_PRIVATE, fd, 4096) == MAP_FAILED && errno == EACCES);
    void *page = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(page != MAP_FAILED);
    CHECK(mmap(page, 4096, rx, MAP_FIXED | MAP_PRIVATE, fd, 4096) == page);
    CHECK(pwrite(fd, "x", 1, 4096) == 1 && !close(fd));
    CHECK(!((unsigned char *)page)[sizeof code]);
    CHECK(((int (*)(void))page)() == getpid());
    CHECK(mprotect(page, 4096, PROT_READ | PROT_WRITE) < 0);
    CHECK(!munmap(page, 4096));
}

static void memory(void)
{
    int fd = memfd_create("runtime", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    CHECK(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    CHECK(write(fd, "abc", 3) == 3 && !ftruncate(fd, 8192));
    int alias = dup(fd);
    CHECK(alias >= 0 && lseek(alias, 0, SEEK_CUR) == 3);
    int rw = PROT_READ | PROT_WRITE;
    char *shared = mmap(NULL, 8192, rw, MAP_SHARED, fd, 0);
    char *copy = mmap(NULL, 4096, rw, MAP_PRIVATE, alias, 0);
    int *anon = mmap(NULL, 4096, rw, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(shared != MAP_FAILED && copy != MAP_FAILED && anon != MAP_FAILED);
    CHECK(shared[1] == 'b' && copy[2] == 'c' && !shared[4096]);
    copy[0] = 'x';
    CHECK(shared[0] == 'a');
    CHECK(fcntl(alias, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_SEAL) < 0 && errno == EBUSY);
    CHECK(!fcntl(alias, F_ADD_SEALS, F_SEAL_SHRINK));
    CHECK(fcntl(fd, F_GET_SEALS) == F_SEAL_SHRINK);
    CHECK(ftruncate(fd, 0) == -1 && errno == EPERM);
    CHECK(!close(alias));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(copy[0] == 'x');
        copy[0] = 'y';
        shared[0] = 'z';
        *anon = 42;
        CHECK(write(fd, "!", 1) == 1);
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && status == 0);
    CHECK(*anon == 42 && copy[0] == 'x' && shared[0] == 'z' && shared[3] == '!');
    char c;
    CHECK(pread(fd, &c, 1, 0) == 1 && c == 'z');
    CHECK(lseek(fd, 0, SEEK_CUR) == 4);
    CHECK(!fcntl(fd, F_ADD_SEALS, F_SEAL_FUTURE_WRITE | F_SEAL_SEAL));
    CHECK(pwrite(fd, "?", 1, 0) == -1 && errno == EPERM);
    CHECK(mmap(NULL, 4096, rw, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EPERM);
    shared[0] = 7;
    CHECK(pread(fd, &c, 1, 0) == 1 && c == 7);
    CHECK(!close(fd));
    CHECK(!mprotect(shared + 4096, 4096, PROT_READ));
    CHECK(!munmap(shared, 4096) && !shared[4096]);
    CHECK(!munmap(shared + 4096, 4096));
    CHECK(!munmap(copy, 4096) && !munmap(anon, 4096));

    fd = memfd_create("sealed", MFD_ALLOW_SEALING);
    CHECK(fd >= 0 && !ftruncate(fd, 4096) && write(fd, "s", 1) == 1);
    int seals = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
    CHECK(!fcntl(fd, F_ADD_SEALS, seals) && fcntl(fd, F_GET_SEALS) == seals);
    CHECK(write(fd, "x", 1) == -1 && errno == EPERM);
    CHECK(mmap(NULL, 4096, rw, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EPERM);
    shared = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(shared != MAP_FAILED && *shared == 's');
    CHECK(mprotect(shared, 4096, rw) == -1);
    copy = mmap(NULL, 4096, rw, MAP_PRIVATE, fd, 0);
    CHECK(copy != MAP_FAILED);
    *copy = 'x';
    CHECK(*shared == 's' && !munmap(copy, 4096) && !munmap(shared, 4096));
    CHECK(!close(fd));
}

static void credentials(void)
{
    uid_t real, effective, saved;
    gid_t group, egid, sgid;
    CHECK(!getresuid(&real, &effective, &saved));
    CHECK(real == getuid() && effective == geteuid() && saved == real);
    CHECK(!getresgid(&group, &egid, &sgid));
    CHECK(group == getgid() && egid == getegid() && sgid == group);
    CHECK(!getgroups(0, NULL));
    CHECK(!access("/data", R_OK));
    CHECK(umask(0077) == 0022);
    const char *path = real ? "/scratch/user" : "/scratch/admin";
    int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0666);
    CHECK(fd >= 0);
    struct stat st;
    CHECK(!fstat(fd, &st));
    CHECK(st.st_uid == real && st.st_gid == group && (st.st_mode & 0777) == 0600);
    CHECK(write(fd, "a", 1) == 1);
    CHECK(!ftruncate(fd, 4096));
    char *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(page != MAP_FAILED && page[0] == 'a');
    CHECK(umask(0022) == 0077);
    char byte;
    CHECK(pread(fd, &byte, 1, 0) == 1 && byte == 'a');
    if (!real) {
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            gid_t groups[] = {101, 102}, copy[2];
            CHECK(!setgroups(2, groups));
            CHECK(getgroups(2, copy) == 2 && copy[0] == 101 && copy[1] == 102);
            CHECK(!setresgid(1234, 1235, 1236));
            CHECK(!setresuid(1234, 1235, 1236));
            CHECK(!getresuid(&real, &effective, &saved));
            CHECK(real == 1234 && effective == 1235 && saved == 1236);
            CHECK(setuid(0) == -1 && errno == EPERM);
            CHECK(kill(getppid(), 0) == -1 && errno == EPERM);
            CHECK(open(path, O_RDONLY) == -1 && errno == EACCES);
            CHECK(pread(fd, &byte, 1, 0) == 1 && byte == 'a');
            page[1] = 'b';
            CHECK(!msync(page, 4096, MS_SYNC));
            CHECK(!munmap(page, 4096));
            _exit(0);
        }
        int status;
        CHECK(waitpid(pid, &status, 0) == pid && status == 0 && getuid() == 0);
        CHECK(page[1] == 'b');
        puts("Linux privilege drop passed");
    } else {
        CHECK(real == 1000 && group == 1000);
        CHECK(setuid(0) == -1 && errno == EPERM);
        CHECK(setresgid(-1, 0, -1) == -1 && errno == EPERM);
        CHECK(setgroups(0, NULL) == -1 && errno == EPERM);
        CHECK(setfsuid(0) == (int)real && setfsuid(-1) == (int)real);
        CHECK(!setreuid(-1, real) && !setregid(group, -1));
    }
    CHECK(!close(fd));
    page[2] = 'c';
    CHECK(!msync(page, 4096, MS_SYNC));
    CHECK(!munmap(page, 4096));
    CHECK(!unlink(path));
}

static void pipe_flags(void)
{
    int ends[2];
    CHECK(pipe(ends) == 0);
    int alias = dup(ends[0]);
    CHECK(alias >= 0);
    CHECK(ioctl(alias, FIOCLEX) == 0);
    CHECK(fcntl(alias, F_GETFD) == FD_CLOEXEC && fcntl(ends[0], F_GETFD) == 0);
    CHECK(ioctl(alias, FIONCLEX) == 0 && fcntl(alias, F_GETFD) == 0);
    int enabled = 1;
    CHECK(ioctl(alias, FIONBIO, &enabled) == 0);
    CHECK(fcntl(ends[0], F_GETFL) & O_NONBLOCK);
    char c;
    CHECK(read(ends[0], &c, 1) == -1 && errno == EAGAIN);
    CHECK(ioctl(alias, FIONBIO, NULL) == -1 && errno == EFAULT);
    enabled = 0;
    CHECK(ioctl(ends[0], FIONBIO, &enabled) == 0 && !(fcntl(alias, F_GETFL) & O_NONBLOCK));
    CHECK(!close(alias) && !close(ends[0]) && !close(ends[1]));
}

static void stack_mapping(void)
{
    FILE *maps = fopen("/proc/self/maps", "r");
    CHECK(maps);
    char line[4096];
    unsigned long previous = 0;
    unsigned stacks = 0;
    while (fgets(line, sizeof line, maps)) {
        unsigned long start, end;
        CHECK(sscanf(line, "%lx-%lx", &start, &end) == 2);
        CHECK(previous <= start && start < end);
        previous = end;
        if (strstr(line, "[stack]")) {
            CHECK(start <= (uintptr_t)line && (uintptr_t)line < end);
            CHECK(end - start >= 1024 * 1024);
            ++stacks;
        }
    }
    CHECK(stacks == 1 && !ferror(maps));
    CHECK(!fclose(maps));
}

int main(void)
{
    stack_mapping();
    pipe_flags();
    threads();
    concurrent_poll();
    epoll_and_waitpid();
    futexes();
    clone3_thread();
    memory();
    private_memfd_code();
    seal_after_unmap();
    credentials();
    puts("Linux threads memory credentials passed");
    return 0;
}
