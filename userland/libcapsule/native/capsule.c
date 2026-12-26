#include <pacha/capsule.h>
#include <pachaos/start.h>
#include "start.h"

static int validate_grant(const struct capsule_spec *spec, size_t index,
                          int source, unsigned dest)
{
    if (source < 0 || dest == PACHA_LIBC_SELF || dest >= INT32_MAX)
        return PACHA_INVALID;
    for (size_t i = 0; i < index; ++i)
        if (spec->files[i].dest == dest) return PACHA_BUSY;
    return 0;
}

int capsule_grant(struct capsule_spec *spec, int source, unsigned dest, uint64_t rights)
{
    if (!spec) return PACHA_INVALID;
    if (spec->count >= PACHA_BATCH - 1) return PACHA_LIMIT;
    int error = validate_grant(spec, spec->count, source, dest);
    if (error) return error;
    spec->files[spec->count++] = (struct pacha_initial_fd){source, dest, rights};
    return 0;
}

static int factory_of(const struct capsule_spec *spec)
{
    return spec->placement ? spec->placement->factory : PACHA_NO_FD;
}

static int create_task(const struct capsule_spec *spec)
{
    if (spec->count >= PACHA_BATCH) return PACHA_LIMIT;
    /* specは公開構造体なので、補助関数を通さずに構築された場合も検査する。 */
    struct pacha_initial_fd files[PACHA_BATCH];
    for (size_t i = 0; i < spec->count; ++i) {
        struct pacha_initial_fd entry = spec->files[i];
        int error = validate_grant(spec, i, entry.source, entry.dest);
        if (error) return error;
        files[i] = entry;
    }
    uint64_t self = PACHA_R_MAP | spec->self_rights;
    uint64_t transfer = spec->transfer_task ? PACHA_R_TRANSFER : 0;
    files[spec->count] = (struct pacha_initial_fd){PACHA_NO_FD, PACHA_LIBC_SELF, self};
    struct pacha_new_task task = {
        .job = spec->placement ? spec->placement->job : PACHA_NO_FD,
        .create = {factory_of(spec), 0, self | transfer | PACHA_R_SPAWN | PACHA_R_CONTROL |
                                    PACHA_R_WAIT | PACHA_R_INSPECT},
        .initial = {(uintptr_t)files, spec->count + 1},
    };
    return pacha_sys_task_create(PACHA_LIBC_SELF, task);
}

static int start_thread(int task, int factory, const struct pacha_context *context,
                        unsigned cpu, unsigned words, unsigned inherit)
{
    uint64_t mask[PACHA_BATCH] = {0};
    if (inherit) {
        for (unsigned i = 0; i < words; ++i) mask[i] = UINT64_MAX;
    } else mask[cpu / 64] = UINT64_C(1) << (cpu % 64);
    struct pacha_new_thread thread = {
        .create = {factory, 0, PACHA_R_START},
        .entry = context->rip, .stack = context->rsp,
        .affinity = {(uintptr_t)mask, words},
    };
    int fd = pacha_sys_thread_create(task, thread);
    if (fd < 0) return fd;
    int error = pacha_sys_thread_start(fd);
    pacha_sys_fd_close(fd);
    return error;
}

int capsule_task_spawn(const struct capsule_spec *spec, struct capsule_task *child)
{
    if (!spec || !child || !spec->elf || !spec->name || !spec->name[0])
        return PACHA_INVALID;
    if (spec->blob_count && !spec->blobs) return PACHA_INVALID;
    if (child->task != PACHA_NO_FD) return PACHA_BUSY;
    struct pacha_system_info system;
    int error = pacha_sys_system_info(&system);
    if (error) return error;
    if (spec->cpu >= system.cpus) return PACHA_INVALID;
    if (system.cpus > PACHA_BATCH * 64) return PACHA_LIMIT;

    struct capsule_image_cache *cache = spec->image_cache;
    if (cache) {
        if (!cache->elf) {
            cache->elf = spec->elf;
            cache->size = spec->size;
            cache->factory = factory_of(spec);
            for (size_t i = 0; i < sizeof cache->readonly / sizeof *cache->readonly; ++i)
                cache->readonly[i] = PACHA_NO_FD;
        }
        if (cache->elf != spec->elf || cache->size != spec->size || cache->factory != factory_of(spec))
            return PACHA_INVALID;
    }

    int task = create_task(spec);
    if (task < 0) return task;
    struct pacha_context context;
    error = load_static_at(PACHA_LIBC_SELF, task, factory_of(spec), spec->name, spec->elf, spec->size,
                           spec->load_bias, spec->file_port, &context, cache ? cache->readonly : 0,
                           cache ? sizeof cache->readonly / sizeof *cache->readonly : 0);
    for (size_t i = 0; !error && i < spec->blob_count; ++i) {
        const struct capsule_blob *blob = &spec->blobs[i];
        error = load_readonly(PACHA_LIBC_SELF, task, factory_of(spec), blob->address, blob->data, blob->size);
    }
    if (!error) error = start_thread(task, factory_of(spec), &context, spec->cpu, (system.cpus + 63) / 64, spec->inherit_affinity);
    if (error) {
        /* 最初のスレッドを開始するまでは監督FDを外部に公開しない。 */
        pacha_sys_fd_close(task);
        return error;
    }
    child->task = task;
    return 0;
}

int capsule_task_inspect(const struct capsule_task *child, struct pacha_task_info *info)
{
    if (!child || !info) return PACHA_INVALID;
    return pacha_sys_task_inspect(child->task, info);
}

int capsule_task_terminate(const struct capsule_task *child, int reason)
{
    if (!child) return PACHA_INVALID;
    struct pacha_control terminate = {PACHA_TERMINATE, reason};
    return pacha_sys_task_control(child->task, terminate);
}

int capsule_task_wait(const struct capsule_task *child, uint64_t deadline, int *result)
{
    if (!child || !result) return PACHA_INVALID;
    _Alignas(8) struct pacha_watch watch = {child->task, PACHA_EXITED};
    struct pacha_once wait = {{(uintptr_t)&watch, 1}, deadline};
    int64_t status = pacha_sys_wait_once(wait);
    if (status < 0) return status;
    struct pacha_task_info info;
    int error = capsule_task_inspect(child, &info);
    if (error) return error;
    if (info.state != PACHA_FINISHED) return PACHA_AGAIN;
    *result = info.result;
    return 0;
}

int capsule_task_close(struct capsule_task *child)
{
    if (!child) return PACHA_INVALID;
    if (child->task == PACHA_NO_FD) return 0;
    int error = pacha_sys_fd_close(child->task);
    if (!error) child->task = PACHA_NO_FD;
    return error;
}
