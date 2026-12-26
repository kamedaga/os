#include <assert.h>
#include <stdio.h>
#define PH_ARENA_LAZY 1
#define PH_SANDBOX_FS 1
#include "../image.c"

static unsigned char ram[16 * PH_PAGE_SIZE];
static int native_status;
static unsigned calls;

int ph_drop_ram(int fd, uint64_t offset, uint64_t size)
{
    assert(fd == 60 && offset == 2 * PH_PAGE_SIZE && size == 3 * PH_PAGE_SIZE);
    ++calls;
    return native_status;
}

int main(void)
{
    const size_t mib = 1ul << 20;
    assert(disk_resident_size(38 * mib, 384 * mib, 2048 * mib) == 256 * mib);
    assert(disk_resident_size(38 * mib, 384 * mib, 4096 * mib) == 384 * mib);
    assert(disk_resident_size(38 * mib, 2048 * mib, 8192 * mib) == 1024 * mib);
    assert(disk_resident_size(38 * mib, 384 * mib, 519 * mib) == 64 * mib);
    assert(disk_resident_size(38 * mib, 128 * mib, 2048 * mib) == 128 * mib);
    assert(disk_resident_size(38 * mib, 384 * mib, 0) == 38 * mib);
    assert(disk_resident_size(160 * mib, 384 * mib, 1024 * mib) == 160 * mib);
    struct ph_image image = {.ram_fd = 60, .ram_size = sizeof ram, .direct = ram};
    ram[2 * PH_PAGE_SIZE] = 42;
    assert(!memory_populate(&image, 2, 3));
    assert(ram[2 * PH_PAGE_SIZE] == 42);
    assert(!memory_populate(&image, 15, 1));
    assert(memory_populate(&image, 16, 1) == PACHA_ERR_INVALID);
    assert(memory_populate(&image, 15, 2) == PACHA_ERR_INVALID);
    assert(memory_populate(&image, 0, 0) == PACHA_ERR_INVALID);

    /* 全区間の検証が済む前に先頭だけを破棄してはならない。 */
    struct kobox_linux_memory_range ranges[] = {{2, 3}, {4, 1}};
    assert(memory_discard(&image, ranges, 2) == PACHA_ERR_INVALID);
    assert(!calls);
    for (int i = 0; i <= PACHA_SYSCALL_ERR_MAP; ++i) {
        native_status = -i;
        unsigned before = calls;
        assert(memory_discard(&image, ranges, 1) == native_status);
        assert(calls == before + 1);
    }
    puts("resident adapter: populate bounds, discard validation and status PASS");
}
