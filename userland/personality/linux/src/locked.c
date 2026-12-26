#define _GNU_SOURCE
#include "runtime.h"
#include <stdlib.h>
#include <string.h>

/* 常駐済みの匿名私有ページには swap や外部 pager による回収がない。
 * 明示的な破棄を防ぐため、Linux 側ではページ番号を昇順に保持する。
 * 解除と写像の置換は、メモリ不足でも追加確保なしで処理できる。 */
static uintptr_t *pages;
static size_t count;

static size_t lower_bound(uintptr_t address)
{
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (pages[mid] < address) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

int locked_overlap(uintptr_t start, uintptr_t end)
{
    size_t i = lower_bound(start);
    return i < count && pages[i] < end;
}

void unlock_all(void)
{
    free(pages);
    pages = NULL;
    count = 0;
}

void unlock_pages(uintptr_t start, uintptr_t end)
{
    size_t first = lower_bound(start), last = lower_bound(end);
    if (first == last) return;
    memmove(pages + first, pages + last, (count - last) * sizeof *pages);
    count -= last - first;
    if (!count) unlock_all();
}

long lock_pages(uintptr_t start, uintptr_t end)
{
    size_t first = lower_bound(start), last = lower_bound(end);
    size_t length = (end - start) / 4096;
    size_t total = count - (last - first) + length;
    if (!memlock_limit()) return -EPERM;
    if (total > memlock_limit() / 4096) return -ENOMEM;

    /* private_range で確認済みの匿名私有写像。mlock は初回アクセス前の
     * ページも常駐させる。内容を書き戻すと並行する更新を失うため読み取るだけにする。
     * 全範囲の常駐を確認するまではロック集合も課金量も変更しない。 */
    for (uintptr_t at = start; at < end; at += 4096) {
        struct pacha_region page;
        if (pacha_sys_memory_query(PACHA_LIBC_SELF, (struct pacha_value){at}, &page) || !page.id)
            return -ENOMEM;
        if (page.resident) continue;
        if (!(page.protection & PACHA_VM_READ) || (linux_pku && page.key != 1)) return -EAGAIN;
        (void)*(volatile const unsigned char *)at;
        if (pacha_sys_memory_query(PACHA_LIBC_SELF, (struct pacha_value){at}, &page) ||
            !page.resident) return -EAGAIN;
    }
    if (total == count) return 0;
    uintptr_t *next = realloc(pages, total * sizeof *pages);
    if (!next) return -ENOMEM;
    pages = next;
    memmove(pages + first + length, pages + last, (count - last) * sizeof *pages);
    for (size_t i = 0; i < length; ++i) pages[first + i] = start + i * 4096;
    count = total;
    return 0;
}
