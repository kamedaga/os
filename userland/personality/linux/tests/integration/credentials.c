#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/fsuid.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#define CHECK(expr)                                                                            \
    do {                                                                                       \
        if (!(expr)) {                                                                         \
            fprintf(stderr, "credentials failed at %d: %s errno=%d\n", __LINE__, #expr,        \
                    errno);                                                                    \
            _exit(91);                                                                         \
        }                                                                                      \
    } while (0)

enum {
    DAC_OVERRIDE = 1,
    DAC_READ_SEARCH = 2,
    KILL = 5,
    SETGID = 6,
    SETUID = 7,
    MAX_GROUPS = 65536
};
#define BIT(n) (1U << (n))
struct caps {
    unsigned effective;
    unsigned permitted;
    unsigned inheritable;
};

static const char *private_file = "/scratch/credentials-secret";

static long caps(int op, int tid, struct caps sets[2])
{
    unsigned header[] = {0x20080522, tid};

    return syscall(op, header, sets);
}

static long control(int op, int a, int b)
{
    return syscall(SYS_prctl, op, a, b, 0, 0);
}

static void child(void (*test)(void))
{
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        test();
        _exit(0);
    }

    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(!status);
}

static void check_status(const char *path, const char *expected)
{
    char buf[2048];
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    ssize_t n = read(fd, buf, sizeof buf - 1);
    CHECK(n > 0);
    buf[n] = 0;
    CHECK(strstr(buf, expected));
    CHECK(!close(fd));
}

static void expect_comm(const char *expected)
{
    char name[16];
    memset(name, 0xff, sizeof name);
    CHECK(!prctl(PR_GET_NAME, name, 0L, 0L, 0L));
    CHECK(!strcmp(name, expected));
    for (size_t i = strlen(expected); i < sizeof name; ++i) CHECK(!name[i]);
}

static void inherited_comm(void)
{
    expect_comm("worker");
    check_status("/proc/self/comm", "worker\n");
}

static void *rename_worker(void *unused)
{
    (void)unused;
    expect_comm("123456789012345");
    CHECK(!prctl(PR_SET_NAME, "worker", 0L, 0L, 0L));
    check_status("/proc/thread-self/comm", "worker\n");
    check_status("/proc/self/comm", "123456789012345\n");
    child(inherited_comm);
    return NULL;
}

static void thread_names(void)
{
    CHECK(prctl(PR_SET_NAME, 0L, 0L, 0L, 0L) < 0 && errno == EFAULT);
    CHECK(prctl(PR_GET_NAME, 0L, 0L, 0L, 0L) < 0 && errno == EFAULT);
    CHECK(!prctl(PR_SET_NAME, "1234567890123456789", 0L, 0L, 0L));
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, rename_worker, NULL));
    CHECK(!pthread_join(thread, NULL));
    expect_comm("123456789012345");
    CHECK(!prctl(PR_SET_NAME, "", 0L, 0L, 0L));
    expect_comm("");
}

