/* SPDX-License-Identifier: MIT */
#include "runtime_native.h"
#include "../../abi/include/pacha/invoke.h"
#include "../../musl/pachaos/include/pachaos/start.h"

void ph_console_write(const void *bytes, size_t length)
{
    /* 診断中に待機やメモリ確保を増やさない。標準エラーの出力失敗は呼出元へ伝播させない。 */
    struct pacha_range range = {(uintptr_t)bytes, length};
    struct pacha_list list = {(uintptr_t)&range, 1};
    (void)pacha_invoke(PACHA_SYS_IO, PACHA_IO_WRITE, 2, &list, sizeof list, NULL, 0);
}

_Noreturn void ph_exit(int code)
{
    struct pacha_reason reason = {.reason = code};
    (void)pacha_invoke(PACHA_SYS_TASK, PACHA_TASK_EXIT, PACHA_NO_FD, &reason, sizeof reason, NULL, 0);
    __builtin_trap();
}

int ph_allocate_private(size_t bytes, void **base)
{
    /* ホスト側の管理情報はLinuxの物理メモリと別の私有領域に置き、実行権限を持たせない。 */
    const unsigned rw = PACHA_VM_READ | PACHA_VM_WRITE;
    struct pacha_mapping map = {
        .address = UINT64_C(0x100000000), .bytes = bytes, .placement = PACHA_HINT,
        .protection = rw, .ceiling = rw, .source = PACHA_NO_FD, .private_copy = 1,
    };
    struct pacha_list list = {(uintptr_t)&map, 1};
    uint64_t address;
    int rc = pacha_invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, PACHA_LIBC_SELF,
                          &list, sizeof list, &address, sizeof address);
    if (!rc) *base = (void *)address;
    return rc;
}

int ph_unmap(void *base, size_t bytes)
{
    struct pacha_range range = {(uintptr_t)base, bytes};
    return pacha_invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_UNMAP, PACHA_LIBC_SELF,
                        &range, sizeof range, NULL, 0);
}

int ph_wait_word(atomic_uint *word, unsigned expected)
{
    struct pacha_futex_wait wait = {(uintptr_t)word, PACHA_FOREVER, expected, 0};
    int rc = pacha_invoke(PACHA_SYS_FUTEX, PACHA_FUTEX_WAIT, PACHA_NO_FD,
                          &wait, sizeof wait, NULL, 0);
    /* 待機登録前の値変更も起床と同じく、呼出元が条件を再検査する。 */
    return rc == PACHA_AGAIN || rc == PACHA_CANCELLED ? 0 : rc;
}

int ph_wake_all(atomic_uint *word)
{
    struct pacha_wake wake = {(uintptr_t)word, UINT32_MAX, 0};
    int rc = pacha_invoke(PACHA_SYS_FUTEX, PACHA_FUTEX_WAKE, PACHA_NO_FD,
                          &wake, sizeof wake, NULL, 0);
    return rc < 0 ? rc : 0;
}

int ph_guard_page(void *base)
{
    struct pacha_protect guard = {.range = {(uintptr_t)base, 4096}};
    return pacha_invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_PROTECT, PACHA_LIBC_SELF,
                        &guard, sizeof guard, NULL, 0);
}

int ph_set_tls(uintptr_t fs, uintptr_t gs)
{
    struct pacha_tls tls = {fs, gs};
    return pacha_invoke(PACHA_SYS_THREAD, PACHA_THREAD_TLS, PACHA_NO_FD,
                        &tls, sizeof tls, NULL, 0);
}

static int release_fd(int fd)
{
    return pacha_invoke(PACHA_SYS_FD, PACHA_FD_CLOSE, fd, NULL, 0, NULL, 0);
}

int ph_new_thread(uintptr_t entry, uintptr_t stack, uintptr_t fs)
{
    struct pacha_system_info system;
    int rc = pacha_invoke(PACHA_SYS_SYSTEM, PACHA_SYSTEM_INFO, PACHA_NO_FD,
                          NULL, 0, &system, sizeof system);
    if (rc) return rc;
    if (!system.cpus || system.cpus > PACHA_BATCH * 64) return PACHA_LIMIT;

    /* 親が許されたCPUの範囲内で配置をカーネルに任せる。 */
    uint64_t mask[PACHA_BATCH];
    size_t words = (system.cpus + 63) / 64;
    for (size_t i = 0; i < words; ++i) mask[i] = UINT64_MAX;
    struct pacha_new_thread create = {
        .create = {PACHA_NO_FD, 0, PACHA_R_START | PACHA_R_CONTEXT | PACHA_R_SIGNAL |
                                   PACHA_R_WAIT | PACHA_R_INSPECT},
        .entry = entry, .stack = stack, .affinity = {(uintptr_t)mask, words},
    };
    int fd = pacha_invoke(PACHA_SYS_THREAD, PACHA_THREAD_CREATE, PACHA_LIBC_SELF,
                          &create, sizeof create, NULL, 0);
    if (fd < 0) return fd;

    /* 最初の命令からFS経由で現在のph_taskを参照できるよう、開始前に設定する。 */
    struct pacha_context_io init = {
        .write = 1, .context = {.rip = entry, .rsp = stack, .fs = fs, .rflags = 0x202},
    };
    struct pacha_context applied;
    rc = pacha_invoke(PACHA_SYS_THREAD, PACHA_THREAD_CONTEXT, fd,
                      &init, sizeof init, &applied, sizeof applied);
    if (!rc) return fd;
    int cleanup = release_fd(fd);
    return cleanup ? cleanup : rc;
}

