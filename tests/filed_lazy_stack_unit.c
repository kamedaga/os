#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exec/linux_lpr/internal.h"

static unsigned char *buffer;
static uint64_t buffer_size, vmo_size, mapped_base, reservation_base, child_sp;
static unsigned batch_calls, close_calls;
static int batch_error;

uint64_t lpr_exec_now_ns(void) { return 0; }
uint64_t lpr_exec_now_cycles(void) { return 0; }
void lpr_exec_metric(const char *s, uint64_t a, uint64_t b) { (void)s; (void)a; (void)b; }
void lpr_exec_metric_cycles(const char *s, uint64_t a, uint64_t b) { (void)s; (void)a; (void)b; }
pacha_fd_t pacha_vmo_create(uint64_t size, uint64_t rights, uint32_t flags)
{
    (void)rights;
    assert(size == 8 * 1024 * 1024);
    assert(flags == PACHA_VMO_CREATE_ZERO_ON_DEMAND);
    vmo_size = size;
    return 20;
}
void *pacha_mmap(pacha_fd_t fd, uint64_t size, uint64_t prot, uint64_t flags, uint64_t offset)
{
    (void)prot; (void)flags;
    assert(fd == 20 && size >= 65536 && size < vmo_size);
    assert(offset == vmo_size - size);
    buffer_size = size;
    buffer = calloc(1, size);
    assert(buffer);
    return buffer;
}
int pacha_munmap(void *addr, uint64_t size)
{
    assert(addr == buffer && size == buffer_size);
    return 0;
}
int pacha_fd_close(pacha_fd_t fd) { assert(fd >= 16); ++close_calls; return 0; }
int pacha_process_map_batch(pacha_fd_t fd, const struct pacha_process_map_batch_entry *maps, uint64_t count)
{
    assert(fd == 19 && count == 1);
    ++batch_calls;
    assert(maps[0].vmo_fd == 20 && maps[0].vmo_offset == 0);
    assert(maps[0].flags == PACHA_PROCESS_MAP_PRIVATE);
    assert(maps[0].target_va % 4096 == 0);
    assert(maps[0].size == vmo_size);
    if (batch_error) return batch_error;
    mapped_base = maps[0].target_va + vmo_size - buffer_size;
    reservation_base = maps[0].target_va;
    return 0;
}
pacha_fd_t pacha_thread_create(pacha_fd_t fd, uint64_t entry, uint64_t sp, uint64_t flags, uint64_t fs, uint64_t rights)
{
    (void)entry; (void)flags; (void)fs; (void)rights;
    assert(fd == 19 && mapped_base != 0);
    assert(sp >= mapped_base && sp < mapped_base + buffer_size && sp % 16 == 0);
    assert(mapped_base + buffer_size == reservation_base + 8 * 1024 * 1024);
    child_sp = sp;
    return 21;
}
int pacha_thread_start(pacha_fd_t fd) { assert(fd == 21); return 0; }
int pacha_thread_get_context(pacha_fd_t fd, struct pacha_thread_context *context)
{
    assert(fd == 21);
    memset(context, 0, sizeof(*context));
    return 0;
}
int pacha_thread_set_context(pacha_fd_t fd, const struct pacha_thread_context *context)
{
    assert(fd == 21 && context->pkru != 0);
    return 0;
}
long pacha_getrandom(void *out, uint64_t size, uint64_t flags)
{
    assert(flags == 0);
    memset(out, 1, size);
    return (long)size;
}

static void reset(void)
{
    free(buffer); buffer = NULL;
    buffer_size = vmo_size = mapped_base = reservation_base = child_sp = 0;
    batch_calls = close_calls = 0;
    batch_error = 0;
}
static unsigned char *guest_pointer(uint64_t va)
{
    assert(va >= mapped_base && va < mapped_base + buffer_size);
    return buffer + (va - mapped_base);
}

static void load_segment(unsigned char *ph, uint64_t va, uint64_t memsz, uint64_t align)
{
    memset(ph, 0, LPR_EXEC_PHDR_BYTES);
    ph[0] = LPR_EXEC_PT_LOAD;
    lpr_exec_wr64(ph + 16, va);
    lpr_exec_wr64(ph + 40, memsz);
    lpr_exec_wr64(ph + 48, align);
}

