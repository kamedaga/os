/* Production transaction cleanup with mocked native FD/RPC operations.
 * This tests ownership, not the actual guest exec/address-space replacement. */
#include "../userland/personality/linux/runtime/lpr_process/exec.c"
#include <assert.h>
#include <stdio.h>
#include <string.h>

lpr_state_t lpr_state;
static unsigned live[256], cancelled, unmapped;
static unsigned fail_install_stage;
static _Alignas(4096) unsigned char exec_values_page[4096];
static int exec_values_mapped;
const struct personality_lpr_note lpr_personality_note = {.variant = "default"};

void *lpr_memset(void *p, int value, size_t bytes) { return memset(p, value, bytes); }
void *lpr_memcpy(void *d, const void *s, size_t bytes) { return memcpy(d, s, bytes); }
size_t lpr_strnlen(const char *s, size_t limit)
{ size_t n = 0; while (n < limit && s[n]) ++n; return n; }
int lpr_user_range_plausible(uint64_t ptr, uint64_t bytes)
{ return ptr >= 4096 && ptr < (UINT64_C(1) << 47) && bytes == 1; }
uint64_t lpr_page_align_up(uint64_t bytes) { return lpr_align_up_4096(bytes); }

int64_t lpr_pacha_syscall6(uint64_t nr, uint64_t a, uint64_t b, uint64_t length,
    uint64_t prot, uint64_t flags, uint64_t offset)
{
    assert(nr == PACHAOS_SYSCALL_MMAP && !a && !b && !offset);
    assert(length == sizeof(exec_values_page) && !exec_values_mapped);
    assert(prot == (PACHAOS_PROT_READ | PACHAOS_PROT_WRITE));
    assert(flags == (PACHAOS_MMAP_PRIVATE | PACHAOS_MMAP_ANONYMOUS));
    exec_values_mapped = 1;
    return (int64_t)(uintptr_t)exec_values_page;
}

int64_t lpr_pacha_status_to_errno(int64_t status)
{
    assert(status < 0);
    return -LPR_LINUX_EIO;
}

int64_t lpr_supervisor_call_token(uint32_t op, uint64_t token, pacha_fd_t transfer, uint64_t *result)
{
    assert(op == LPRS_OP_PROCESS_EXEC_COMMIT_CANCEL && token == 101 && transfer == -1 && !result);
    cancelled++;
    return 0;
}

int64_t lpr_pacha_syscall1(uint64_t nr, uint64_t fd)
{
    assert(nr == PACHAOS_SYSCALL_FD_CLOSE && fd >= 16 && fd < 256 && live[fd]);
    live[fd] = 0;
    return 0;
}

int64_t lpr_pacha_syscall2(uint64_t nr, uint64_t address, uint64_t bytes)
{
    if (nr == PACHAOS_SYSCALL_MUNMAP && address == (uintptr_t)exec_values_page) {
        assert(exec_values_mapped && bytes == sizeof(exec_values_page));
        exec_values_mapped = 0;
        return 0;
    }
    if (nr == PACHA_FD_SYSCALL_GET_INFO) {
        assert(address >= 16 && address < 256 && live[address]);
        struct pacha_fd_info *info = (struct pacha_fd_info *)(uintptr_t)bytes;
        *info = (struct pacha_fd_info){ .kind = PACHA_FD_KIND_VMO,
            .flags = PACHA_FD_FLAG_PRIVATE,
            .rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_DUP |
                PACHA_FD_RIGHT_SET_FLAGS | PACHA_FD_RIGHT_CLOSE };
        return 0;
    }
    assert(nr == PACHAOS_SYSCALL_MUNMAP && address == 0x10000 && bytes == 4096);
    unmapped++;
    return 0;
}

int64_t lpr_pacha_syscall4(uint64_t nr, uint64_t fd, uint64_t op, uint64_t a2, uint64_t a3)
{
    assert(nr == PACHA_FD_SYSCALL_FCNTL && fd >= 16 && fd < 256 && live[fd]);
    if (op == PACHA_FD_FCNTL_DUP) {
        assert(a3 && a2 >= 16 && a2 < 256);
        if (fd == 40 && fail_install_stage == 1) {
            fail_install_stage = 0;
            return -1;
        }
        for (unsigned i = (unsigned)a2; i < 256; i++)
            if (!live[i]) { live[i] = 1; return i; }
        assert(!"mock native table exhausted");
    }
    assert(op == PACHA_FD_FCNTL_SET_FLAGS && fd == LPR_BOOTSTRAP_FD);
    assert(a2 == PACHA_FD_FLAG_PRIVATE && (a3 & PACHA_FD_FLAG_CLOEXEC));
    if (fail_install_stage == 2) { fail_install_stage = 0; return -1; }
    return 0;
}

int64_t lpr_close_native_fd_if_open(uint64_t fd)
{
    return lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, fd);
}

int lpr_fd_table_unpin(lpr_fd_table_t *table, const lpr_fd_pin_t *pin, lpr_fd_drop_t *drop)
{
    (void)table; (void)pin; (void)drop;
    assert(!"unexpected nonempty FD snapshot");
    return -1;
}

int64_t lpr_backend_finish_drop(const lpr_fd_drop_t *drop)
{
    (void)drop;
    assert(!"unexpected backend drop");
    return -1;
}

