#include "filed/exec_linux_lpr.h"
#include "internal.h"
#include "runtime_variant.h"
#include "filed/exec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "pacha/ipc.h"
#include "pacha/trace.h"

#ifndef FILED_LPR_TRACE
#define FILED_LPR_TRACE 0
#endif
#ifndef FILED_LPR_TRACE_BASES
#define FILED_LPR_TRACE_BASES 0
#endif

// /lib/ld-musl-x86_64.so.1はPachaOS Native muslなため/linuxへ.
static const char *lpr_exec_interpreter_namespace_path(const char *interp_path)
{
    if (strcmp(interp_path, "/lib/ld-musl-x86_64.so.1") == 0) {
        return "/lib/linux/ld-musl-x86_64.so.1";
    }
    return interp_path;
}

static int lpr_exec_read_runtime_image(filed_runtime_t *runtime,
                                       lpr_exec_runtime_choice_t *choice,
                                       lpr_exec_image_t *image,
                                       uint64_t *entry)
{
    int status = lpr_exec_read_absolute_image(runtime, choice->path, image);
    if (!status)
        status = lpr_exec_apply_runtime_note(image, choice);
    if (!status)
        status = lpr_exec_image_find_symbol(image, LPR_IMAGE_SYSCALL_ENTRY_SYMBOL, entry);
    if (!status && !*entry)
        status = -8;
    if (status) {
        free(image->bytes);
        memset(image, 0, sizeof(*image));
    }
    return status;
}

static int lpr_exec_read_interpreter(filed_runtime_t *runtime,
                                     const char *path,
                                     lpr_exec_file_t *file,
                                     lpr_exec_meta_t *meta)
{
    int status = lpr_exec_open_absolute_file(runtime, path, file);
    if (!status)
        status = lpr_exec_read_meta(runtime, file, meta);
    if (status)
        lpr_exec_close_file(runtime, file);
    return status;
}

typedef enum lpr_exec_stage_metric_id {
    LPR_EXEC_STAGE_PREPARE_INHERIT_FDS,
    LPR_EXEC_STAGE_INIT_MAIN_FILE,
    LPR_EXEC_STAGE_READ_MAIN_META,
    LPR_EXEC_STAGE_GET_INTERP,
    LPR_EXEC_STAGE_GET_LPR_RUNTIME,
    LPR_EXEC_STAGE_PROCESS_CREATE,
    LPR_EXEC_STAGE_LOAD_LPR_RUNTIME,
    LPR_EXEC_STAGE_INSTALL_LOW_LAYOUT,
    LPR_EXEC_STAGE_LOAD_MAIN,
    LPR_EXEC_STAGE_OPEN_INTERPRETER,
    LPR_EXEC_STAGE_READ_INTERPRETER_META,
    LPR_EXEC_STAGE_LOAD_INTERPRETER,
    LPR_EXEC_STAGE_COMMIT_FILE_MAPS,
    LPR_EXEC_STAGE_LOAD_PLAN,
    LPR_EXEC_STAGE_START_PLAN,
    LPR_EXEC_STAGE_START_STACK_VMO,
    LPR_EXEC_STAGE_START_STACK_MMAP,
    LPR_EXEC_STAGE_START_STACK_MAP_CHILD,
    LPR_EXEC_STAGE_START_STACK_BUILD,
    LPR_EXEC_STAGE_START_STACK_UNMAP,
    LPR_EXEC_STAGE_START_THREAD_CREATE,
    LPR_EXEC_STAGE_START_THREAD_START,
    LPR_EXEC_STAGE_TOTAL_BEFORE_REPLY,
#if defined(FILED_EXEC_STAGE_REPORT) && FILED_EXEC_STAGE_REPORT
    LPR_EXEC_STAGE_PATCH_TEXT,
    LPR_EXEC_STAGE_COPY_ZERO,
#endif
    LPR_EXEC_STAGE_MAX,
} lpr_exec_stage_metric_id_t;

typedef struct lpr_exec_stage_metric {
    const char *name;
    uint64_t count;
    uint64_t total_ns;
    uint64_t max_ns;
    uint64_t total_cycles;
    uint64_t max_cycles;
} lpr_exec_stage_metric_t;

typedef struct lpr_exec_one_metric {
    char path[LPR_EXEC_MAX_INTERP_BYTES];
    uint64_t total_before_reply_cycles;
    uint64_t prepare_inherit_cycles;
    uint64_t init_main_file_cycles;
    uint64_t read_main_meta_cycles;
    uint64_t load_plan_cycles;
    uint64_t start_plan_cycles;
} lpr_exec_one_metric_t;

enum {
    LPR_EXEC_ONE_METRIC_SLOTS = 64,
};

