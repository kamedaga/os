#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* North の root シェルで実行する。親の権限を必要とする操作は
 * 子の CapEff が空でなくても失敗しなければならない。 */
static int write_map(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    int n = write(fd, value, strlen(value));
    int error = errno;
    assert(!close(fd));
    errno = error;
    return n;
}

static void check_isolation(const char *path)
{
    assert(!getuid() && !getgid());
    assert(prctl(PR_CAPBSET_READ, 21, 0, 0, 0) == 1);
    assert(sethostname("private-test", 12) < 0 && errno == EPERM);
    assert(setuid(1) < 0 && errno == EPERM);
    assert(setgid(1) < 0 && errno == EPERM);
    assert(setgroups(0, NULL) < 0 && errno == EPERM);
    assert(open(path, O_RDONLY) < 0 && errno == EACCES);
    assert(unshare(CLONE_NEWUSER) < 0 && errno == EPERM);
    assert(write_map("/proc/self/uid_map", "0 0 1") < 0 && errno == EPERM);
}

int main(int argc, char **argv)
{
    if (argc == 2) {
        check_isolation(argv[1]);
        return 0;
    }
    char path[] = "/tmp/private-users-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && !fchmod(fd, 0) && !close(fd));
    fd = open(path, O_RDONLY);
    assert(fd >= 0 && !close(fd));
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(!setgroups(0, NULL));
        assert(!unshare(CLONE_NEWUSER));
        assert(getuid() == 65534 && getgid() == 65534);
        assert(write_map("/proc/self/uid_map", "0 1 1") < 0);
        assert(write_map("/proc/self/uid_map", "0 0 2") < 0);
        assert(write_map("/proc/self/uid_map", "0 0 1\n1 1 1") < 0);
        assert(write_map("/proc/self/uid_map", "0 0 1\n") == 6);
        assert(getuid() == 0 && getgid() == 65534);
        assert(write_map("/proc/self/setgroups", "deny") == 4);
        assert(write_map("/proc/self/gid_map", "0 0 1") == 5);
        check_isolation(path);
        execl(argv[0], argv[0], path, NULL);
        _exit(127);
    }
    int status;
    assert(waitpid(child, &status, 0) == child);
    assert(!unlink(path));
    assert(status == 0);
    puts("PrivateUsers root mapping passed");
}