static void groups(void)
{
    gid_t *list = malloc(MAX_GROUPS * sizeof *list);
    CHECK(list);
    for (unsigned i = 0; i < MAX_GROUPS; ++i) {
        list[i] = MAX_GROUPS - i;
    }

    CHECK(!setgroups(MAX_GROUPS, list));
    CHECK(getgroups(0, NULL) == MAX_GROUPS);
    CHECK(getgroups(MAX_GROUPS - 1, list) < 0 && errno == EINVAL);
    CHECK(syscall(SYS_getgroups, MAX_GROUPS, 1) < 0 && errno == EFAULT);
    CHECK(syscall(SYS_setgroups, MAX_GROUPS, 1) < 0 && errno == EFAULT);

    CHECK(getgroups(MAX_GROUPS, list) == MAX_GROUPS);
    for (unsigned i = 0; i < MAX_GROUPS; ++i) {
        CHECK(list[i] == i + 1);
    }

    CHECK(syscall(SYS_setgroups, MAX_GROUPS + 1, list) < 0 && errno == EINVAL);

    list[3] = (gid_t)-1;
    CHECK(setgroups(9, list) < 0 && errno == EINVAL);
    CHECK(getgroups(0, NULL) == MAX_GROUPS);

    /* 失敗前のグループ列の末尾まで VFS に渡ることを、グループにだけ
     * 読み取りを許したファイルで確認する。 */
    const char *path = "/scratch/credentials-group";
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0040);
    CHECK(fd >= 0);
    CHECK(!fchown(fd, 0, MAX_GROUPS));
    CHECK(!close(fd));

    CHECK(!seteuid(1234));
    fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    CHECK(!close(fd));

    CHECK(!seteuid(0));

    CHECK(!setgroups(0, NULL));
    CHECK(!getgroups(0, NULL));

    CHECK(!seteuid(1234));
    CHECK(open(path, O_RDONLY) < 0 && errno == EACCES);

    CHECK(!seteuid(0));
    CHECK(!unlink(path));
    free(list);
}

/* euid が 0 のままでも有効ビットがなければ DAC を越えられない。 */
static void file_capabilities(void)
{
    const char *path = "/scratch/capability";
    const char *name = "security.capability";
    int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0700);
    CHECK(fd >= 0);

    /* VFS_CAP_REVISION_2 と実効化フラグ。 */
    uint32_t value[] = {0x02000001, BIT(KILL), 0, 0, 0};
    uint32_t result[5];
    CHECK(!fsetxattr(fd, name, value, sizeof value, XATTR_CREATE));
    CHECK(getxattr(path, name, result, sizeof result) == sizeof result);
    CHECK(!memcmp(value, result, sizeof result));
    CHECK(!removexattr(path, name));

    struct caps sets[2];
    CHECK(!caps(SYS_capget, 0, sets));
    sets[0].effective &= ~BIT(31);
    CHECK(!caps(SYS_capset, 0, sets));
    CHECK(fsetxattr(fd, name, value, sizeof value, 0) < 0 && errno == EPERM);
    CHECK(!close(fd));
    CHECK(!unlink(path));
}

static void check_root(void)
{
    struct caps c[2];
    CHECK(!caps(SYS_capget, 0, c));
    unsigned initial = c[0].effective;
    CHECK(initial & BIT(SETUID));
    c[0].effective &= ~(BIT(DAC_OVERRIDE) | BIT(DAC_READ_SEARCH) | BIT(SETUID) | BIT(SETGID));
    CHECK(!caps(SYS_capset, 0, c));
    CHECK(geteuid() == 0);
    CHECK(open(private_file, O_RDONLY) < 0 && errno == EACCES);
    CHECK(setuid(222) < 0 && errno == EPERM);
    CHECK(setgroups(0, NULL) < 0 && errno == EPERM);

    c[0].effective = initial;
    CHECK(!caps(SYS_capset, 0, c));
    int fd = open(private_file, O_RDONLY);
    CHECK(fd >= 0);
    CHECK(!close(fd));

    CHECK(setfsuid(1234) == 0);

    CHECK(!caps(SYS_capget, 0, c));
    CHECK(!(c[0].effective & BIT(DAC_OVERRIDE)));
    CHECK((c[0].effective & BIT(SETUID)));

    CHECK(setfsuid(0) == 1234);

    CHECK(!caps(SYS_capget, 0, c));
    CHECK(c[0].effective == initial);

    CHECK(!control(PR_CAPBSET_DROP, KILL, 0));
    CHECK(!control(PR_CAPBSET_READ, KILL, 0));
    c[0].inheritable |= BIT(KILL);
    CHECK(caps(SYS_capset, 0, c) < 0 && errno == EPERM);

    c[0].inheritable = 0;
    c[0].effective &= ~BIT(SETUID);
    c[0].permitted &= ~BIT(SETUID);
    CHECK(!caps(SYS_capset, 0, c));
    c[0].effective |= BIT(SETUID);
    CHECK(caps(SYS_capset, 0, c) < 0 && errno == EPERM);
}

