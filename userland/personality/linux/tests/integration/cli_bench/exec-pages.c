/* Build as a static ET_EXEC and install at /exec-pages. Run from a
 * writable directory on the guest filesystem. */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

enum { MIB = 1 << 20, MARK = 4 * MIB };
static const unsigned char image[8 * MIB] __attribute__((aligned(4096))) = {
    [MIB] = 11, [MARK] = 'A', [MARK + 1] = 97, [MARK + 2] = 73, [MARK + 3] = 29,
    [6 * MIB] = 57, [sizeof image - 1] = 93
};

static off_t copy_image(const char *path)
{
    int src = open(path, O_RDONLY);
    int dst = open("page-copy", O_CREAT | O_EXCL | O_WRONLY, 0700);
    assert(src >= 0 && dst >= 0);
    unsigned char buf[65536];
    off_t offset = 0, marker = -1;
    for (;;) {
        ssize_t n = read(src, buf, sizeof buf);
        assert(n >= 0);
        if (!n)
            break;
        for (ssize_t i = 0; i + 4 <= n; i += 4096) {
            if (!memcmp(buf + i, image + MARK, 4)) {
                assert(marker < 0);
                marker = offset + i;
            }
        }
        assert(write(dst, buf, n) == n);
        offset += n;
    }
    assert(!close(src) && !close(dst) && marker >= 0);
    return marker;
}

static pid_t start(const char *expected, int notify, int resume)
{
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        char a[16], b[16];
        snprintf(a, sizeof a, "%d", notify);
        snprintf(b, sizeof b, "%d", resume);
        execl("./page-copy", "page-copy", expected, a, b, (char *)NULL);
        _exit(127);
    }
    return pid;
}

static void finish(pid_t child)
{
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
}

int main(int argc, char **argv)
{
    char token;
    if (argc == 4) {
        const volatile unsigned char *data = image;
        assert(data[MARK] == argv[1][0]);
        if (atoi(argv[2]) >= 0) {
            assert(data[MIB] == 11);
            assert(write(atoi(argv[2]), "x", 1) == 1);
            assert(read(atoi(argv[3]), &token, 1) == 1);
        }
        assert(data[6 * MIB] == 57 && data[sizeof image - 1] == 93);
        assert(data[MARK] == argv[1][0]);
        return 0;
    }
    off_t marker = copy_image(argv[0]);
    int ready[2], resume[2];
    assert(!pipe(ready) && !pipe(resume));
    pid_t first = start("A", ready[1], resume[0]);
    assert(!close(ready[1]) && read(ready[0], &token, 1) == 1);
    finish(start("A", -1, -1));
    assert(write(resume[1], "y", 1) == 1);
    finish(first);

    /* A cache-only reference must not keep deny_write_access alive. */
    int fd;
    for (int i = 0; (fd = open("page-copy", O_WRONLY)) < 0; ++i) {
        assert(errno == ETXTBSY && i < 100);
        usleep(20000);
    }
    assert(pwrite(fd, "B", 1, marker) == 1 && !close(fd));
    finish(start("B", -1, -1));
    assert(!unlink("page-copy"));
    puts("exec pages passed");
}
