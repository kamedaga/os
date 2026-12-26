/* Build this source as both a static and a dynamic ET_EXEC. Each transition
 * must preserve the process and its open file, but reset private ELF data. */
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static const unsigned char table[8 << 20] = {
    [0] = 11, [sizeof table / 2] = 17, [sizeof table - 1] = 29
};
static volatile unsigned char scratch[8192];
static volatile int initial = 42;

int main(int argc, char **argv)
{
    assert(argc == 1 || argc == 4);
    int step = argc == 1 ? 0 : atoi(argv[1]);
    int fd = argc == 1 ? open("chain.data", O_CREAT | O_EXCL | O_RDWR, 0600) : atoi(argv[2]);
    int pid = argc == 1 ? getpid() : atoi(argv[3]);
    assert(fd >= 0 && step >= 0 && step <= 12 && pid == getpid());
    assert(lseek(fd, 0, SEEK_CUR) == step);
    assert(write(fd, "x", 1) == 1);

    const volatile unsigned char *data = table;
    assert(data[sizeof table - 1] == 29 && data[0] == 11 && data[sizeof table / 2] == 17);
    assert(initial == 42 && !scratch[sizeof scratch - 1]);
    initial = 0;
    scratch[sizeof scratch - 1] = 1;
    if (step == 12) {
        assert(close(fd) == 0 && unlink("chain.data") == 0);
        puts("exec chain passed");
        return 0;
    }

    char next[16], descriptor[16], process[16];
    snprintf(next, sizeof next, "%d", step + 1);
    snprintf(descriptor, sizeof descriptor, "%d", fd);
    snprintf(process, sizeof process, "%d", pid);
    const char *path = step % 2 ? "/chain-static" : "/chain-dynamic";
    execl(path, path, next, descriptor, process, (char *)NULL);
    perror(path);
    return 1;
}