static void test_layout(void)
{
    const uint64_t runtime_va = LPR_IMAGE_RUNTIME_BASE_VA;
    const uint64_t main_va = LPR_IMAGE_MAIN_DYN_BASE_VA;
    const uint64_t stack_va = 0x0000040000000000ull;
    unsigned char main_ph[2 * LPR_EXEC_PHDR_BYTES], interp_ph[LPR_EXEC_PHDR_BYTES];
    unsigned char lpr_ph[LPR_EXEC_PHDR_BYTES];
    lpr_exec_layout_image_t main = {
        .phdrs = main_ph, .phnum = 1, .phent = LPR_EXEC_PHDR_BYTES, .type = LPR_EXEC_ELF_TYPE_DYN,
    };
    lpr_exec_layout_image_t interp = main, lpr = main;
    interp.phdrs = interp_ph;
    lpr.phdrs = lpr_ph;
    lpr_exec_layout_t layout;

    load_segment(main_ph, 0, 0x1000, 0x1000);
    load_segment(interp_ph, 0, 0x1000, 0x1000);
    load_segment(lpr_ph, 0, 0x1000, 0x200000);
    assert(lpr_exec_choose_layout(&main, &interp, &lpr, 0, 0, &layout) == 0);
    assert(layout.main_bias == main_va && layout.interp_bias == LPR_IMAGE_INTERP_DYN_BASE_VA);
    assert(layout.lpr_bias == runtime_va && layout.stack_base == stack_va);

    main.type = LPR_EXEC_ELF_TYPE_EXEC;
    main.phnum = 2;
    load_segment(main_ph, runtime_va - 0x1000, 0x4000, 0x1000);
    load_segment(main_ph + LPR_EXEC_PHDR_BYTES, runtime_va + 0x2000, 0x1000, 0x1000);
    assert(lpr_exec_choose_layout(&main, &interp, &lpr, 0, 0, &layout) == 0);
    assert(layout.main_bias == 0 && layout.lpr_bias == runtime_va + 0x200000);
    assert(lpr_exec_choose_layout(&main, &interp, &lpr, 1, 0, &layout) == 0);
    assert(layout.main_bias == 0 && layout.lpr_bias == LPR_ISOLATION_WINDOW_BASE);

    interp.type = LPR_EXEC_ELF_TYPE_EXEC;
    load_segment(interp_ph, runtime_va + 0x2000, 0x1000, 0x1000);
    assert(lpr_exec_choose_layout(&main, &interp, &lpr, 0, 0, &layout) == -8);
    load_segment(main_ph + LPR_EXEC_PHDR_BYTES, stack_va, 0x1000, 0x1000);
    load_segment(interp_ph, main_va, 0x2000, 0x1000);
    assert(lpr_exec_choose_layout(&main, &interp, &lpr, 0, 0, &layout) == 0);
    assert(layout.interp_bias == 0 && layout.stack_base == stack_va + 0x1000);

    main.type = LPR_EXEC_ELF_TYPE_DYN;
    main.phnum = 1;
    load_segment(main_ph, 0, 0x1000, 0x1000);
    assert(lpr_exec_choose_layout(&main, &interp, &lpr, 0, 0, &layout) == 0);
    assert(layout.interp_bias == 0 && layout.main_bias == main_va + 0x2000);
    load_segment(interp_ph, LPR_ISOLATION_GUEST_END, 0x1000, 0x1000);
    assert(lpr_exec_choose_layout(&main, &interp, &lpr, 1, 0, &layout) == -8);
}

int main(void)
{
    test_layout();
    char path[] = "/bin/test";
    char strings[4096];
    filed_exec_string_ref_t argv[256], envp[256];
    filed_exec_path_t request = {.path=path,.strings=strings,.argv=argv,.envp=envp};
    lpr_exec_plan_t plan = {
        .process_fd = 19, .runtime_entry = 0x1234000, .stack_base = 0x420000000000,
    };
    assert(lpr_exec_start_plan(&plan, &request, -1, 1) == 0);
    assert(buffer_size == 65536 && batch_calls == 1 && close_calls == 1);
    assert(reservation_base == plan.stack_base);
    uint64_t *sp = (uint64_t *)guest_pointer(child_sp);
    assert(sp[0] == 1 && strcmp((char *)guest_pointer(sp[1]), "/bin/test") == 0);
    assert(sp[2] == 0 && sp[3] == 0);
    reset();

    /* Repeated references can copy more than the wire string buffer's size. */
    request.argc = sizeof(argv)/sizeof(argv[0]);
    request.envc = sizeof(envp)/sizeof(envp[0]);
    request.string_bytes = sizeof(strings);
    memset(request.strings, 'x', sizeof(strings) - 1);
    request.strings[sizeof(strings) - 1] = 0;
    for (size_t i = 0; i < request.argc; ++i)
        request.argv[i] = (filed_exec_string_ref_t){0, sizeof(strings)};
    for (size_t i = 0; i < request.envc; ++i)
        request.envp[i] = request.argv[0];
    assert(lpr_exec_start_plan(&plan, &request, -1, 0) == 0);
    assert(buffer_size > 1024 * 1024);
    sp = (uint64_t *)guest_pointer(child_sp);
    assert(sp[0] == request.argc);
    for (size_t i = 0; i < request.argc; ++i)
        assert(strlen((char *)guest_pointer(sp[i + 1])) == sizeof(strings) - 1);
    reset();

    request.argc = request.envc = 0;
    batch_error = -22;
    assert(lpr_exec_start_plan(&plan, &request, -1, 0) == -22);
    assert(batch_calls == 1 && child_sp == 0 && close_calls == 1);
    reset();
    batch_error = -12;
    assert(lpr_exec_start_plan(&plan, &request, -1, 0) == -12);
    assert(batch_calls == 1 && child_sp == 0 && close_calls == 1);
    reset();
    plan.stack_base = 0;
    assert(lpr_exec_start_plan(&plan, &request, -1, 0) == -22);
    assert(batch_calls == 0 && child_sp == 0 && close_calls == 0);
    reset();
    puts("filed lazy stack: PASS");
}