static lpr_exec_stage_metric_t lpr_exec_stage_metrics[LPR_EXEC_STAGE_MAX] = {
    [LPR_EXEC_STAGE_PREPARE_INHERIT_FDS] = {.name = "prepare_inherit_fds"},
    [LPR_EXEC_STAGE_INIT_MAIN_FILE] = {.name = "init_main_file"},
    [LPR_EXEC_STAGE_READ_MAIN_META] = {.name = "read_main_meta"},
    [LPR_EXEC_STAGE_GET_INTERP] = {.name = "get_interp"},
    [LPR_EXEC_STAGE_GET_LPR_RUNTIME] = {.name = "get_lpr_runtime"},
    [LPR_EXEC_STAGE_PROCESS_CREATE] = {.name = "process_create"},
    [LPR_EXEC_STAGE_LOAD_LPR_RUNTIME] = {.name = "load_lpr_runtime"},
    [LPR_EXEC_STAGE_INSTALL_LOW_LAYOUT] = {.name = "install_low_layout"},
    [LPR_EXEC_STAGE_LOAD_MAIN] = {.name = "load_main"},
    [LPR_EXEC_STAGE_OPEN_INTERPRETER] = {.name = "open_interpreter"},
    [LPR_EXEC_STAGE_READ_INTERPRETER_META] = {.name = "read_interpreter_meta"},
    [LPR_EXEC_STAGE_LOAD_INTERPRETER] = {.name = "load_interpreter"},
    [LPR_EXEC_STAGE_COMMIT_FILE_MAPS] = {.name = "commit_file_maps"},
    [LPR_EXEC_STAGE_LOAD_PLAN] = {.name = "load_plan"},
    [LPR_EXEC_STAGE_START_PLAN] = {.name = "start_plan"},
    [LPR_EXEC_STAGE_START_STACK_VMO] = {.name = "start_stack_vmo"},
    [LPR_EXEC_STAGE_START_STACK_MMAP] = {.name = "start_stack_mmap"},
    [LPR_EXEC_STAGE_START_STACK_MAP_CHILD] = {.name = "start_stack_map_child"},
    [LPR_EXEC_STAGE_START_STACK_BUILD] = {.name = "start_stack_build"},
    [LPR_EXEC_STAGE_START_STACK_UNMAP] = {.name = "start_stack_unmap"},
    [LPR_EXEC_STAGE_START_THREAD_CREATE] = {.name = "start_thread_create"},
    [LPR_EXEC_STAGE_START_THREAD_START] = {.name = "start_thread_start"},
    [LPR_EXEC_STAGE_TOTAL_BEFORE_REPLY] = {.name = "total_before_reply"},
#if defined(FILED_EXEC_STAGE_REPORT) && FILED_EXEC_STAGE_REPORT
    [LPR_EXEC_STAGE_PATCH_TEXT] = {.name = "patch_text"},
    [LPR_EXEC_STAGE_COPY_ZERO] = {.name = "copy_zero"},
#endif
};
static lpr_exec_one_metric_t lpr_exec_one_metrics[LPR_EXEC_ONE_METRIC_SLOTS];
static uint64_t lpr_exec_one_metric_count;