static void test_exec_variant_snapshot(void)
{
    filed_exec_path_t exec = {0};
    char variant[] = "abcdefghijklmnopqrstuvwxyz-1234";
    const char *const argv[] = {"tool", "arg", NULL};
    const char *const envp[] = {"TEST=value", NULL};
    const uint64_t args = (uintptr_t)argv, env = (uintptr_t)envp;
    const char *selected;
    uint64_t bytes;

    assert(lpr_exec_values_prepare(&exec, "/bin/tool", args, env, (uintptr_t)variant) == 0);
    variant[0] = 'X';
    assert(exec_variant(&exec, &selected, &bytes) == 0 && bytes == 32);
    assert(!strcmp(selected, "abcdefghijklmnopqrstuvwxyz-1234"));
    assert(!strcmp(exec.path, "/bin/tool"));
    assert(!strcmp(filed_exec_string(&exec, exec.argv[1]), "arg"));
    assert(!strcmp(filed_exec_string(&exec, exec.envp[0]), "TEST=value"));
    lpr_exec_values_destroy(&exec);
    assert(!exec_values_mapped);

    assert(lpr_exec_values_prepare(&exec, "/bin/tool", args, env,
        (uintptr_t)variant) == -LPR_LINUX_EINVAL);
    char too_long[FILED_EXEC_LPR_VARIANT_MAX_BYTES];
    memset(too_long, 'a', sizeof(too_long));
    assert(lpr_exec_values_prepare(&exec, "/bin/tool", args, env,
        (uintptr_t)too_long) == -LPR_LINUX_EINVAL);
    assert(lpr_exec_values_prepare(&exec, "/bin/tool", args, env, 1) == -LPR_LINUX_EFAULT);
    assert(!exec_values_mapped);

    assert(lpr_exec_values_prepare(&exec, "/bin/tool", args, env, 0) == 0);
    assert(filed_exec_string_ref_empty(exec.lpr_variant));
    assert(exec_variant(&exec, &selected, &bytes) == 0 && !strcmp(selected, "default"));
    lpr_exec_values_destroy(&exec);
    assert(!exec_values_mapped);
}

int main(void)
{
    test_exec_variant_snapshot();
    lpr_filed_backend_t old_file = { .lease_fd.raw = 60 };
    lpr_filed_backend_t new_file = { .lease_fd.raw = 61 };
    live[60] = live[61] = 1;
    lpr_fork_close_displaced_capabilities(LPR_FD_OPS_FILED, &old_file, &new_file);
    assert(!live[60] && live[61]);
    lpr_fork_close_displaced_capabilities(LPR_FD_OPS_FILED, &new_file, &new_file);
    assert(live[61]);
    lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, 61);
    lpr_drm_backend_t old_drm = { .wait_fd.raw = 60, .lease_fd.raw = 61 };
    lpr_drm_backend_t new_drm = { .wait_fd.raw = 60, .lease_fd.raw = 62 };
    live[60] = live[61] = live[62] = 1;
    lpr_fork_close_displaced_capabilities(LPR_FD_OPS_DRM, &old_drm, &new_drm);
    assert(live[60] && !live[61] && live[62]);
    lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, 60);
    lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, 62);
    lpr_supervisor_token = 101;
    lpr_exec_transaction_t transaction = {
        .manifest_fd = -1, .cwd_lease_fd = -1, .supervisor_bootstrap_fd = 21,
        .supervisor_exec_prepared = 1,
    };
    live[21] = 1;
    lpr_destroy_exec_transaction(&transaction);
    assert(cancelled == 1 && !live[21]);
    lpr_destroy_exec_transaction(&transaction);
    assert(cancelled == 1); /* repeated failure cleanup is harmless */

    transaction = (lpr_exec_transaction_t){
        .manifest_fd = -1, .cwd_lease_fd = -1, .supervisor_bootstrap_fd = 21,
    };
    live[21] = 1;
    lpr_destroy_exec_transaction(&transaction);
    assert(cancelled == 1 && !live[21]); /* fork handoff is not an exec reservation */

    transaction = (lpr_exec_transaction_t){
        .manifest_fd = 22, .manifest = (lpr_manifest_t *)(uintptr_t)0x10000,
        .map_bytes = 4096, .cwd_lease_fd = -1, .supervisor_bootstrap_fd = 21,
        .supervisor_exec_prepared = 1,
    };
    live[21] = live[22] = 1;
    lpr_exec_transaction_commit_self(&transaction);
    assert(live[21] && !live[22] && unmapped == 1 && cancelled == 1);
    assert(transaction.supervisor_exec_prepared && transaction.supervisor_bootstrap_fd == 21);
    /* Native exec failure returns to the old image, which must still own
     * the reservation so its destructor can cancel it. Success never returns. */
    lpr_destroy_exec_transaction(&transaction);
    assert(!live[21] && cancelled == 2 && unmapped == 1);
    for (unsigned stage = 0; stage < 3; stage++) {
        live[40] = live[LPR_BOOTSTRAP_FD] = 1;
        fail_install_stage = stage;
        int status = lpr_install_exec_bootstrap_fd(40);
        assert(live[LPR_BOOTSTRAP_FD] && !live[16]); /* no backup leak */
        if (stage) {
            assert(status == -LPR_LINUX_EIO && live[40]);
            lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, 40);
        } else assert(status == 0 && !live[40]);
        lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, LPR_BOOTSTRAP_FD);
    }
    puts("lpr exec control lifetime: variant snapshot, cancellation ownership, fork isolation and cleanup PASS");
}

#include "lpr_ipc_mock.h"
int64_t lpr_ipc_message(uint64_t nr, uint64_t fd, uint64_t send, uint64_t receive,
    uint64_t timeout, uint64_t flags, int *committed) {
    return test_lpr_ipc_noncall(nr, fd, send, receive, timeout, flags, committed);
}
