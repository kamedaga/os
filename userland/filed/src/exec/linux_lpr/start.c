#include "internal.h"

#include <stdlib.h>
#include <string.h>

#include "pacha/ipc.h"
#include "pacha/syscall.h"

enum {
    LPR_EXEC_LINUX_STACK_SIZE = 8u * 1024u * 1024u,
    LPR_EXEC_LINUX_STACK_INITIAL_MIN = 64u * 1024u,
    LPR_EXEC_LINUX_AUXV_WORDS = 32u,
};


static int push_u64(unsigned char *stack, uint64_t *sp, uint64_t value)
{
    if (stack == NULL || sp == NULL || *sp < 8) {
        return -22;
    }
    *sp -= 8;
    lpr_exec_wr64(stack + *sp, value);
    return 0;
}

static int copy_stack_string(
    unsigned char *stack,
    uint64_t *sp,
    uint64_t stack_base,
    const char *string,
    uint64_t *out_va)
{
    if (stack == NULL || sp == NULL || string == NULL || out_va == NULL) {
        return -22;
    }
    const uint64_t len = (uint64_t)strlen(string) + 1u;
    if (len > *sp) {
        return -7;
    }
    *sp -= len;
    memcpy(stack + *sp, string, (size_t)len);
    *out_va = stack_base + *sp;
    return 0;
}

static uint64_t request_argc(const filed_exec_path_t *request)
{
    if (request == NULL || request->argc == 0) {
        return 1;
    }
    return request->argc;
}

static const char *request_arg(const filed_exec_path_t *request, uint64_t index)
{
    if (request == NULL) {
        return "";
    }
    if (request->argc != 0 && index < request->argc) {
        return filed_exec_string(request, request->argv[index]);
    }
    return request->path;
}

