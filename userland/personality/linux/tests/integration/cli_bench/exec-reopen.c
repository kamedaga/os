// SPDX-License-Identifier: MIT
/* A shared exec reader must still resolve the path and check permissions on every exec. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static void exercise(int dir, const char *path, int expected)
{
    int pid = fork();
    assert(pid >= 0);
    if (!pid) {
        char *args[] = {"true", NULL};
        if (dir == AT_FDCWD)
            execv(path, args);
        else
            syscall(SYS_execveat, dir, path, args, environ, 0);
        _exit(expected && errno == expected ? 42 : 1);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status));
    assert(WEXITSTATUS(status) == (expected ? 42 : 0));
}

int main(void)
{
    int bin = open("/bin", O_RDONLY | O_DIRECTORY);
    assert(bin >= 0);
    exercise(AT_FDCWD, "/bin/true", 0);
    exercise(bin, "true", 0);
    assert(!close(bin));

    char path[PATH_MAX];
    assert(getcwd(path, sizeof path));
    size_t end = strlen(path);
    assert(end + sizeof "/exec-link" <= sizeof path);
    strcpy(path + end, "/exec-link");
    assert(!symlink("/bin/true", path));
    exercise(AT_FDCWD, path, 0);
    assert(!unlink(path));
    exercise(AT_FDCWD, path, ENOENT);
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(fd >= 0 && write(fd, "xx", 2) == 2 && !close(fd));
    exercise(AT_FDCWD, path, EACCES);
    assert(!unlink(path));
    exercise(AT_FDCWD, "/bin/true", 0);
    /* The short absolute interpreter must continue the pending script plan. */
    static const char script[] = "#!/bin/sh\nexit 0\n";
    fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0700);
    assert(fd >= 0 && write(fd, script, sizeof script - 1) == sizeof script - 1);
    assert(!close(fd));
    exercise(AT_FDCWD, path, 0);
    assert(!unlink(path));
    puts("exec reopen passed");
}
