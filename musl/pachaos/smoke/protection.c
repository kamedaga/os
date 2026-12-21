#define _GNU_SOURCE
#include <stdio.h>
#include <sys/mman.h>

int main(void)
{
    volatile int *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) return 1;
    *page = 42;
    if (mprotect((void *)page, 4096, PROT_READ) || *page != 42) return 2;
    /* 既に書いたページのTLBを無効化し忘れていれば、この書込みが通ってしまう。 */
    fprintf(stderr, "Testing write protection at %p\n", (void *)page);
    *page = 1;
    return 3;
}
