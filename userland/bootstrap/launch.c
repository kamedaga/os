#include "start.h"
#include <pachaos/start.h>

extern const unsigned char service_image[];
extern const uint64_t service_size;

static int check(int status)
{
    if (status < 0) {
        LOG_TEXT("Initial ELF launch failed\n");
        stop(status);
    }
    return status;
}

#ifdef INITIAL_STORAGE
#include "../kobox2_adapter/device_authority.h"

/* バスの権限は起動Taskに留める。候補が複数あるときに列挙順で装置を選ばない。 */
static int claim_storage(void)
{
    struct pacha_cursor cursor = {PACHA_PCI, 0};
    struct pacha_resource resource;
    int found = 0;
    uint64_t id = 0;
    do {
        check(call(PACHA_SYS_DEVICE, PACHA_DEVICE_LIST, BUS, IN(cursor), OUT(resource)));
        if ((resource.attributes >> 8) == 0x010802) {
            if (found) {
                LOG_TEXT("Ambiguous boot NVMe device\n");
                stop(PACHA_INVALID);
            }
            id = resource.id;
            found = 1;
        }
        cursor.cursor = resource.next;
    } while (cursor.cursor);
    if (!found) {
        LOG_TEXT("Missing boot NVMe device\n");
        stop(PACHA_INVALID);
    }
    struct pacha_alloc claim = {{NONE, 0, PH_DEVICE_FUNCTION_RIGHTS | PACHA_R_TRANSFER}, id};
    return check(call(PACHA_SYS_DEVICE, PACHA_DEVICE_CLAIM, BUS, IN(claim), EMPTY));
}
#endif

