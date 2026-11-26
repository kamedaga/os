#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

/* Eight aliases retain 12 MiB of physical pages. Their descriptor and pin-slot
 * metadata remain separate charges. This reproduces GUI buffers failing
 * because each alias previously consumed another full physical-page charge. */
int main(void)
{
    enum { ALIASES = 8 };
    const size_t size = 12 * 1024 * 1024;
    volatile unsigned char *maps[ALIASES];
    int fd = memfd_create("shared-alias-budget", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, size)) {
        perror("create shared file");
        return 1;
    }
    for (unsigned i = 0; i < ALIASES; i++) {
        void *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED) {
            perror("mmap alias");
            return 1;
        }
        maps[i] = map;
        for (size_t page = 0; page < size; page += 4096) {
            if (!i)
                maps[i][page] = 73;
            else if (maps[i][page] != 73)
                return 2;
        }
        printf("alias %u populated\n", i);
        fflush(stdout);
    }

    /* Releasing the first alias must leave every remaining physical pin
     * charged and valid. Shrink/grow must retire and reacquire charges. */
    if (munmap((void *)maps[0], size) || ftruncate(fd, 4096) ||
        ftruncate(fd, size))
        return 3;
    for (unsigned i = 1; i < ALIASES; i++) {
        if (maps[i][0] != 73 || maps[i][size - 4096] != 0)
            return 4;
        maps[i][size - 4096] = 0;
    }
    if (close(fd))
        return 5;
    for (unsigned i = 1; i < ALIASES; i++)
        if (munmap((void *)maps[i], size))
            return 6;
    puts("SHARED_ALIAS_BUDGET=PASS");
    return 0;
}
