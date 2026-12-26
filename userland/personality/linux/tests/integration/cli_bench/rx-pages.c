/* Install this executable as /rx-pages. The fixture is a regular file on
 * the guest rootfs so the test exercises the executable file pager. */
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

enum { PAGE = 4096, PAGES = 512, SIZE = PAGE * PAGES, SPLIT = PAGE * 16 };

static unsigned char *map_file(int prot)
{
    int fd = open("rx.data", O_RDONLY);
    assert(fd >= 0);
    void *p = mmap(NULL, SIZE, prot, MAP_PRIVATE, fd, 0);
    assert(p != MAP_FAILED);
    assert(close(fd) == 0);
    return p;
}

static void check(unsigned char *code)
{
    /* mov eax, SYS_getpid followed by a syscall split across two pages. */
    int (*pid)(void) = (void *)(code + SPLIT - 6);
    assert(pid() == getpid());
    assert(code[SIZE - 1] == 0x90);
}

int main(void)
{
    int fd = open("rx.data", O_CREAT | O_TRUNC | O_WRONLY, 0700);
    assert(fd >= 0);
    unsigned char page[PAGE];
    memset(page, 0x90, sizeof page);
    for (int i = 0; i < PAGES; ++i)
        assert(write(fd, page, PAGE) == PAGE);
    const unsigned char insn[] = {0xb8, 39, 0, 0, 0, 0x0f, 5, 0xc3};
    assert(pwrite(fd, insn, sizeof insn, SPLIT - 6) == sizeof insn);
    assert(!close(fd));

    unsigned char *code = map_file(PROT_READ | PROT_EXEC);
    unsigned char *raw = map_file(PROT_READ | PROT_WRITE);
    assert(!memcmp(raw + SPLIT - 6, insn, sizeof insn));
    raw[SPLIT] = 0;
    unsigned char *second = map_file(PROT_READ);
    assert(!memcmp(second + SPLIT - 6, insn, sizeof insn));
    assert(!munmap(raw, SIZE));
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        /* Fault the suffix first, after both close and fork. */
        assert(code[SPLIT + 1] == 0xc3);
        check(code);
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    check(code);
    unsigned char *other = map_file(PROT_READ | PROT_EXEC);
    assert(!munmap(code, SIZE));
    check(other);
    /* Change a still cold page. The next mapping must see a new cache
     * generation, while already published code remains executable. */
    fd = open("rx.data", O_WRONLY);
    assert(fd >= 0);
    unsigned char changed = 0xc3;
    assert(pwrite(fd, &changed, 1, 40 * PAGE) == 1);
    assert(!close(fd));
    /* A writer must not turn a cold private data page into an I/O error. */
    assert(second[40 * PAGE] == changed);
    assert(!munmap(second, SIZE));
    unsigned char *fresh = map_file(PROT_READ | PROT_EXEC);
    assert(fresh[40 * PAGE] == changed);
    raw = map_file(PROT_READ);
    assert(raw[40 * PAGE] == changed && !memcmp(raw + SPLIT - 6, insn, sizeof insn));
    assert(!munmap(raw, SIZE));
    check(other);
    assert(!munmap(fresh, SIZE));
    assert(!munmap(other, SIZE));
    fd = open("rx.data", O_RDONLY);
    unsigned char original[sizeof insn];
    assert(fd >= 0 && pread(fd, original, sizeof original, SPLIT - 6) == sizeof original);
    assert(!memcmp(original, insn, sizeof insn));
    assert(!close(fd) && !unlink("rx.data"));
    puts("rx pages passed");
}