__attribute__((section(".initial"))) _Noreturn void _start(void)
{
#ifdef INITIAL_SUPERVISOR
    /* モジュールのない起動では最初のpipeがFD 4を使うため、割当て前に調べる。 */
    struct pacha_fd_info module;
    int status_module = call(PACHA_SYS_FD, PACHA_FD_INSPECT, 4, EMPTY, OUT(module));
    if (status_module != PACHA_BAD_FD) check(status_module);
    int has_module = status_module == 0 && module.type == PACHA_MEMORY;
#endif
    /* 入力装置がなくてもFD 0を予約し、書き手のいないパイプでEOFを返す。
     * ログは書込みだけを渡し、親のバス、電源、ログ読取り権を継承させない。 */
    struct pacha_pair_create pipe = {{{NONE, 0, PACHA_R_READ | PACHA_R_WAIT | PACHA_R_TRANSFER}, 1}, PACHA_R_WRITE};
#ifdef INITIAL_SERIAL_INPUT
    pipe.allocation.amount = 4096;
#endif
    _Alignas(8) struct pacha_pair input;
    check(call(PACHA_SYS_IO, PACHA_IO_PIPE, NONE, IN(pipe), OUT(input)));
#ifndef INITIAL_SERIAL_INPUT
    close_fd(input.second);
#endif
    uint64_t rights = PACHA_R_MAP;
#ifdef INITIAL_SUPERVISOR
    /* 通常の初期プログラムには子Taskの生成権を渡さない。 */
    rights |= PACHA_R_SPAWN;
#endif
    uint64_t pass = 0, diagnostics = 0;
#ifdef INITIAL_SUPERVISOR
    /* 監督役は子へ標準エラーの書込み権だけを再委譲できる。 */
    diagnostics = PACHA_R_TRANSFER;
#endif
#ifdef INITIAL_STORAGE
    pass = PACHA_R_TRANSFER;
#endif
#ifdef INITIAL_ROOT
    LOG_TEXT("bootstrap online\n");
    /* rootはサービスに標準入出力を複製する。通常の初期ELFには転送権を与えない。 */
    pass = PACHA_R_TRANSFER;
    struct pacha_event_create event = {
        .create = {NONE, 0, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_WAIT | PACHA_R_TRANSFER}
    };
    int ready = check(call(PACHA_SYS_IO, PACHA_IO_EVENT, NONE, IN(event), EMPTY));
#endif
    struct pacha_initial_fd files[PACHA_BATCH] = {
        {input.first, 0, PACHA_R_READ | PACHA_R_WAIT | pass}, {LOG, 1, PACHA_R_WRITE | pass},
        {LOG, 2, PACHA_R_WRITE | pass | diagnostics}, {NONE, PACHA_LIBC_SELF, rights},
#ifdef INITIAL_ROOT
        {ready, PACHA_READY_FD, PACHA_R_WRITE},
#endif
    };
    unsigned file_count = 4;
#ifdef INITIAL_ROOT
    ++file_count;
#endif
#ifdef INITIAL_SUPERVISOR
    if (has_module)
        files[file_count++] = (struct pacha_initial_fd){4, PACHA_BOOT_MODULE, PACHA_R_READ | PACHA_R_INSPECT | pass};
#endif
#ifdef INITIAL_STORAGE
    if (!has_module) stop(PACHA_INVALID);
    int storage = claim_storage();
    files[file_count++] = (struct pacha_initial_fd){storage, PACHA_BOOT_STORAGE,
                                                    PH_DEVICE_FUNCTION_RIGHTS | PACHA_R_TRANSFER};
#endif
#if defined(INITIAL_ROOT) || defined(INITIAL_STORAGE)
    files[file_count++] = (struct pacha_initial_fd){PACHA_INITIAL_JOB, PACHA_BOOT_JOB, PACHA_BOOT_JOB_RIGHTS};
    files[file_count++] = (struct pacha_initial_fd){PACHA_INITIAL_FACTORY, PACHA_BOOT_FACTORY, PACHA_BOOT_FACTORY_RIGHTS};
#endif
    struct pacha_new_task args = {
        {NONE, 0, PACHA_R_MAP | PACHA_R_SPAWN | PACHA_R_WAIT | PACHA_R_INSPECT}, -1, 0,
        {(uintptr_t)files, file_count},
    };
    int child = check(call(PACHA_SYS_TASK, PACHA_TASK_CREATE, SELF, IN(args), EMPTY));
    close_fd(input.first);
#ifdef INITIAL_STORAGE
    close_fd(storage);
#endif
#ifdef INITIAL_SUPERVISOR
    if (has_module) close_fd(4);
#endif
    struct pacha_context context;
    check(load_static(SELF, child, "initial", service_image, service_size, &context));

    struct pacha_system_info info;
    check(call(PACHA_SYS_SYSTEM, PACHA_SYSTEM_INFO, NONE, EMPTY, OUT(info)));
    uint64_t mask[PACHA_BATCH] = {1};
#ifdef INITIAL_SUPERVISOR
    /* 子の許可CPU集合は生成者の集合に制限される。監督役には全CPUを渡す。 */
    if (info.cpus > PACHA_BATCH * 64) stop(PACHA_LIMIT);
    for (unsigned i = 1; i < info.cpus; ++i)
        mask[i / 64] |= UINT64_C(1) << (i % 64);
#endif
    struct pacha_new_thread thread = {
        {NONE, 0, PACHA_R_START}, context.rip, context.rsp,
        {(uintptr_t)mask, (info.cpus + 63) / 64},
    };
    int first = check(call(PACHA_SYS_THREAD, PACHA_THREAD_CREATE, child, IN(thread), EMPTY));
    check(call(PACHA_SYS_THREAD, PACHA_THREAD_START, first, EMPTY, EMPTY));
    close_fd(first);
#ifdef INITIAL_ROOT
    /* 起動途中でrootが終了しても、通知待ちに取り残されないよう両方を監視する。 */
    _Alignas(8) struct pacha_watch watches[] = {{child, PACHA_EXITED}, {ready, PACHA_READABLE}};
    struct pacha_once startup = {{(uintptr_t)watches, 2}, PACHA_FOREVER};
    check(call(PACHA_SYS_WAIT, PACHA_WAIT_ONCE, NONE, IN(startup), EMPTY));
    uint64_t count = 0;
    struct pacha_range value = {(uintptr_t)&count, sizeof count};
    struct pacha_list list = {(uintptr_t)&value, 1};
    if (call(PACHA_SYS_IO, PACHA_IO_READ, ready, IN(list), EMPTY) == sizeof count && count == 1)
        LOG_TEXT("bootstrap: root ready\n");
    close_fd(ready);
#endif

    /* stdoutの最終行だけではCRTが正常終了したか分からない。終了値を親へ返す。 */
    _Alignas(8) struct pacha_watch watch = {child, PACHA_EXITED};
    struct pacha_once wait = {{(uintptr_t)&watch, 1}, PACHA_FOREVER};
#ifdef INITIAL_SERIAL_INPUT
    extern int serial_input(int, struct pacha_once);
    check(serial_input(input.second, wait));
#endif
    check(call(PACHA_SYS_WAIT, PACHA_WAIT_ONCE, NONE, IN(wait), EMPTY));
    struct pacha_task_info status;
    check(call(PACHA_SYS_TASK, PACHA_TASK_INSPECT, child, EMPTY, OUT(status)));
    close_fd(child);
    if (status.state != PACHA_FINISHED) stop(PACHA_IO_ERROR);
    stop(status.result);
}