static void ambient_exec(void)
{
    struct caps c[2];
    CHECK(!control(PR_SET_KEEPCAPS, 1, 0));

    CHECK(!setuid(1234));

    CHECK(!caps(SYS_capget, 0, c));
    CHECK(c[0].permitted);
    CHECK(!c[0].effective);
    CHECK(control(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, KILL) < 0 && errno == EPERM);

    c[0].inheritable = BIT(KILL);
    CHECK(!caps(SYS_capset, 0, c));

    CHECK(!control(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, KILL));

    CHECK(!control(PR_SET_NO_NEW_PRIVS, 1, 0));
    CHECK(control(PR_SET_NO_NEW_PRIVS, 0, 0) < 0 && errno == EINVAL);
    CHECK(execl("/missing", "missing", NULL) < 0);
    CHECK(control(PR_GET_KEEPCAPS, 0, 0) == 1);

    execl("/bin/credentials", "credentials", "exec", NULL);
    CHECK(0);
}

static void after_exec(void)
{
    struct caps c[2];
    CHECK(getuid() == 1234);

    CHECK(!caps(SYS_capget, 0, c));
    CHECK(c[0].effective == BIT(KILL));
    CHECK(c[0].permitted == BIT(KILL));
    CHECK(control(PR_GET_NO_NEW_PRIVS, 0, 0) == 1);
    CHECK(!control(PR_GET_KEEPCAPS, 0, 0));
    CHECK(control(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, KILL) == 1);
    CHECK(kill(getppid(), 0) == 0);

    c[0].inheritable = 0;
    CHECK(!caps(SYS_capset, 0, c));
    CHECK(!control(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, KILL));
    check_status("/proc/self/status", "NoNewPrivs:\t1\n");
}

static void locked_bits(void)
{
    CHECK(!control(PR_SET_SECUREBITS, 0x30, 0));
    CHECK(control(PR_GET_SECUREBITS, 0, 0) == 0x30);
    CHECK(control(PR_SET_SECUREBITS, 0, 0) < 0 && errno == EPERM);
    CHECK(control(PR_SET_KEEPCAPS, 0, 0) < 0 && errno == EPERM);
}

static pthread_barrier_t sync_point;
static int worker_tid;

/* リーダーは UID 0 のまま待っている。子には呼出元の降格と
 * no_new_privs の両方が残り、set-ID ELF を通しても復権しない。 */
static void fork_after_drop(void)
{
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(getuid() == 1234);
        CHECK(control(PR_GET_NO_NEW_PRIVS, 0, 0) == 1);
        CHECK(open(private_file, O_RDONLY) < 0 && errno == EACCES);
        execl("/bin/setid", "probe", "dropped-worker", NULL);
        _exit(94);
    }

    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void *worker(void *unused)
{
    (void)unused;
    worker_tid = syscall(SYS_gettid);
    CHECK(!syscall(SYS_setresuid, 1234, 1234, 1234));
    CHECK(getuid() == 1234);

    CHECK(!control(PR_SET_NO_NEW_PRIVS, 1, 0));
    CHECK(umask(0077) == 0022);
    CHECK(open(private_file, O_RDONLY) < 0 && errno == EACCES);
    check_status("/proc/thread-self/status", "CapEff:\t0000000000000000\n");

    fork_after_drop();
    pthread_barrier_wait(&sync_point);

    pthread_barrier_wait(&sync_point);
    CHECK(geteuid() == 1234);
    CHECK(control(PR_GET_NO_NEW_PRIVS, 0, 0) == 1);

    return NULL;
}

