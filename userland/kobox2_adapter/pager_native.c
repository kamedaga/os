/* SPDX-License-Identifier: MIT */
#include "pager_native.h"
#include "ipc.h"
#include "../../abi/include/pacha/invoke.h"
#include <errno.h>

enum { PAGE = 4096 };

static int status(int rc)
{
    switch (rc) {
    case PACHA_OK: return 0;
    case PACHA_BUSY: return -EBUSY;
    case PACHA_CANCELLED: return -ECANCELED;
    case PACHA_AGAIN:
    case PACHA_TIMEOUT: return -EAGAIN;
    case PACHA_NO_MEMORY:
    case PACHA_QUOTA: return -ENOMEM;
    case PACHA_INVALID: return -EINVAL;
    case PACHA_DENIED: return -EACCES;
    default: return -EIO;
    }
}

int ph_pager_open(void)
{
    int error = ph_reserve_fds(2);
    if (error) return error;
    struct pacha_alloc a = {{PACHA_NO_FD, 0, PACHA_R_BIND | PACHA_R_RECV |
        PACHA_R_SUPPLY | PACHA_R_WRITEBACK}, 64};
    int fd = pacha_invoke(PACHA_SYS_PAGER, PACHA_PAGER_CREATE, PACHA_NO_FD,
                          &a, sizeof a, NULL, 0);
    return fd < 0 ? status(fd) : fd;
}

int ph_pager_close(int fd)
{
    return status(pacha_invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, fd, NULL, 0, NULL, 0));
}

int ph_view_create(int port, uint64_t cookie, size_t count, uint64_t rights)
{
    if (!count || count > SIZE_MAX / PAGE) return -EINVAL;
    int error = ph_reserve_fds(1);
    if (error) return error;
    struct pacha_alloc a = {{PACHA_NO_FD, 0, rights | PACHA_R_PAGER |
        PACHA_R_DISCARD | PACHA_R_RESIZE}, count * PAGE};
    int fd = pacha_invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_CREATE, PACHA_NO_FD,
                          &a, sizeof a, NULL, 0);
    if (fd < 0) return status(fd);
    struct pacha_attachment link = {fd, 0, 0, a.amount, cookie};
    int rc = pacha_invoke(PACHA_SYS_PAGER, PACHA_PAGER_ATTACH, port,
                          &link, sizeof link, NULL, 0);
    if (!rc) return fd;
    ph_pager_close(fd);
    return status(rc);
}

int ph_pager_receive(int port, struct ph_page_request *request)
{
    uint64_t now;
    int error = ph_ipc_now(&now);
    if (error) return error;
    /* 終了時に受信スレッドを回収してからポートを閉じる。 */
    struct pacha_value deadline = {now + 100000000};
    struct pacha_fault fault;
    int rc = pacha_invoke(PACHA_SYS_PAGER, PACHA_PAGER_RECEIVE, port,
                          &deadline, sizeof deadline, &fault, sizeof fault);
    if (rc) return status(rc);
    if (fault.bytes != PAGE || fault.offset % PAGE) return -EPROTO;
    *request = (struct ph_page_request){fault.id, fault.offset, fault.cookie};
    return 0;
}

int ph_pager_supply(int port, uint64_t id, int ram, uint64_t pfn)
{
    if (pfn > UINT64_MAX / PAGE) return -EINVAL;
    struct pacha_supply s = {id, pfn * PAGE, ram, PACHA_SHARE};
    return status(pacha_invoke(PACHA_SYS_PAGER, PACHA_PAGER_SUPPLY, port,
                               &s, sizeof s, NULL, 0));
}

int ph_pager_supply_pages(int port, uint64_t id, int ram,
                          const uint64_t *pfns, size_t count)
{
    uint64_t offsets[PACHA_BATCH];
    if (!count || count > PACHA_BATCH)
        return -EINVAL;

    for (size_t i = 0; i < count; i++) {
        if (pfns[i] > UINT64_MAX / PAGE)
            return -EINVAL;
        offsets[i] = pfns[i] * PAGE;
    }

    struct pacha_list list = {(uintptr_t)offsets, count};
    struct pacha_supply supply = {id, (uintptr_t)&list, ram, PACHA_SHARE_BATCH};
    int rc = pacha_invoke(PACHA_SYS_PAGER, PACHA_PAGER_SUPPLY, port,
                          &supply, sizeof supply, NULL, 0);
    return rc < 0 ? status(rc) : rc;
}

int ph_pager_fail(int port, uint64_t id, int error)
{
    struct pacha_failure f = {id, error == -ENOMEM ? PACHA_NO_MEMORY : PACHA_IO_ERROR, 0};
    return status(pacha_invoke(PACHA_SYS_PAGER, PACHA_PAGER_FAIL, port,
                               &f, sizeof f, NULL, 0));
}

int ph_view_dirty(int port, int fd, size_t count, uint64_t *bits)
{
    /* 共有元は既に同じ内容を持つ。再保護したページの位置だけをLinuxへ返す。
     * 疎な範囲は一括で調べ、変更が複数あれば出力に収まるまで範囲を分ける。 */
    struct pacha_page page;
    for (size_t first = 0; first < count;) {
        size_t n = count - first;
        struct pacha_written written;
        int rc;
        for (;;) {
            struct pacha_writeback wb = {{fd, 0, first * PAGE, n * PAGE, 0},
                                         {(uintptr_t)&page, sizeof page}};
            rc = pacha_invoke(PACHA_SYS_PAGER, PACHA_PAGER_WRITEBACK_BEGIN, port,
                              &wb, sizeof wb, &written, sizeof written);
            if (rc != PACHA_LIMIT || n == 1) break;
            n /= 2;
        }
        if (!rc) {
            size_t i = page.offset / PAGE;
            bits[i / 64] |= UINT64_C(1) << (i % 64);
            struct pacha_saved saved = {written.id, 1};
            rc = pacha_invoke(PACHA_SYS_PAGER, PACHA_PAGER_WRITEBACK_END, port,
                              &saved, sizeof saved, NULL, 0);
            if (rc) return status(rc);
        } else if (rc != PACHA_AGAIN) return status(rc);
        first += n;
    }
    return 0;
}

int ph_view_discard(int fd, size_t count)
{
    struct pacha_range range = {0, count * PAGE};
    return status(pacha_invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_DISCARD, fd,
                               &range, sizeof range, NULL, 0));
}

int ph_view_retire(int port, int fd, int force)
{
    if (force) {
        struct pacha_value zero = {0};
        int rc = pacha_invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_RESIZE, fd,
                              &zero, sizeof zero, NULL, 0);
        if (rc) return status(rc);
    }
    struct pacha_value target = {fd};
    int rc = pacha_invoke(PACHA_SYS_PAGER, PACHA_PAGER_DETACH, port,
                          &target, sizeof target, NULL, 0);
    return rc ? status(rc) : ph_pager_close(fd);
}
