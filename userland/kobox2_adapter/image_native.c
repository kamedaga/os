/* SPDX-License-Identifier: MIT */
#include "image_native.h"
#include "../../abi/include/pacha/invoke.h"
#include "../../musl/pachaos/include/pachaos/start.h"

enum { PAGE = 4096 };

size_t ph_machine_ram(void)
{
    struct pacha_system_info info;
    if (pacha_invoke(PACHA_SYS_SYSTEM, PACHA_SYSTEM_INFO, PACHA_NO_FD,
                     NULL, 0, &info, sizeof info) ||
        info.page_bytes != PAGE || info.pages > SIZE_MAX / PAGE)
        return 0;
    return info.pages * PAGE;
}

int ph_ram_create(size_t size)
{
    const uint64_t rights = PACHA_R_READ | PACHA_R_WRITE | PACHA_R_MAP_EXEC |
        PACHA_R_INSPECT | PACHA_R_DMA | PACHA_R_DISCARD | PACHA_R_SHARE;
    struct pacha_alloc alloc = {{PACHA_NO_FD, 0, rights}, size};
    return pacha_invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_CREATE, PACHA_NO_FD,
                        &alloc, sizeof alloc, NULL, 0);
}

static long install(struct pacha_mapping *maps, size_t count)
{
    struct pacha_list list = {(uintptr_t)maps, count};
    uint64_t output[PACHA_BATCH];
    int error = pacha_invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, PACHA_LIBC_SELF,
                             &list, sizeof list, output, count * sizeof *output);
    return error ? (long)error : (long)output[0];
}

long ph_window_reserve(uintptr_t requested, size_t size)
{
    struct pacha_mapping map = {
        .address = requested ? requested : UINT64_C(0x100000000), .bytes = size,
        .source = PACHA_NO_FD, .private_copy = 1, .placement = requested ? PACHA_FIXED : PACHA_HINT,
    };
    return install(&map, 1);
}

long ph_window_reset(uintptr_t address, size_t size)
{
    /* 未使用になった窓も予約し続ける。解放と再確保の隙間を他の割当てに使わせない。 */
    struct pacha_mapping map = {
        .address = address, .bytes = size, .placement = PACHA_REPLACE,
        .source = PACHA_NO_FD, .private_copy = 1,
    };
    return install(&map, 1);
}

static struct pacha_mapping shared(int fd, uintptr_t address, uint64_t offset,
                                    size_t size, unsigned access)
{
    return (struct pacha_mapping){
        .address = address, .bytes = size, .offset = offset, .source = fd,
        .protection = access, .ceiling = PACHA_VM_READ | PACHA_VM_WRITE | PACHA_VM_EXEC,
        .placement = PACHA_REPLACE,
    };
}

long ph_map_ram(int fd, uintptr_t address, uint64_t offset, size_t size, unsigned access)
{
    struct pacha_mapping map = shared(fd, address, offset, size, access);
    return install(&map, 1);
}

int ph_map_pages(int fd, uintptr_t address, const uint64_t *indices, size_t count, unsigned access)
{
    if (!count || !indices || count > (UINTPTR_MAX - address) / PAGE) return PACHA_INVALID;
    /* 呼出元が窓を排他し、全バッチ成功後に公開する。途中の失敗では以前の写像を
     * 一般には復元できないため、呼出元はサンドボックスを終了する。 */
    size_t i = 0;
    while (i < count) {
        struct pacha_mapping maps[PACHA_BATCH];
        size_t used = 0;
        while (i < count && used < PACHA_BATCH) {
            if (indices[i] >= UINT64_MAX / PAGE) return PACHA_INVALID;
            size_t first = i++;
            while (i < count && indices[i] == indices[i - 1] + 1) ++i;
            maps[used++] = shared(fd, address + first * PAGE, indices[first] * PAGE,
                                  (i - first) * PAGE, access);
        }
        long result = install(maps, used);
        if (result < 0) return (int)result;
    }
    return 0;
}

int ph_set_access(uintptr_t address, size_t size, unsigned access)
{
    struct pacha_protect protect = {{address, size}, access, 0};
    return pacha_invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_PROTECT, PACHA_LIBC_SELF,
                        &protect, sizeof protect, NULL, 0);
}

int ph_drop_ram(int fd, uint64_t offset, uint64_t size)
{
    struct pacha_range range = {offset, size};
    return pacha_invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_DISCARD, fd,
                        &range, sizeof range, NULL, 0);
}

/* キューの長さはローカルの構成から算出する。相手の提示するサイズは使わない。 */
long ph_map_queue(int fd, size_t size)
{
    unsigned rw = PACHA_VM_READ | PACHA_VM_WRITE;
    struct pacha_mapping map = {
        .address = UINT64_C(0x100000000), .bytes = size, .source = fd,
        .protection = rw, .ceiling = rw, .placement = PACHA_HINT,
    };
    return install(&map, 1);
}