static void threads(void)
{
    pthread_t t;
    CHECK(!pthread_barrier_init(&sync_point, NULL, 2));

    CHECK(!pthread_create(&t, NULL, worker, NULL));

    pthread_barrier_wait(&sync_point);
    CHECK(getuid() == 0);
    CHECK(!control(PR_GET_NO_NEW_PRIVS, 0, 0));
    CHECK(umask(0022) == 0077);
    struct caps c[2];
    CHECK(!caps(SYS_capget, worker_tid, c));
    CHECK(!c[0].effective);
    CHECK(caps(SYS_capset, worker_tid, c) < 0 && errno == EPERM);
    int fd = open(private_file, O_RDONLY);
    CHECK(fd >= 0);
    CHECK(!close(fd));

    pthread_barrier_wait(&sync_point);

    CHECK(!pthread_join(t, NULL));
    CHECK(caps(SYS_capget, worker_tid, c) < 0 && errno == ESRCH);
    pthread_barrier_destroy(&sync_point);
}

static void limited_profile(void)
{
    int fd = open("/data", O_RDONLY);
    CHECK(fd >= 0);

    char byte;
    CHECK(read(fd, &byte, 1) == 1);
    CHECK(!close(fd));

    struct caps c[2];
    CHECK(getuid() == 1201);

    CHECK(!caps(SYS_capget, 0, c));
    CHECK(c[0].effective == BIT(SETGID));
    CHECK(c[0].permitted == (BIT(SETGID) | BIT(SETUID)));
    CHECK(!c[1].permitted);
    CHECK(!control(PR_CAPBSET_READ, KILL, 0));

    /* 実効化に必要な CAP_KILL はこのプロファイルの上限にない。
     * exec の拒否後にも元の ID と権限で動作することを確認する。 */
    CHECK(execl("/bin/filecap", "probe", NULL) < 0 && errno == EPERM);
    CHECK(getuid() == 1201);
    CHECK(!caps(SYS_capget, 0, c));
    CHECK(c[0].effective == BIT(SETGID));

    CHECK(setuid(1202) < 0 && errno == EPERM);
    CHECK(!setgid(1202));
    c[0].effective |= BIT(SETUID);
    CHECK(!caps(SYS_capset, 0, c));
    CHECK(!setuid(1202));
    /* 通常の exec で Ambient に載せていない権限は残らない。 */

    execl("/bin/credentials", "credentials", "limited-exec", NULL);
    CHECK(0);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "limited")) {
        limited_profile();
    }

    if (argc == 2 && !strcmp(argv[1], "limited-exec")) {
        struct caps c[2];
        CHECK(getuid() == 1202);
        CHECK(getgid() == 1202);

        CHECK(!caps(SYS_capget, 0, c));
        CHECK(!c[0].permitted);
        CHECK(!c[0].effective);
        CHECK(setuid(1201) < 0 && errno == EPERM);
        puts("Linux limited capability profile passed");

        return 0;
    }

    if (argc == 2 && !strcmp(argv[1], "exec")) {
        after_exec();

        return 0;
    }

    child(thread_names);
    unsigned header[2] = {0};
    CHECK(!syscall(SYS_capget, header, NULL));
    CHECK(header[0] == 0x20080522);
    CHECK(syscall(SYS_capget, header, 1) < 0 && errno == EFAULT);
    CHECK(syscall(SYS_capset, header, 1) < 0 && errno == EFAULT);
    CHECK(control(PR_CAPBSET_READ, 41, 0) < 0 && errno == EINVAL);
    if (getuid()) {
        CHECK(control(PR_CAPBSET_DROP, 0, 0) < 0 && errno == EPERM);
        CHECK(control(PR_SET_SECUREBITS, 1, 0) < 0 && errno == EPERM);
        CHECK(control(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, KILL) < 0 && errno == EPERM);
    } else {
        int fd = open(private_file, O_CREAT | O_TRUNC | O_WRONLY, 0000);
        CHECK(fd >= 0);
        CHECK(!close(fd));

        child(file_capabilities);
        child(check_root);
        child(groups);
        child(locked_bits);
        child(ambient_exec);
        threads();

        CHECK(!unlink(private_file));
    }

    printf("Linux credentials passed uid=%u\n", getuid());

    return 0;
}
