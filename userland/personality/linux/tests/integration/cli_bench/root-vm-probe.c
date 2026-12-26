// Host-only probe linked with the kernel memory test fixture.
#include "memory_test.h"
#include <time.h>

static long now_ns(void)
{
    struct timespec t;
    assert(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
    return t.tv_sec * 1000000000L + t.tv_nsec;
}

int main(void)
{
    vm_setup();
    struct address_space parent, child;
    assert(space_create(&parent, &pool, &owner, NULL, 0, NULL) == OK);
    for (unsigned j = 0; j < 16; ++j) {
        struct vm_region region = {
            .address = BASE * (j + 1), .length = 16 * P,
            .private = true, .protection = RW, .ceiling = RW,
        };
        uint64_t addr;
        assert(space_map(&parent, &region, 1, &addr) == OK);
        for (unsigned i = 0; i < 16; ++i)
            *access_page(&parent, addr + i * P, VM_WRITE) = 10;
    }

    long start = now_ns();
    for (int i = 0; i < 10000; ++i)
        assert(space_protect(&parent, BASE, P, i % 2 ? RW : VM_READ) == OK);
    long protect_ns = now_ns() - start;

    long clone_ns = 0;
    for (int i = 0; i < 1000; ++i) {
        assert(space_create(&child, &pool, &owner, NULL, 0, NULL) == OK);
        start = now_ns();
        assert(space_clone(&parent, &child) == OK);
        clone_ns += now_ns() - start;
        assert(space_destroy(&child) == OK);
        // Repeated forks leave the rest of the address space marked COW.
        *access_page(&parent, BASE, VM_WRITE) = 9;
    }
    printf("%ld %ld\n", protect_ns / 10000, clone_ns / 1000);
    assert(space_destroy(&parent) == OK);
    vm_teardown();
}