int ph_start_thread(int fd)
{
    return pacha_invoke(PACHA_SYS_THREAD, PACHA_THREAD_START, fd, NULL, 0, NULL, 0);
}

_Noreturn void ph_exit_thread(void)
{
    struct pacha_reason reason = {0};
    (void)pacha_invoke(PACHA_SYS_THREAD, PACHA_THREAD_EXIT, PACHA_NO_FD,
                       &reason, sizeof reason, NULL, 0);
    __builtin_trap();
}

void ph_yield_thread(void)
{
    (void)pacha_invoke(PACHA_SYS_THREAD, PACHA_THREAD_YIELD, PACHA_NO_FD, NULL, 0, NULL, 0);
}

int ph_join_thread(int fd)
{
    _Alignas(8) struct pacha_watch watch = {fd, PACHA_EXITED};
    struct pacha_once wait = {{(uintptr_t)&watch, 1}, PACHA_FOREVER};
    int rc;
    do {
        rc = pacha_invoke(PACHA_SYS_WAIT, PACHA_WAIT_ONCE, PACHA_NO_FD,
                          &wait, sizeof wait, NULL, 0);
    } while (rc == PACHA_CANCELLED);
    if (rc < 0) return rc;

    /* 終了が確定するまで、呼出元はTLSとスタックを再利用できない。 */
    struct pacha_reason status;
    rc = pacha_invoke(PACHA_SYS_THREAD, PACHA_THREAD_RESULT, fd,
                      NULL, 0, &status, sizeof status);
    if (rc) return rc;
    rc = release_fd(fd);
    if (rc) return rc;
    return status.reason ? PACHA_IO_ERROR : 0;
}

int ph_wait_until(atomic_uint *word, unsigned expected, uint64_t deadline)
{
    struct pacha_futex_wait wait = {(uintptr_t)word, deadline, expected, 0};
    int rc = pacha_invoke(PACHA_SYS_FUTEX, PACHA_FUTEX_WAIT, PACHA_NO_FD,
                          &wait, sizeof wait, NULL, 0);
    /* 再設定、期限、通知のどれで起きても、ロックの下で現在の期限を読み直す。 */
    return rc == PACHA_TIMEOUT || rc == PACHA_AGAIN || rc == PACHA_CANCELLED ? 0 : rc;
}

int ph_clock_scale(struct ph_clock_scale *scale)
{
    int fd = pacha_invoke(PACHA_SYS_TIME, PACHA_TIME_PAGE, PACHA_NO_FD, NULL, 0, NULL, 0);
    if (fd < 0) return fd;
    struct pacha_mapping map = {
        .address = UINT64_C(0x100000000), .bytes = 4096, .source = fd, .placement = PACHA_HINT,
        .protection = PACHA_VM_READ, .ceiling = PACHA_VM_READ,
    };
    struct pacha_list list = {(uintptr_t)&map, 1};
    uint64_t address;
    int rc = pacha_invoke(PACHA_SYS_MEMORY, PACHA_MEMORY_MAP, PACHA_LIBC_SELF,
                          &list, sizeof list, &address, sizeof address);
    if (release_fd(fd)) ph_exit(1);
    if (rc) return rc;
    const struct pacha_clock_page *page = (const void *)address;
    *scale = (struct ph_clock_scale){page->origin, page->ticks_per_ms};
    if (ph_unmap((void *)address, 4096)) ph_exit(1);
    return 0;
}

__attribute__((target("general-regs-only")))
int ph_read_clock(uint64_t id, uint64_t *ns)
{
    struct pacha_value clock = {id};
    struct pacha_time result;
    int rc = pacha_invoke(PACHA_SYS_TIME, PACHA_TIME_READ, PACHA_NO_FD,
                          &clock, sizeof clock, &result, sizeof result);
    *ns = rc ? 0 : result.ns;
    return rc;
}
