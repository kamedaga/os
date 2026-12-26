/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
    int fd = open("range", O_CREAT | O_RDWR | O_TRUNC, 0600);
    assert(fd >= 0 && write(fd, "abcdef", 6) == 6);
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_END, .l_start = -3, .l_len = 2};
    assert(!fcntl(fd, F_SETLK, &lock));

    /* 子の close で親のロックが外れないことも、二度目の fork で確かめる。 */
    for (int i = 0; i < 2; ++i) {
        pid_t pid = fork();
        assert(pid >= 0);
        if (!pid) {
            struct flock query = lock;
            assert(!fcntl(fd, F_GETLK, &query));
            assert(query.l_type == F_WRLCK && query.l_whence == SEEK_SET);
            assert(query.l_start == 3 && query.l_len == 2);
            assert(fcntl(fd, F_SETLK, &lock) < 0 && errno == EAGAIN);
            assert(lseek(fd, i, SEEK_SET) == i);
            assert(!close(fd));
            _exit(0);
        }
        int status;
        assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
        assert(lseek(fd, 0, SEEK_CUR) == i);
    }
    lock.l_type = F_UNLCK;
    assert(!fcntl(fd, F_SETLK, &lock));
    lock.l_type = F_WRLCK;
    assert(!fcntl(fd, F_GETLK, &lock) && lock.l_type == F_UNLCK);
    assert(!close(fd));
    puts("record locks passed");
}
