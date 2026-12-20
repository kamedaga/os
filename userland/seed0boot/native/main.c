#include "start.h"

extern const unsigned char service_image[];
extern const uint64_t service_size;

static _Noreturn void launch(int endpoint)
{
    struct pacha_replace image;
    int rc = load_elf(service_image, service_size, &image);
    if (!rc) {
        image.context.rdi = endpoint;
        rc = call(PACHA_SYS_TASK, PACHA_TASK_REPLACE, SELF, IN(image), EMPTY);
        close_fd(image.image);
    }
    LOG_TEXT("Service exec failed\n");
    stop(rc);
}

static int start(int task, int endpoint)
{
    struct pacha_system_info info;
    int rc = call(PACHA_SYS_SYSTEM, PACHA_SYSTEM_INFO, NONE, EMPTY, OUT(info));
    if (rc)
        return rc;
    uint64_t mask[PACHA_BATCH] = {1};
    struct pacha_new_thread args = {
        {NONE, 0, PACHA_R_START | PACHA_R_CONTEXT}, (uintptr_t)launch, 0x7f8000 - 8,
        {(uintptr_t)mask, (info.cpus + 63) / 64}
    };
    int thread = call(PACHA_SYS_THREAD, PACHA_THREAD_CREATE, task, IN(args), EMPTY);
    if (thread < 0)
        return thread;
    struct pacha_context_io set = {.write = 1, .context = {
        .rip = args.entry, .rsp = args.stack, .rflags = 0x202, .rdi = endpoint}};
    struct pacha_context old;
    rc = call(PACHA_SYS_THREAD, PACHA_THREAD_CONTEXT, thread, IN(set), OUT(old));
    if (!rc)
        rc = call(PACHA_SYS_THREAD, PACHA_THREAD_START, thread, EMPTY, EMPTY);
    close_fd(thread);
    return rc;
}

static void require(int ok)
{
    if (!ok) {
        LOG_TEXT("seed0boot startup failed\n");
        stop(PACHA_IO_ERROR);
    }
}

__attribute__((section(".initial"))) _Noreturn void _start(void)
{
    LOG_TEXT("seed0boot online\n");
    struct pacha_pair_create pair = {{{NONE, 0, PACHA_R_CALL | PACHA_R_SET_FLAGS}, 8}, PACHA_R_RECV};
    _Alignas(8) struct pacha_pair ends;
    require(!call(PACHA_SYS_IPC, PACHA_IPC_PAIR, NONE, IN(pair), OUT(ends)));
    /* 子には受信端だけを残す。バスと電源は初期Taskが所有し続ける。 */
    _Alignas(8) struct pacha_flag_change flags = {PACHA_NO_INHERIT, PACHA_NO_INHERIT};
    require(!call(PACHA_SYS_FD, PACHA_FD_FLAGS, ends.first, IN(flags), EMPTY));
    struct pacha_create clone = {NONE, 0, PACHA_R_SPAWN | PACHA_R_WAIT};
    int child = call(PACHA_SYS_TASK, PACHA_TASK_CLONE, SELF, IN(clone), EMPTY);
    require(child >= 0);
    close_fd(ends.second);
    require(!start(child, ends.second));
    static const char text[] = "seed0boot services ready\n";
    struct pacha_call request = {.message.size = sizeof text - 1, .receive = {1, 0, PACHA_FOREVER}};
    for (unsigned i = 0; i < sizeof text - 1; ++i)
        request.message.data[i] = text[i];
    struct pacha_delivery reply;
    require(!call(PACHA_SYS_IPC, PACHA_IPC_CALL, ends.first, IN(request), OUT(reply)));
    require(reply.message.size == 1 && reply.message.data[0] == sizeof text - 1);
    LOG_TEXT("seed0boot supervising logd\n");
    _Alignas(8) struct pacha_watch watch = {child, PACHA_EXITED};
    struct pacha_once wait = {{(uintptr_t)&watch, 1}, PACHA_FOREVER};
    call(PACHA_SYS_WAIT, PACHA_WAIT_ONCE, NONE, IN(wait), EMPTY);
    LOG_TEXT("logd stopped\n");
    stop(PACHA_IO_ERROR);
}