static int lpr_exec_start_plan_impl(lpr_exec_plan_t *plan, const filed_exec_path_t *request, pacha_fd_t bootstrap_fd, int start_thread, uint64_t *argv_va, uint64_t *envp_va)
{
    if (plan == NULL || request == NULL || plan->process_fd < 16) {
        return -22;
    }
    /* References may repeat the same string. Charge every copied occurrence,
     * not just request->string_bytes, so large valid argv/env lists still fit. */
    uint64_t initial_bytes = 4096u + strlen(request->path) + 1u;
    for (uint64_t i = 0; i < request_argc(request); ++i) {
        const char *arg = request_arg(request, i);
        if (arg == NULL) return -22;
        initial_bytes += strlen(arg) + 1u;
    }
    for (uint64_t i = 0; i < request->envc; ++i) {
        const char *env = filed_exec_string(request, request->envp[i]);
        if (env == NULL) return -22;
        initial_bytes += strlen(env) + 1u;
    }
    initial_bytes = (initial_bytes + 4095u) & ~4095ull;
    if (initial_bytes < LPR_EXEC_LINUX_STACK_INITIAL_MIN)
        initial_bytes = LPR_EXEC_LINUX_STACK_INITIAL_MIN;
    if (initial_bytes >= LPR_EXEC_LINUX_STACK_SIZE) return -7;
    const uint64_t stack_rights =
        PACHA_FD_RIGHT_INSPECT |
        PACHA_FD_RIGHT_TRANSFER |
        PACHA_FD_RIGHT_CLOSE |
        PACHA_FD_RIGHT_MAP_READ |
        PACHA_FD_RIGHT_MAP_WRITE;
    uint64_t stage_start = lpr_exec_now_ns();
    uint64_t stage_start_cycles = lpr_exec_now_cycles();
    const pacha_fd_t stack_fd = pacha_vmo_create(LPR_EXEC_LINUX_STACK_SIZE, stack_rights,
        PACHA_VMO_CREATE_ZERO_ON_DEMAND);
    lpr_exec_metric("start_stack_vmo", stage_start, lpr_exec_now_ns());
    lpr_exec_metric_cycles("start_stack_vmo", stage_start_cycles, lpr_exec_now_cycles());
    if (stack_fd < 16) {
        return -12;
    }
    stage_start = lpr_exec_now_ns();
    stage_start_cycles = lpr_exec_now_cycles();
    unsigned char *stack = pacha_mmap(
        stack_fd,
        initial_bytes,
        PACHA_PROT_READ | PACHA_PROT_WRITE,
        PACHA_MMAP_SHARED,
        LPR_EXEC_LINUX_STACK_SIZE - initial_bytes);
    lpr_exec_metric("start_stack_mmap", stage_start, lpr_exec_now_ns());
    lpr_exec_metric_cycles("start_stack_mmap", stage_start_cycles, lpr_exec_now_cycles());
    if (stack == NULL) {
        (void)pacha_fd_close(stack_fd);
        return -12;
    }
    stage_start = lpr_exec_now_ns();
    stage_start_cycles = lpr_exec_now_cycles();
    /* One lazy VMO keeps the entire Linux stack one VMA. Splitting the
     * initialized slice into a separate mapping makes pthread_getattr_np
     * mistake that boundary for the end of the main stack. Only argv/env/
     * auxv pages are populated here; the rest remains zero-on-demand. */
    uint64_t stack_base = 0;
    int stack_map_status = -22;
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
        uint64_t entropy = 0;
        if (pacha_getrandom(&entropy, sizeof(entropy), 0) != sizeof(entropy)) {
            stack_map_status = -5;
            break;
        }
        const uint64_t reservation_base =
            0x0000040000000000ull + (entropy & 0x000000fffffff000ull);
        const uint64_t lazy_bytes =
            LPR_EXEC_LINUX_STACK_SIZE - initial_bytes;
        stack_base = reservation_base + lazy_bytes;
        const struct pacha_process_map_batch_entry mapping = {
            .vmo_fd = (uint64_t)(uint32_t)stack_fd,
            .target_va = reservation_base,
            .size = LPR_EXEC_LINUX_STACK_SIZE,
            .prot = PACHA_PROT_READ | PACHA_PROT_WRITE,
            .vmo_offset = 0,
            .flags = PACHA_PROCESS_MAP_PRIVATE,
        };
        stack_map_status = pacha_process_map_batch(plan->process_fd, &mapping, 1);
        if (stack_map_status != -22) break;
    }
    lpr_exec_metric("start_stack_map_child", stage_start, lpr_exec_now_ns());
    lpr_exec_metric_cycles("start_stack_map_child", stage_start_cycles, lpr_exec_now_cycles());
    if (stack_map_status != 0) {
        (void)pacha_munmap(stack, initial_bytes);
        (void)pacha_fd_close(stack_fd);
        return stack_map_status;
    }
    uint64_t sp = initial_bytes;
    const uint64_t argc = request_argc(request);
    const uint64_t envc = request->envc;
    uint64_t execfn_va = 0;

    stage_start = lpr_exec_now_ns();
    stage_start_cycles = lpr_exec_now_cycles();
    for (uint64_t i = request->envc; i > 0; --i) {
        const int status = copy_stack_string(
            stack,
            &sp,
            stack_base,
            filed_exec_string(request, request->envp[i - 1u]),
            &envp_va[i - 1u]);
        if (status != 0) {
            (void)pacha_munmap(stack, initial_bytes);
            (void)pacha_fd_close(stack_fd);
            return status;
        }
    }
    for (uint64_t i = argc; i > 0; --i) {
        const int status = copy_stack_string(stack, &sp, stack_base, request_arg(request, i - 1u), &argv_va[i - 1u]);
        if (status != 0) {
            (void)pacha_munmap(stack, initial_bytes);
            (void)pacha_fd_close(stack_fd);
            return status;
        }
    }
    {
        const int status = copy_stack_string(
            stack,
            &sp,
            stack_base,
            request->path,
            &execfn_va);
        if (status != 0) {
            (void)pacha_munmap(stack, initial_bytes);
            (void)pacha_fd_close(stack_fd);
            return status;
        }
    }
    sp &= ~(LPR_IMAGE_INITIAL_STACK_ALIGNMENT - 1u);
    sp -= LPR_IMAGE_INITIAL_RANDOM_BYTES;
    const uint64_t random_va = stack_base + sp;
    if (pacha_getrandom(stack + sp, LPR_IMAGE_INITIAL_RANDOM_BYTES, 0) !=
        (int)LPR_IMAGE_INITIAL_RANDOM_BYTES)
    {
        (void)pacha_munmap(stack, initial_bytes);
        (void)pacha_fd_close(stack_fd);
        return -5;
    }
    sp &= ~(LPR_IMAGE_INITIAL_STACK_ALIGNMENT - 1u);

    const int has_bootstrap =
        (request->flags & FILED_EXEC_BOOTSTRAP_FD) != 0 && bootstrap_fd >= 16;
    const uint64_t stack_table_words =
        LPR_EXEC_LINUX_AUXV_WORDS +
        (has_bootstrap ? 2u : 0u) +
        1u + envc +
        1u + argc +
        1u;
    if (((sp - stack_table_words * sizeof(uint64_t)) &
            (LPR_IMAGE_INITIAL_STACK_ALIGNMENT - 1u)) != 0 &&
        push_u64(stack, &sp, 0) != 0)
    {
        (void)pacha_munmap(stack, initial_bytes);
        (void)pacha_fd_close(stack_fd);
        return -12;
    }
    if (push_u64(stack, &sp, 0) != 0 ||
        push_u64(stack, &sp, LPR_IMAGE_AT_NULL) != 0 ||
        (has_bootstrap &&
            (push_u64(stack, &sp, LPR_BOOTSTRAP_FD) != 0 ||
             push_u64(stack, &sp, LPR_IMAGE_AT_BOOTSTRAP_FD) != 0)) ||
        push_u64(stack, &sp, execfn_va) != 0 ||
        push_u64(stack, &sp, LPR_IMAGE_AT_EXECFN) != 0 ||
        push_u64(stack, &sp, random_va) != 0 ||
        push_u64(stack, &sp, LPR_IMAGE_AT_RANDOM) != 0 ||
        push_u64(stack, &sp, plan->main_entry) != 0 ||
        push_u64(stack, &sp, LPR_IMAGE_AT_ENTRY) != 0 ||
        push_u64(stack, &sp, plan->interpreter_base) != 0 ||
        push_u64(stack, &sp, LPR_IMAGE_AT_BASE) != 0 ||
        push_u64(stack, &sp, 0) != 0 ||
        push_u64(stack, &sp, LPR_IMAGE_AT_SECURE) != 0 ||
        push_u64(stack, &sp, 100) != 0 ||
        push_u64(stack, &sp, LPR_IMAGE_AT_CLKTCK) != 0 ||
        push_u64(stack, &sp, 0) != 0 ||
        push_u64(stack, &sp, LPR_IMAGE_AT_HWCAP) != 0 ||
        push_u64(stack, &sp, 0) != 0 ||
        push_u64(stack, &sp, LPR_IMAGE_AT_EGID) != 0 ||
        push_u64(stack, &sp, 0) != 0 ||
        push_u64(stack, &sp, LPR_IMAGE_AT_GID) != 0 ||
        push_u64(stack, &sp, 0) != 0 ||
        push_u64(stack, &sp, LPR_IMAGE_AT_EUID) != 0 ||
        push_u64(stack, &sp, 0) != 0 ||
        push_u64(stack, &sp, LPR_IMAGE_AT_UID) != 0 ||
        push_u64(stack, &sp, LPR_IMAGE_PAGE_SIZE) != 0 ||
        push_u64(stack, &sp, LPR_IMAGE_AT_PAGESZ) != 0 ||
        push_u64(stack, &sp, plan->phnum) != 0 ||
        push_u64(stack, &sp, LPR_IMAGE_AT_PHNUM) != 0 ||
        push_u64(stack, &sp, plan->phent) != 0 ||
        push_u64(stack, &sp, LPR_IMAGE_AT_PHENT) != 0 ||
        push_u64(stack, &sp, plan->phdr_va) != 0 ||
        push_u64(stack, &sp, LPR_IMAGE_AT_PHDR) != 0)
    {
        (void)pacha_munmap(stack, initial_bytes);
        (void)pacha_fd_close(stack_fd);
        return -12;
    }
    if (push_u64(stack, &sp, 0) != 0) {
        (void)pacha_munmap(stack, initial_bytes);
        (void)pacha_fd_close(stack_fd);
        return -12;
    }
    for (uint64_t i = envc; i > 0; --i) {
        if (push_u64(stack, &sp, envp_va[i - 1u]) != 0) {
            (void)pacha_munmap(stack, initial_bytes);
            (void)pacha_fd_close(stack_fd);
            return -12;
        }
    }
    if (push_u64(stack, &sp, 0) != 0) {
        (void)pacha_munmap(stack, initial_bytes);
        (void)pacha_fd_close(stack_fd);
        return -12;
    }
    for (uint64_t i = argc; i > 0; --i) {
        if (push_u64(stack, &sp, argv_va[i - 1u]) != 0) {
            (void)pacha_munmap(stack, initial_bytes);
            (void)pacha_fd_close(stack_fd);
            return -12;
        }
    }
    if (push_u64(stack, &sp, argc) != 0) {
        (void)pacha_munmap(stack, initial_bytes);
        (void)pacha_fd_close(stack_fd);
        return -12;
    }
    lpr_exec_metric("start_stack_build", stage_start, lpr_exec_now_ns());
    lpr_exec_metric_cycles("start_stack_build", stage_start_cycles, lpr_exec_now_cycles());

    stage_start = lpr_exec_now_ns();
    stage_start_cycles = lpr_exec_now_cycles();
    (void)pacha_munmap(stack, initial_bytes);
    (void)pacha_fd_close(stack_fd);
    lpr_exec_metric("start_stack_unmap", stage_start, lpr_exec_now_ns());
    lpr_exec_metric_cycles("start_stack_unmap", stage_start_cycles, lpr_exec_now_cycles());

    const uint64_t thread_rights =
        PACHA_FD_RIGHT_INSPECT |
        PACHA_FD_RIGHT_TRANSFER |
        PACHA_FD_RIGHT_CLOSE |
        PACHA_FD_RIGHT_WAIT |
        PACHA_FD_RIGHT_KILL |
        PACHA_FD_RIGHT_START |
        PACHA_FD_RIGHT_SET_CONTEXT;
    stage_start = lpr_exec_now_ns();
    stage_start_cycles = lpr_exec_now_cycles();
    const pacha_fd_t thread_fd = pacha_thread_create(
        plan->process_fd,
        plan->runtime_entry,
        stack_base + sp,
        LPR_IMAGE_INITIAL_THREAD_ARG0,
        LPR_IMAGE_INITIAL_THREAD_ARG1,
        thread_rights);
    lpr_exec_metric("start_thread_create", stage_start, lpr_exec_now_ns());
    lpr_exec_metric_cycles("start_thread_create", stage_start_cycles, lpr_exec_now_cycles());
    if (thread_fd < 16) {
        return -12;
    }
    if (plan->initial_pkru != 0) {
        /* Set before START (and before EXEC_FROM installs the thread): a new
         * thread otherwise begins with every key open, and its first
         * instruction is guest code. */
        struct pacha_thread_context context;
        int context_status = pacha_thread_get_context(thread_fd, &context);
        if (context_status == 0) {
            context.pkru = plan->initial_pkru;
            context_status = pacha_thread_set_context(thread_fd, &context);
        }
        if (context_status != 0) {
            (void)pacha_fd_close(thread_fd);
            return context_status;
        }
    }
    stage_start = lpr_exec_now_ns();
    stage_start_cycles = lpr_exec_now_cycles();
    if (start_thread) {
        const int start_status = pacha_thread_start(thread_fd);
        lpr_exec_metric("start_thread_start", stage_start, lpr_exec_now_ns());
        lpr_exec_metric_cycles("start_thread_start", stage_start_cycles, lpr_exec_now_cycles());
        if (start_status != 0) {
            (void)pacha_fd_close(thread_fd);
            return -5;
        }
    }
    plan->thread_fd = thread_fd;
    return 0;
}

void lpr_exec_discard_process_fd(pacha_fd_t process_fd)
{
    if (process_fd >= 16) {
        (void)pacha_syscall2(
            PACHA_PROCESS_SYSCALL_KILL,
            (uint64_t)(uint32_t)process_fd,
            1);
        (void)pacha_fd_close(process_fd);
    }
}

int lpr_exec_start_plan(lpr_exec_plan_t *plan,
    const filed_exec_path_t *request, pacha_fd_t bootstrap_fd, int start_thread)
{
    if (!request || request->argc > SIZE_MAX / sizeof(uint64_t) - 1 ||
        request->envc > SIZE_MAX / sizeof(uint64_t)) return -7;
    size_t argc = request->argc ? (size_t)request->argc : 1;
    size_t envc = (size_t)request->envc;
    if (argc > SIZE_MAX / sizeof(uint64_t) - envc) return -7;
    uint64_t *vectors = calloc(argc + envc, sizeof(*vectors));
    if (!vectors) return -12;
    int status = lpr_exec_start_plan_impl(plan,request,bootstrap_fd,start_thread,
                                vectors,vectors+argc);
    free(vectors);
    return status;
}