uint64_t lpr_exec_now_ns(void)
{
    struct timespec ts;
    memset(&ts, 0, sizeof(ts));
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0 || ts.tv_sec < 0 || ts.tv_nsec < 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

uint64_t lpr_exec_now_cycles(void)
{
    uint32_t lo = 0;
    uint32_t hi = 0;
    __asm__ __volatile__("lfence; rdtsc" : "=a"(lo), "=d"(hi)::"memory");
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static int lpr_exec_stage_metric_index(const char *label)
{
    if (label == NULL) {
        return -1;
    }
    for (int i = 0; i < LPR_EXEC_STAGE_MAX; ++i) {
        if (lpr_exec_stage_metrics[i].name != NULL &&
            strcmp(lpr_exec_stage_metrics[i].name, label) == 0) {
            return i;
        }
    }
    return -1;
}

void lpr_exec_metric(const char *label, uint64_t start_ns, uint64_t end_ns)
{
    if (label == NULL || start_ns == 0 || end_ns < start_ns) {
        return;
    }
    const uint64_t elapsed_ns = end_ns - start_ns;
    const int index = lpr_exec_stage_metric_index(label);
    if (index < 0) {
        return;
    }
    lpr_exec_stage_metric_t *metric = &lpr_exec_stage_metrics[index];
    metric->count++;
    metric->total_ns += elapsed_ns;
    if (elapsed_ns > metric->max_ns) {
        metric->max_ns = elapsed_ns;
    }
}

void lpr_exec_metric_cycles(const char *label, uint64_t start_cycles, uint64_t end_cycles)
{
    if (label == NULL || start_cycles == 0 || end_cycles < start_cycles) {
        return;
    }
    const int index = lpr_exec_stage_metric_index(label);
    if (index < 0) {
        return;
    }
    const uint64_t elapsed_cycles = end_cycles - start_cycles;
    lpr_exec_stage_metric_t *metric = &lpr_exec_stage_metrics[index];
    metric->total_cycles += elapsed_cycles;
    if (elapsed_cycles > metric->max_cycles) {
        metric->max_cycles = elapsed_cycles;
    }
}

static uint64_t lpr_exec_metric_span(const char *label,
                                     uint64_t start_ns,
                                     uint64_t end_ns,
                                     uint64_t start_cycles,
                                     uint64_t end_cycles)
{
    lpr_exec_metric(label, start_ns, end_ns);
    lpr_exec_metric_cycles(label, start_cycles, end_cycles);
    if (start_cycles == 0 || end_cycles < start_cycles) {
        return 0;
    }
    return end_cycles - start_cycles;
}

#define LPR_EXEC_STAGE_BEGIN(ns_var, cycles_var)                                                   \
    do {                                                                                           \
        (ns_var) = lpr_exec_now_ns();                                                              \
        (cycles_var) = lpr_exec_now_cycles();                                                      \
    } while (0)

#define LPR_EXEC_STAGE_RECORD(label, ns_var, cycles_var)                                           \
    do {                                                                                           \
        const uint64_t lpr_exec_stage_end_ns__ = lpr_exec_now_ns();                                \
        const uint64_t lpr_exec_stage_end_cycles__ = lpr_exec_now_cycles();                        \
        (void)lpr_exec_metric_span((label),                                                        \
                                   (ns_var),                                                       \
                                   lpr_exec_stage_end_ns__,                                        \
                                   (cycles_var),                                                   \
                                   lpr_exec_stage_end_cycles__);                                   \
    } while (0)

#define LPR_EXEC_STAGE_RECORD_TO(label, ns_var, cycles_var, out_cycles)                            \
    do {                                                                                           \
        const uint64_t lpr_exec_stage_end_ns__ = lpr_exec_now_ns();                                \
        const uint64_t lpr_exec_stage_end_cycles__ = lpr_exec_now_cycles();                        \
        (out_cycles) = lpr_exec_metric_span((label),                                               \
                                            (ns_var),                                              \
                                            lpr_exec_stage_end_ns__,                               \
                                            (cycles_var),                                          \
                                            lpr_exec_stage_end_cycles__);                          \
    } while (0)

void filed_exec_linux_lpr_dump_metrics(void)
{
    const uint64_t one_count = lpr_exec_one_metric_count < LPR_EXEC_ONE_METRIC_SLOTS
                                   ? lpr_exec_one_metric_count
                                   : LPR_EXEC_ONE_METRIC_SLOTS;
    const uint64_t one_start = lpr_exec_one_metric_count > LPR_EXEC_ONE_METRIC_SLOTS
                                   ? lpr_exec_one_metric_count - LPR_EXEC_ONE_METRIC_SLOTS
                                   : 0;
    for (uint64_t i = 0; i < one_count; ++i) {
        const uint64_t logical = one_start + i;
        const lpr_exec_one_metric_t *metric =
            &lpr_exec_one_metrics[logical % LPR_EXEC_ONE_METRIC_SLOTS];
        pacha_trace6(PACHA_TRACE_COMPONENT_FILED,
                     PACHA_TRACE_EVENT_FILED_EXEC_METRIC,
                     PACHA_TRACE_CLASS_METRIC,
                     logical,
                     pacha_trace_name_id(metric->path),
                     metric->total_before_reply_cycles,
                     metric->prepare_inherit_cycles,
                     metric->init_main_file_cycles,
                     metric->read_main_meta_cycles);
        pacha_trace3(PACHA_TRACE_COMPONENT_FILED,
                     PACHA_TRACE_EVENT_FILED_EXEC_METRIC,
                     PACHA_TRACE_CLASS_METRIC,
                     logical,
                     metric->load_plan_cycles,
                     metric->start_plan_cycles);
    }
    for (int i = 0; i < LPR_EXEC_STAGE_MAX; ++i) {
        const lpr_exec_stage_metric_t *metric = &lpr_exec_stage_metrics[i];
        if (metric->count == 0 || metric->name == NULL) {
            continue;
        }
        pacha_trace6(PACHA_TRACE_COMPONENT_FILED,
                     PACHA_TRACE_EVENT_FILED_EXEC_METRIC,
                     PACHA_TRACE_CLASS_METRIC,
                     pacha_trace_name_id(metric->name),
                     metric->count,
                     metric->total_ns / metric->count,
                     metric->max_ns,
                     metric->count == 0 ? 0 : metric->total_cycles / metric->count,
                     metric->max_cycles);
    }
    lpr_exec_map_dump_metrics();
}

#if defined(FILED_EXEC_STAGE_REPORT) && FILED_EXEC_STAGE_REPORT
int filed_exec_stage_report_store(filed_runtime_t *, const uint8_t *, size_t);
static uint64_t exec_open_cycles;

void filed_exec_linux_lpr_profile_open(uint64_t cycles)
{
    exec_open_cycles = cycles;
}

static void lpr_exec_export_profile(filed_runtime_t *runtime,
                                    const filed_exec_path_t *request,
                                    const uint64_t before[LPR_EXEC_STAGE_MAX])
{
    int enabled = 0;
    for (uint64_t i = 0; i < request->envc; ++i) {
        const char *value = filed_exec_string(request, request->envp[i]);
        if (value && !strcmp(value, "PACHA_FILED_EXEC_PROFILE=1"))
            enabled = 1;
    }
    if (!enabled)
        return;

    /* Only the serialized exec owner uses this diagnostic ring. It contains
     * numeric stage deltas, no argv/env or borrowed file/VMO references. */
    static struct {
        uint64_t sequence, tsc, path, open_cycles, cycles[LPR_EXEC_STAGE_MAX];
    } rows[8];

    static uint64_t count;
    static char text[32768];
    uint64_t logical = count++;
    unsigned slot = logical % 8;
    rows[slot].sequence = logical;
    rows[slot].tsc = lpr_exec_now_cycles();
    rows[slot].path = pacha_trace_name_id(request->path);
    rows[slot].open_cycles = exec_open_cycles;
    for (unsigned i = 0; i < LPR_EXEC_STAGE_MAX; ++i)
        rows[slot].cycles[i] = lpr_exec_stage_metrics[i].total_cycles - before[i];
    size_t used = 0;
    for (uint64_t n = count > 8 ? count - 8 : 0; n < count; ++n) {
        unsigned k = n % 8;
        int bytes = snprintf(text + used,
                             sizeof(text) - used,
                             "EXEC seq=%llu tsc=%llu path_id=%llu open_permissions=%llu\n",
                             (unsigned long long)rows[k].sequence,
                             (unsigned long long)rows[k].tsc,
                             (unsigned long long)rows[k].path,
                             (unsigned long long)rows[k].open_cycles);
        if (bytes < 0 || (size_t)bytes >= sizeof(text) - used)
            return;
        used += bytes;
        for (unsigned i = 0; i < LPR_EXEC_STAGE_MAX; ++i) {
            bytes = snprintf(text + used,
                             sizeof(text) - used,
                             "STAGE %llu %s %llu\n",
                             (unsigned long long)n,
                             lpr_exec_stage_metrics[i].name,
                             (unsigned long long)rows[k].cycles[i]);
            if (bytes < 0 || (size_t)bytes >= sizeof(text) - used)
                return;
            used += bytes;
        }
    }
    /* Explicit diagnostic only: export is outside the recorded exec stages.
     * A report failure never changes the caller's exec result. Normal builds
     * perform no report I/O and are used for before/after performance. */
    (void)filed_exec_stage_report_store(runtime, (const uint8_t *)text, used);
}
#endif

static void lpr_exec_record_one_metric(const filed_exec_path_t *request,
                                       uint64_t total_before_reply_cycles,
                                       uint64_t prepare_inherit_cycles,
                                       uint64_t init_main_file_cycles,
                                       uint64_t read_main_meta_cycles,
                                       uint64_t load_plan_cycles,
                                       uint64_t start_plan_cycles)
{
    lpr_exec_one_metric_t *metric =
        &lpr_exec_one_metrics[lpr_exec_one_metric_count % LPR_EXEC_ONE_METRIC_SLOTS];
    memset(metric, 0, sizeof(*metric));
    if (request != NULL) {
        snprintf(metric->path, sizeof(metric->path), "%s", request->path);
    }
    metric->total_before_reply_cycles = total_before_reply_cycles;
    metric->prepare_inherit_cycles = prepare_inherit_cycles;
    metric->init_main_file_cycles = init_main_file_cycles;
    metric->read_main_meta_cycles = read_main_meta_cycles;
    metric->load_plan_cycles = load_plan_cycles;
    metric->start_plan_cycles = start_plan_cycles;
    lpr_exec_one_metric_count++;
}

static int load_plan(filed_runtime_t *runtime,
                     const filed_exec_path_t *request,
                     const lpr_exec_file_t *main_file,
                     const lpr_exec_meta_t *main_meta,
                     const struct pacha_process_fd_grant *grants,
                     uint64_t grant_count,
                     lpr_exec_plan_t *plan)
{
    lpr_exec_image_t owned_image = {0};
    const lpr_exec_image_t *lpr_image = &owned_image;
    lpr_exec_file_t owned_file = {0};
    const lpr_exec_file_t *interp_file = &owned_file;
    lpr_exec_meta_t owned_meta = {0};
    const lpr_exec_meta_t *interp_meta = &owned_meta;
    lpr_exec_loaded_t lpr_loaded;
    lpr_exec_loaded_t main_loaded;
    lpr_exec_loaded_t interp_loaded;
    lpr_exec_pending_map_batch_t file_map_batch;
    char interp_path[LPR_EXEC_MAX_INTERP_BYTES];
    uint64_t syscall_entry_offset = 0;

    if (runtime == NULL || main_file == NULL || main_meta == NULL || plan == NULL) {
        return -22;
    }
    memset(plan, 0, sizeof(*plan));
    lpr_exec_pending_map_batch_init(&file_map_batch);
    plan->process_fd = -1;
    plan->thread_fd = -1;

    uint64_t stage_start = 0;
    uint64_t stage_start_cycles = 0;
    LPR_EXEC_STAGE_BEGIN(stage_start, stage_start_cycles);
    int status = lpr_exec_meta_get_interp_path(
        runtime, main_file, main_meta, interp_path, sizeof(interp_path));
    LPR_EXEC_STAGE_RECORD("get_interp", stage_start, stage_start_cycles);
    if (status != 0) {
        goto cleanup;
    }
    LPR_EXEC_STAGE_BEGIN(stage_start, stage_start_cycles);
    lpr_exec_runtime_choice_t choice;
    status = lpr_exec_choose_runtime(runtime, request, &choice);
    if (status == 0) {
        status = lpr_exec_read_runtime_image(runtime, &choice, &owned_image, &syscall_entry_offset);
    }
    LPR_EXEC_STAGE_RECORD("get_lpr_runtime", stage_start, stage_start_cycles);
    if (status != 0) {
        fprintf(stderr,
                "[filed] linux-lpr: runtime unusable path=%s status=%d\n",
                choice.path[0] ? choice.path : "(none)",
                status);
        goto cleanup;
    }

    if (interp_path[0]) {
        const char *path = lpr_exec_interpreter_namespace_path(interp_path);
        LPR_EXEC_STAGE_BEGIN(stage_start, stage_start_cycles);
        status = lpr_exec_read_interpreter(runtime, path, &owned_file, &owned_meta);
        LPR_EXEC_STAGE_RECORD("open_interpreter", stage_start, stage_start_cycles);
        if (status) {
            fprintf(stderr,
                    "[filed] linux-lpr: interpreter missing path=%s load_path=%s status=%d\n",
                    interp_path,
                    path,
                    status);
            goto cleanup;
        }
    }

    status = lpr_exec_validate_elf(lpr_image);
    if (status)
        goto cleanup;
    const unsigned char *lpr_header = lpr_image->bytes;
    const lpr_exec_layout_image_t lpr_layout = {
        .phdrs = lpr_header + lpr_exec_rd64(lpr_header + 32),
        .size = lpr_image->size,
        .type = lpr_exec_rd16(lpr_header + 16),
        .phent = lpr_exec_rd16(lpr_header + 54),
        .phnum = lpr_exec_rd16(lpr_header + 56),
    };
    const lpr_exec_layout_image_t main_layout = {
        .phdrs = main_meta->phdrs,
        .size = main_file->size,
        .type = main_meta->type,
        .phent = main_meta->phent,
        .phnum = main_meta->phnum,
    };
    const lpr_exec_layout_image_t interp_layout = {
        .phdrs = interp_meta->phdrs,
        .size = interp_file->size,
        .type = interp_meta->type,
        .phent = interp_meta->phent,
        .phnum = interp_meta->phnum,
    };
    uint64_t stack_entropy;
    if (pacha_getrandom(&stack_entropy, sizeof(stack_entropy), 0) != sizeof(stack_entropy)) {
        status = -5;
        goto cleanup;
    }
    lpr_exec_layout_t layout;
    status = lpr_exec_choose_layout(&main_layout,
                                    interp_path[0] ? &interp_layout : NULL,
                                    &lpr_layout,
                                    choice.gated,
                                    stack_entropy,
                                    &layout);
    if (status) {
        fprintf(stderr, "[filed] linux-lpr: load plan stage=place_images status=%d\n", status);
        goto cleanup;
    }
    plan->stack_base = layout.stack_base;

    const uint64_t process_rights =
        PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_CLOSE |
        PACHA_FD_RIGHT_WAIT | PACHA_FD_RIGHT_POLL | PACHA_FD_RIGHT_KILL | PACHA_FD_RIGHT_SPAWN |
        PACHA_FD_RIGHT_MAP_INTO | PACHA_FD_RIGHT_SET_CONTEXT;
    LPR_EXEC_STAGE_BEGIN(stage_start, stage_start_cycles);
    /* Without PKE the kernel refuses a gated create: an isolated variant
     * never silently degrades into an unisolated process. */
    const pacha_fd_t process_fd = pacha_process_create(
        process_rights, 0, grants, grant_count, choice.gated ? &choice.gate : NULL);
    LPR_EXEC_STAGE_RECORD("process_create", stage_start, stage_start_cycles);
    if (process_fd < 16) {
        fprintf(
            stderr, "[filed] linux-lpr: load plan stage=process_create result=%ld\n", process_fd);
        status = -12;
        goto cleanup;
    }
    plan->process_fd = process_fd;
    plan->pkru_gate_word =
        choice.gated ? (uint64_t)choice.gate.mask | ((uint64_t)choice.gate.value << 32) : 0;
    /* The gate admits SYSCALL only with the key fully open; the guest runs
     * with both of its bits (AD, WD) set, i.e. PKRU == mask. */
    plan->initial_pkru = choice.gated ? choice.gate.mask : 0;

    const struct {
        const lpr_exec_file_t *file;
        const lpr_exec_meta_t *meta;
        uint64_t bias;
        lpr_exec_loaded_t *loaded;
        const char *stage;
    } images[] = {
        {main_file, main_meta, layout.main_bias, &main_loaded, "load_main"},
        {interp_file, interp_meta, layout.interp_bias, &interp_loaded, "load_interpreter"},
    };

    const size_t image_count = interp_path[0] ? 2 : 1;
    /* Stage and map fixed images first. No guest code runs until the
     * remainder of the established layout has been installed. */
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (size_t i = 0; i < image_count; ++i) {
            if ((images[i].meta->type == LPR_EXEC_ELF_TYPE_DYN) != (pass != 0))
                continue;
            LPR_EXEC_STAGE_BEGIN(stage_start, stage_start_cycles);
            status = lpr_exec_prepare_file_into_map_batch(runtime,
                                                          images[i].file,
                                                          images[i].meta,
                                                          images[i].bias,
                                                          1,
                                                          choice.gated,
                                                          &file_map_batch,
                                                          images[i].loaded);
            LPR_EXEC_STAGE_RECORD(images[i].stage, stage_start, stage_start_cycles);
            if (status) {
                fprintf(stderr,
                        "[filed] linux-lpr: load plan stage=%s status=%d\n",
                        images[i].stage,
                        status);
                goto cleanup;
            }
        }
        LPR_EXEC_STAGE_BEGIN(stage_start, stage_start_cycles);
        status = lpr_exec_pending_map_batch_commit(process_fd, &file_map_batch);
        LPR_EXEC_STAGE_RECORD("commit_file_maps", stage_start, stage_start_cycles);
        if (status) {
            fprintf(
                stderr, "[filed] linux-lpr: load plan stage=commit_file_maps status=%d\n", status);
            goto cleanup;
        }
    }

    LPR_EXEC_STAGE_BEGIN(stage_start, stage_start_cycles);
    status = lpr_exec_load_image_with_low_layout_into_process(
        process_fd, lpr_image, layout.lpr_bias, 0, syscall_entry_offset, choice.pkey, &lpr_loaded);
    if (status == 0 && choice.gated)
        status = lpr_exec_reserve_isolation_layout(process_fd, lpr_loaded.end, choice.pkey);
    LPR_EXEC_STAGE_RECORD("load_lpr_runtime", stage_start, stage_start_cycles);
    if (status) {
        fprintf(stderr, "[filed] linux-lpr: load plan stage=load_lpr_runtime status=%d\n", status);
        goto cleanup;
    }
#if FILED_LPR_TRACE_BASES
    fprintf(stderr,
            "[filed] linux-lpr bases runtime_base=0x%llx runtime_entry=0x%llx main_base=0x%llx "
            "main_entry=0x%llx\n",
            (unsigned long long)lpr_loaded.base,
            (unsigned long long)lpr_loaded.entry,
            (unsigned long long)main_loaded.base,
            (unsigned long long)main_loaded.entry);
    if (image_count == 2) {
        fprintf(stderr,
                "[filed] linux-lpr interp_base=0x%llx interp_entry=0x%llx\n",
                (unsigned long long)interp_loaded.base,
                (unsigned long long)interp_loaded.entry);
    }
#endif
    plan->main_entry = main_loaded.entry;
    plan->runtime_entry = image_count == 2 ? interp_loaded.entry : main_loaded.entry;
    plan->interpreter_base = image_count == 2 ? interp_loaded.base : 0;
    plan->phdr_va = main_loaded.phdr_va;
    plan->phent = main_loaded.phent;
    plan->phnum = main_loaded.phnum;

    status = 0;
cleanup:
    lpr_exec_pending_map_batch_discard(&file_map_batch);
    if (status)
        lpr_exec_discard_process_fd(plan->process_fd);
    free(owned_image.bytes);
    lpr_exec_free_meta(&owned_meta);
    lpr_exec_close_file(runtime, &owned_file);
    return status;
}

typedef struct lpr_exec_script_file_context {
    filed_runtime_t *runtime;
    uint64_t dir_handle;
    lpr_exec_file_t *file;
    int owns_file;
} lpr_exec_script_file_context_t;

static int lpr_exec_read_script_prefix(filed_runtime_t *runtime,
                                       const lpr_exec_file_t *file,
                                       unsigned char *out_prefix,
                                       size_t prefix_capacity,
                                       size_t *out_prefix_length)
{
    if (runtime == NULL || file == NULL || out_prefix == NULL ||
        prefix_capacity < LPR_EXEC_SCRIPT_PREFIX_BYTES || out_prefix_length == NULL) {
        return -22;
    }
    const uint64_t length =
        file->size < LPR_EXEC_SCRIPT_PREFIX_BYTES ? file->size : LPR_EXEC_SCRIPT_PREFIX_BYTES;
    memset(out_prefix, 0, prefix_capacity);
    *out_prefix_length = (size_t)length;
    if (length == 0) {
        return 0;
    }
    return lpr_exec_read_file_range(runtime, file, 0, out_prefix, length);
}

static int lpr_exec_open_script_prefix(void *context_raw,
                                       const char *path,
                                       unsigned char *out_prefix,
                                       size_t prefix_capacity,
                                       size_t *out_prefix_length)
{
    lpr_exec_script_file_context_t *context = context_raw;
    if (context == NULL || context->runtime == NULL || context->file == NULL) {
        return -22;
    }
    lpr_exec_file_t next_file;
    memset(&next_file, 0, sizeof(next_file));
    int status = lpr_exec_open_file_at(context->runtime, context->dir_handle, path, &next_file);
    if (status != 0) {
        return status;
    }
    status = lpr_exec_read_script_prefix(
        context->runtime, &next_file, out_prefix, prefix_capacity, out_prefix_length);
    if (status != 0) {
        lpr_exec_close_file(context->runtime, &next_file);
        return status;
    }
    if (context->owns_file) {
        lpr_exec_close_file(context->runtime, context->file);
    }
    *context->file = next_file;
    context->owns_file = 1;
    return 0;
}

static int filed_exec_linux_lpr_handle_mode(struct filed_runtime *runtime,
                                            filed_handle_id_t handle_id,
                                            const filed_exec_path_t *request,
                                            const pacha_fd_t *inherit_fds,
                                            uint64_t inherit_fd_count,
                                            pacha_fd_t bootstrap_fd,
                                            int start_thread,
                                            pacha_fd_t *out_process_fd,
                                            pacha_fd_t *out_thread_fd,
                                            uint64_t *out_pkru_gate_word)
{
    lpr_exec_file_t file;
    lpr_exec_meta_t meta;
    lpr_exec_plan_t plan;
    filed_exec_path_t resolved_request;
    lpr_exec_script_file_context_t script_context;
    unsigned char script_prefix[LPR_EXEC_SCRIPT_PREFIX_BYTES];
    char executable_path[LPR_EXEC_MAX_INTERP_BYTES];
    struct pacha_process_fd_grant prepared[PACHA_PROCESS_CREATE_MAX_GRANTS];
    uint64_t prepared_count = 0;
#if defined(FILED_EXEC_STAGE_REPORT) && FILED_EXEC_STAGE_REPORT
    uint64_t mc3_before[LPR_EXEC_STAGE_MAX];
    for (unsigned i = 0; i < LPR_EXEC_STAGE_MAX; ++i)
        mc3_before[i] = lpr_exec_stage_metrics[i].total_cycles;
#endif
    size_t script_prefix_length = 0;
#if defined(FILED_GUI_PROFILE) && FILED_GUI_PROFILE
    uint64_t gui_stage_before[LPR_EXEC_STAGE_MAX];
    for (unsigned i = 0; i < LPR_EXEC_STAGE_MAX; ++i)
        gui_stage_before[i] = lpr_exec_stage_metrics[i].total_cycles;
#endif

    if (out_process_fd != NULL)
        *out_process_fd = -1;
    if (out_thread_fd != NULL)
        *out_thread_fd = -1;
    if (runtime == NULL || request == NULL || out_process_fd == NULL || out_thread_fd == NULL) {
        return -22;
    }
    memset(&file, 0, sizeof(file));
    memset(&meta, 0, sizeof(meta));
    memset(&plan, 0, sizeof(plan));
    resolved_request = *request;
    resolved_request.allocation = NULL;
    memset(&script_context, 0, sizeof(script_context));
    memset(script_prefix, 0, sizeof(script_prefix));
    memset(executable_path, 0, sizeof(executable_path));
    memset(prepared, 0, sizeof(prepared));
    plan.process_fd = -1;
    plan.thread_fd = -1;

#if FILED_LPR_TRACE
    memset(&lpr_exec_trace_sample, 0, sizeof(lpr_exec_trace_sample));
#endif
    uint64_t total_start = lpr_exec_now_ns();
    uint64_t total_start_cycles = lpr_exec_now_cycles();
    uint64_t stage_start = total_start;
    uint64_t stage_start_cycles = total_start_cycles;
    uint64_t prepare_inherit_cycles = 0;
    uint64_t init_main_file_cycles = 0;
    uint64_t read_main_meta_cycles = 0;
    uint64_t load_plan_cycles = 0;
    uint64_t start_plan_cycles = 0;
    uint64_t total_before_reply_cycles = 0;
    int status = filed_exec_build_grants(
        runtime, request, inherit_fds, inherit_fd_count, bootstrap_fd, prepared, &prepared_count);
    LPR_EXEC_STAGE_RECORD_TO(
        "prepare_inherit_fds", stage_start, stage_start_cycles, prepare_inherit_cycles);
    if (status != 0) {
        filed_exec_payload_destroy(&resolved_request);
        return status;
    }
    LPR_EXEC_STAGE_BEGIN(stage_start, stage_start_cycles);
    status = lpr_exec_init_file_from_handle(runtime, handle_id, &file);
    LPR_EXEC_STAGE_RECORD_TO(
        "init_main_file", stage_start, stage_start_cycles, init_main_file_cycles);
    if (status != 0) {
        fprintf(stderr, "[filed] linux-lpr: init main file failed status=%d\n", status);
        filed_exec_payload_destroy(&resolved_request);
        return status;
    }
    LPR_EXEC_STAGE_BEGIN(stage_start, stage_start_cycles);
    script_context.runtime = runtime;
    script_context.dir_handle = request->dir_handle;
    script_context.file = &file;
    status = lpr_exec_read_script_prefix(
        runtime, &file, script_prefix, sizeof(script_prefix), &script_prefix_length);
    if (status == 0) {
        status = lpr_exec_resolve_script_chain(&resolved_request,
                                               script_prefix,
                                               script_prefix_length,
                                               lpr_exec_open_script_prefix,
                                               &script_context,
                                               executable_path,
                                               sizeof(executable_path));
    }
    if (status == 0) {
        status = lpr_exec_read_meta(runtime, &file, &meta);
    }
    LPR_EXEC_STAGE_RECORD_TO(
        "read_main_meta", stage_start, stage_start_cycles, read_main_meta_cycles);
    if (status != 0) {
        fprintf(stderr,
                "[filed] linux-lpr: read main meta failed status=%d size=%llu backend=0x%llx "
                "generation=%llu\n",
                status,
                (unsigned long long)file.size,
                (unsigned long long)file.handle_id,
                (unsigned long long)0);
        if (script_context.owns_file) {
            lpr_exec_close_file(runtime, &file);
        }
        filed_exec_payload_destroy(&resolved_request);
        return status;
    }
    LPR_EXEC_STAGE_BEGIN(stage_start, stage_start_cycles);
    status = load_plan(runtime, request, &file, &meta, prepared, prepared_count, &plan);
    LPR_EXEC_STAGE_RECORD_TO("load_plan", stage_start, stage_start_cycles, load_plan_cycles);
    lpr_exec_free_meta(&meta);
    if (script_context.owns_file) {
        lpr_exec_close_file(runtime, &file);
    }
    if (status != 0) {
        fprintf(stderr,
                "[filed] linux-lpr: load plan failed status=%d size=%llu backend=0x%llx "
                "generation=%llu\n",
                status,
                (unsigned long long)file.size,
                (unsigned long long)file.handle_id,
                (unsigned long long)0);
        filed_exec_payload_destroy(&resolved_request);
        return status;
    }
    LPR_EXEC_STAGE_BEGIN(stage_start, stage_start_cycles);
    status = lpr_exec_start_plan(&plan, &resolved_request, bootstrap_fd, start_thread);
    LPR_EXEC_STAGE_RECORD_TO("start_plan", stage_start, stage_start_cycles, start_plan_cycles);
    if (status != 0) {
        fprintf(stderr, "[filed] linux-lpr: start plan failed status=%d\n", status);
        if (plan.thread_fd >= 16) {
            (void)pacha_fd_close(plan.thread_fd);
        }
        lpr_exec_discard_process_fd(plan.process_fd);
        filed_exec_payload_destroy(&resolved_request);
        return status;
    }
    *out_process_fd = plan.process_fd;
    *out_thread_fd = plan.thread_fd;
    if (out_pkru_gate_word != NULL)
        *out_pkru_gate_word = plan.pkru_gate_word;
    total_before_reply_cycles = lpr_exec_metric_span("total_before_reply",
                                                     total_start,
                                                     lpr_exec_now_ns(),
                                                     total_start_cycles,
                                                     lpr_exec_now_cycles());
    lpr_exec_record_one_metric(request,
                               total_before_reply_cycles,
                               prepare_inherit_cycles,
                               init_main_file_cycles,
                               read_main_meta_cycles,
                               load_plan_cycles,
                               start_plan_cycles);
#if defined(FILED_GUI_PROFILE) && FILED_GUI_PROFILE
    /* Existing stage timers, restricted to these executables. Parent stages
     * contain their children and must not be summed with them by the reader. */
    const char *gui_base = strrchr(request->path, '/');
    gui_base = gui_base != NULL ? gui_base + 1 : request->path;
    if (strcmp(gui_base, "gtk4-demo") == 0 || strcmp(gui_base, "xfce4-terminal") == 0) {
        for (unsigned i = 0; i < LPR_EXEC_STAGE_MAX; ++i) {
            const uint64_t span = lpr_exec_stage_metrics[i].total_cycles - gui_stage_before[i];
            if (span != 0)
                fprintf(stderr,
                        "[gui-exec-cycles] %s %s %llu\n",
                        gui_base,
                        lpr_exec_stage_metrics[i].name,
                        (unsigned long long)span);
        }
    }
#endif
#if defined(FILED_EXEC_STAGE_REPORT) && FILED_EXEC_STAGE_REPORT
    lpr_exec_export_profile(runtime, request, mc3_before);
#endif
    filed_exec_payload_destroy(&resolved_request);
    return 0;
}

int filed_exec_linux_lpr_handle(struct filed_runtime *runtime,
                                filed_handle_id_t handle_id,
                                const filed_exec_path_t *request,
                                const pacha_fd_t *inherit_fds,
                                uint64_t inherit_fd_count,
                                pacha_fd_t bootstrap_fd,
                                pacha_fd_t *out_process_fd,
                                pacha_fd_t *out_thread_fd)
{
    return filed_exec_linux_lpr_handle_mode(runtime,
                                            handle_id,
                                            request,
                                            inherit_fds,
                                            inherit_fd_count,
                                            bootstrap_fd,
                                            (request->flags & FILED_EXEC_DEFER_START) == 0,
                                            out_process_fd,
                                            out_thread_fd,
                                            NULL);
}

int filed_exec_linux_lpr_prepare_self(struct filed_runtime *runtime,
                                      filed_handle_id_t handle_id,
                                      const filed_exec_path_t *request,
                                      pacha_fd_t *out_process_fd,
                                      pacha_fd_t *out_thread_fd,
                                      uint64_t *out_pkru_gate_word)
{
    if (request == NULL || out_pkru_gate_word == NULL) {
        return -22;
    }
    /* exec_self returns the manifest capability to the current process.  It
     * installs that capability at the fixed bootstrap descriptor immediately
     * before PROCESS_EXEC_FROM, so the suspended image must not also inherit
     * Filed's temporary transfer descriptor. */
    filed_exec_path_t prepared_request = *request;
    prepared_request.flags &= ~(uint64_t)FILED_EXEC_BOOTSTRAP_FD;
    return filed_exec_linux_lpr_handle_mode(runtime,
                                            handle_id,
                                            &prepared_request,
                                            NULL,
                                            0,
                                            -1,
                                            0,
                                            out_process_fd,
                                            out_thread_fd,
                                            out_pkru_gate_word);
}
