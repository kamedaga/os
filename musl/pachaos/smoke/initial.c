#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "libc check failed at line %d: %s (errno=%d)\n", __LINE__, #expr, errno); \
    return __LINE__; \
} } while (0)

static _Thread_local volatile int initialized = 17;
static _Thread_local volatile char empty[8192];

int main(int argc, char **argv, char **envp)
{
    CHECK(argc == 1 && !strcmp(argv[0], "initial") && !argv[1] && !envp[0]);
    CHECK(getauxval(AT_PAGESZ) == 4096 && getauxval(AT_PHENT) == sizeof(Elf64_Phdr));
    CHECK(getauxval(AT_PHDR) && getauxval(AT_PHNUM) && getauxval(AT_ENTRY));
    CHECK(!strcmp((char *)getauxval(AT_EXECFN), argv[0]));
    CHECK(initialized == 17 && !empty[0] && !empty[sizeof empty - 1]);
    initialized = 42;
    empty[sizeof empty - 1] = 7;
    CHECK(printf("Hello, PachaOS!\n") > 0 && fflush(stdout) == 0);
    char ch;
    CHECK(read(STDIN_FILENO, &ch, 1) == 0);
    CHECK(fprintf(stderr, "stderr: online\n") > 0);

    int *p = malloc(sizeof *p);
    CHECK(p);
    *p = initialized;
    CHECK(printf("malloc: %d\n", *p) > 0);
    free(p);

    /* 小さなサイズクラスから専用の写像に移った後も内容を保持する。 */
    unsigned char *block = calloc(257, 3);
    CHECK(block);
    for (int i = 0; i < 771; ++i) {
        CHECK(!block[i]);
        block[i] = (unsigned char)i;
    }
    block = realloc(block, 262144);
    CHECK(block);
    block[262143] = 91;
    block = realloc(block, 524288);
    CHECK(block && block[262143] == 91);
    for (int i = 0; i < 771; ++i) CHECK(block[i] == (unsigned char)i);
    free(block);
    CHECK(printf("calloc and realloc passed\n") > 0 && fflush(stdout) == 0);

    const int flags = MAP_PRIVATE | MAP_ANONYMOUS, rw = PROT_READ | PROT_WRITE;
    unsigned char *mem = mmap(NULL, 4097, rw, flags, -1, 0);
    CHECK(mem != MAP_FAILED && !((uintptr_t)mem % 4096));
    CHECK(mem[0] == 0 && mem[4096] == 0);
    errno = 0;
    CHECK(mmap(mem, 4096, rw, flags | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED && errno == EEXIST);
    mem[0] = 10;
    mem[4096] = 11;
    CHECK(mprotect(mem, 4096, PROT_NONE) == 0);
    CHECK(mprotect(mem, 4096, PROT_READ) == 0 && mem[0] == 10);
    CHECK(mprotect(mem, 4096, rw) == 0);
    mem[0]++;
    CHECK(printf("mmap: %p\n", (void *)mem) > 0 && fflush(stdout) == 0);
    CHECK(munmap(mem, 4096) == 0 && mem[4096] == 11);
    CHECK(mprotect(mem, 8192, PROT_READ) == -1 && errno == ENOMEM);
    mem[4096] = 12;
    CHECK(mmap(mem, 4096, rw, flags | MAP_FIXED_NOREPLACE, -1, 0) == mem && !mem[0]);
    CHECK(mem[4096] == 12);
    CHECK(munmap(mem, 4097) == 0);
    /* 共有元の一時FDが残ると、初期FD表の空き枠を使い切る。 */
    for (int i = 0; i < 32; ++i) {
        volatile int *shared = mmap(NULL, 4096, rw, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        CHECK(shared != MAP_FAILED && *shared == 0);
        *shared = i;
        CHECK(*shared == i && munmap((void *)shared, 4096) == 0);
    }
    errno = 0;
    CHECK(mmap(NULL, 0, rw, flags, -1, 0) == MAP_FAILED && errno == EINVAL);
    CHECK(munmap((void *)1, 4096) == -1 && errno == EINVAL);
    CHECK(initialized == 42 && empty[sizeof empty - 1] == 7);
    /* 最後の行はexitのstdio後処理だけで送信する。 */
    printf("native libc passed\n");
    return 0;
}
