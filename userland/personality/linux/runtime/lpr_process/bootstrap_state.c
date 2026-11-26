#include "../lpr_filed_internal.h"
#include "../lpr_fault_diag.h"
#if defined(LPR_BOOT_DIAGNOSTICS) && LPR_BOOT_DIAGNOSTICS
#include "../lpr_common/boot_diagnostic.h"
#define LPR_BOOT_FAILURE(stage, raw) \
    lpr_boot_diagnostic_emit(stage, 127, 0, 0, -LPR_LINUX_EIO, (raw))
#else
#define LPR_BOOT_FAILURE(stage, raw) ((void)0)
#endif

int lpr_load_manifest(void)
{
    if (lpr_manifest_checked) {
        return lpr_manifest_valid;
    }
    lpr_manifest_checked = 1;
    lpr_memset(&lpr_process_manifest, 0, sizeof(lpr_process_manifest));
    /* The bootstrap descriptor names an immutable capability record, not a
     * stream.  Map its header at offset zero so inherited fd cursor state can
     * never affect process startup. */
    const int64_t header_mapped = lpr_pacha_syscall6(
        PACHAOS_SYSCALL_MMAP,
        LPR_BOOTSTRAP_FD,
        0,
        sizeof(lpr_process_manifest),
        PACHAOS_PROT_READ,
        PACHAOS_MMAP_SHARED,
        0);
    if (header_mapped < 4096) {
        LPR_BOOT_FAILURE("bootstrap-header-map-failed", header_mapped);
        goto invalid;
    }
    lpr_memcpy(
        &lpr_process_manifest,
        (const void *)(uintptr_t)header_mapped,
        sizeof(lpr_process_manifest));
    (void)lpr_pacha_syscall2(
        PACHAOS_SYSCALL_MUNMAP,
        (uint64_t)(uintptr_t)header_mapped,
        sizeof(lpr_process_manifest));
    if (lpr_process_manifest.magic != LPR_MANIFEST_MAGIC) {
        LPR_BOOT_FAILURE("bootstrap-magic-invalid", lpr_process_manifest.magic);
        goto invalid;
    }
    if (lpr_process_manifest.byte_size < sizeof(lpr_process_manifest) ||
        lpr_process_manifest.entry_count > LPR_FD_TABLE_MAX_SIZE)
    {
        LPR_BOOT_FAILURE("bootstrap-layout-invalid", lpr_process_manifest.byte_size);
        goto invalid;
    }
    const int64_t mapped = lpr_pacha_syscall6(
        PACHAOS_SYSCALL_MMAP,
        LPR_BOOTSTRAP_FD,
        0,
        lpr_process_manifest.byte_size,
        PACHAOS_PROT_READ,
        PACHAOS_MMAP_SHARED,
        0);
    if (mapped < 4096) {
        LPR_BOOT_FAILURE("bootstrap-manifest-map-failed", mapped);
        goto invalid;
    }
    const lpr_manifest_t *mapped_manifest =
        (const lpr_manifest_t *)(uintptr_t)mapped;
    pacha_fd_t cwd_lease_fd = -1;
    const int manifest_ok =
        lpr_manifest_validate(mapped_manifest, lpr_process_manifest.byte_size);
    if (manifest_ok && mapped_manifest->cwd_handle != 0) {
        const lpr_manifest_capability_t *capabilities =
            (const lpr_manifest_capability_t *)((const uint8_t *)mapped_manifest +
                mapped_manifest->capability_offset);
        const lpr_manifest_capability_t *cwd_capability =
            &capabilities[mapped_manifest->cwd_capability_index];
        if ((cwd_capability->flags & LPR_MANIFEST_CAPABILITY_CWD_LEASE) != 0 &&
            cwd_capability->native_fd >= 16 &&
            cwd_capability->native_fd < PACHAOS_THREAD_SELF_FD)
            cwd_lease_fd = (pacha_fd_t)cwd_capability->native_fd;
    }
    /* execve keeps seccomp. Restored first, before any guest syscall is
     * decided; an image that cannot enforce it does not start. */
    const int seccomp_ok = manifest_ok &&
        lpr_seccomp_inherit(mapped_manifest->seccomp_mode,
            (const uint8_t *)mapped_manifest + mapped_manifest->seccomp_offset,
            mapped_manifest->seccomp_filter_count, mapped_manifest->seccomp_bytes) == 0;
    if (manifest_ok && !seccomp_ok)
        LPR_BOOT_FAILURE("bootstrap-seccomp-invalid", mapped_manifest->seccomp_mode);
    const int install_ok = seccomp_ok &&
        (mapped_manifest->cwd_handle == 0 || cwd_lease_fd >= 16) &&
        lpr_install_manifest_fds(mapped_manifest);
    if (!install_ok && manifest_ok) {
        const lpr_manifest_capability_t *capabilities =
            (const lpr_manifest_capability_t *)((const uint8_t *)mapped_manifest +
                mapped_manifest->capability_offset);
        for (uint64_t i = 0; i < mapped_manifest->capability_count; ++i)
            if (capabilities[i].native_fd >= 16 &&
                capabilities[i].native_fd < PACHAOS_THREAD_SELF_FD)
                (void)lpr_close_native_fd_if_open(
                    capabilities[i].native_fd);
    }
    (void)lpr_pacha_syscall2(
        PACHAOS_SYSCALL_MUNMAP,
        (uint64_t)(uintptr_t)mapped,
        lpr_process_manifest.byte_size);
    if (!install_ok) {
        LPR_BOOT_FAILURE("bootstrap-fds-invalid", manifest_ok);
        if (cwd_lease_fd >= 16)
            (void)lpr_close_native_fd_if_open(
                (uint64_t)cwd_lease_fd);
        goto invalid;
    }
    const int bootstrap_status = lpr_install_exec_bootstrap_fd(LPR_BOOTSTRAP_FD);
    if (bootstrap_status != 0) {
        LPR_BOOT_FAILURE("bootstrap-fd-install-failed", bootstrap_status);
        goto invalid;
    }
    /* An empty inherited FD list never triggers lazy table initialization.
     * Initialize before applying NOFILE so the initial hard ceiling exists and
     * the first subsequent open cannot overwrite the inherited limits. */
    lpr_fd_arrays_init();
    /* Import inherited entries and the bootstrap capability first: lowering
     * NOFILE must not reject FDs that were already open before exec. */
    lpr_linux_rlimits_init();
    lpr_linux_rlimits[LPR_LINUX_RLIMIT_MEMLOCK].cur = lpr_process_manifest.memlock_soft;
    lpr_linux_rlimits[LPR_LINUX_RLIMIT_MEMLOCK].max = lpr_process_manifest.memlock_hard;
    const uint64_t nofile[] = {
        lpr_process_manifest.nofile_soft, lpr_process_manifest.nofile_hard,
    };
    if (lpr_fd_table_prlimit(&lpr_control_fd_table, nofile, 0) != 0) {
        LPR_BOOT_FAILURE("bootstrap-nofile-invalid", nofile[1]);
        goto invalid;
    }
    lpr_linux_signal_mask =
        lpr_process_manifest.signal_mask &
        ~lpr_linux_unblockable_signal_mask();
    lpr_memset(
        lpr_linux_sigactions,
        0,
        sizeof(lpr_state.signal.actions));
    const uint64_t ignored_mask =
        lpr_process_manifest.signal_ignored_mask &
        ~lpr_linux_unblockable_signal_mask();
    for (uint32_t sig = 1; sig <= LPR_LINUX_SIGNAL_MAX; ++sig) {
        if ((ignored_mask & lpr_linux_signal_bit(sig)) != 0)
            lpr_linux_sigactions[sig].handler = LPR_LINUX_SIG_IGN;
    }
    lpr_cwd_lease_fd = cwd_lease_fd;
    if ((lpr_process_manifest.flags & LPR_MANIFEST_FLAG_SUPERVISOR) != 0 &&
        lpr_process_manifest.supervisor_token != 0)
    {
        lpr_supervisor_token = lpr_process_manifest.supervisor_token;
        lpr_supervisor_enabled = 1;
        void *activation_page = 0;
        const pacha_fd_t activation_fd = lpr_create_standalone_wire_page(&activation_page);
#if defined(LPR_BOOT_DIAGNOSTICS) && LPR_BOOT_DIAGNOSTICS
        lpr_boot_diagnostic_emit("bootstrap-activate-enter", activation_fd,
            lpr_process_manifest.supervisor_bootstrap_fd, 0, 0, 0);
#endif
        int64_t activation_status = activation_fd < 16 ? activation_fd :
            lpr_process_client_activate(&lpr_request_id, lpr_pacha_status_to_errno,
                (pacha_fd_t)lpr_process_manifest.supervisor_bootstrap_fd, lpr_supervisor_token,
                activation_fd, activation_page);
        if (activation_fd >= 16) lpr_destroy_standalone_wire_page(activation_fd, activation_page);
#if defined(LPR_BOOT_DIAGNOSTICS) && LPR_BOOT_DIAGNOSTICS
        lpr_boot_diagnostic_emit("bootstrap-activate-return", activation_fd,
            lpr_process_manifest.supervisor_bootstrap_fd, 0,
            activation_status, activation_status);
#endif
        if (activation_status != 0) {
            LPR_BOOT_FAILURE("bootstrap-activation-failed", activation_status);
            goto invalid;
        }
        if (lpr_process_manifest.supervisor_bootstrap_fd != LPR_SUPERVISOR_ENDPOINT_FD)
            (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE,
                lpr_process_manifest.supervisor_bootstrap_fd);
        const int64_t commit_status = lpr_supervisor_call_token(
            LPRS_OP_PROCESS_EXEC_COMMIT_DONE,
            lpr_supervisor_token,
            -1,
            0);
#if defined(LPR_BOOT_DIAGNOSTICS) && LPR_BOOT_DIAGNOSTICS
        lpr_boot_diagnostic_emit("bootstrap-commit-done", 0, 0, 0,
            commit_status, commit_status);
#endif
        if (commit_status != 0) {
            LPR_BOOT_FAILURE("bootstrap-commit-failed", commit_status);
            (void)lpr_pacha_syscall1(
                PACHAOS_SYSCALL_PROCESS_EXIT,
                127u);
            for (;;) {
            }
        }
    }
    lpr_manifest_valid = 1;
#if defined(LPR_BOOT_DIAGNOSTICS) && LPR_BOOT_DIAGNOSTICS
    lpr_boot_diagnostic_emit("bootstrap-ready", lpr_process_manifest.entry_count,
        lpr_process_manifest.ofd_count, 0, 0, 0);
#endif
    /* Keep the consumed manifest capability as the reservation for the fixed
     * bootstrap slot.  A later self-exec replaces it only after filed has
     * returned all donor capabilities, so native allocation cannot hand fd
     * 245 to the process, thread, or manifest reply in the meantime. */
    return 1;

invalid:
    lpr_memset(&lpr_process_manifest, 0, sizeof(lpr_process_manifest));
    lpr_supervisor_enabled = 0;
    lpr_supervisor_token = 0;
    lpr_cwd_lease_fd = -1;
    (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, LPR_BOOTSTRAP_FD);
    (void)lpr_pacha_syscall1(
        PACHAOS_SYSCALL_PROCESS_EXIT,
        127u);
    for (;;) {
    }
}

int lpr_path_is_terminated(const char *path, uint64_t capacity)
{
    return path != 0 && lpr_strnlen(path, capacity) < capacity;
}

void lpr_cwd_set_root(void)
{
    lpr_cwd_handle = 0;
    lpr_cwd_lease_handle = 0;
}

void lpr_cwd_init(void)
{
    if (lpr_cwd_checked) {
        return;
    }
    lpr_cwd_checked = 1;
    lpr_cwd_set_root();
    if (!lpr_load_manifest()) {
        return;
    }
    /* Only the manifest's transferred lease gives this process authority over
     * its cwd. Serialized pathnames and another client's handle do not. */
    lpr_cwd_handle = lpr_process_manifest.cwd_handle;
    lpr_cwd_lease_handle = lpr_process_manifest.cwd_handle;
}

void lpr_linux_process_state_init(void)
{
    if (lpr_linux_process_state_checked) {
        return;
    }
    lpr_linux_process_state_checked = 1;

    const int64_t kernel_pid_raw = lpr_pacha_syscall0(PACHAOS_SYSCALL_GETPID);
    int32_t fallback_pid = kernel_pid_raw > 0 && kernel_pid_raw <= INT32_MAX ?
        (int32_t)kernel_pid_raw :
        1;
    if (lpr_load_manifest()) {
        if (lpr_supervisor_enabled) {
            lprs_process_state_t state;
            const int state_status = lpr_supervisor_get_state(&state);
#if defined(LPR_BOOT_DIAGNOSTICS) && LPR_BOOT_DIAGNOSTICS
            lpr_boot_diagnostic_emit("bootstrap-process-state", 0, 0, 0,
                state_status, state_status);
#endif
            if (state_status != 0 ||
                state.pid == 0 ||
                state.pid > INT32_MAX ||
                state.ppid > INT32_MAX ||
                state.sid > INT32_MAX ||
                state.pgrp > INT32_MAX ||
                state.credentials.reserved || state.credentials.group_count > LPRS_MAX_GROUPS)
            {
                LPR_BOOT_FAILURE("bootstrap-process-state-invalid", state_status);
                (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_PROCESS_EXIT, 127);
                for (;;) {
                }
            } else {
                lpr_linux_current_pid = (int32_t)state.pid;
                lpr_linux_current_ppid = (int32_t)state.ppid;
                lpr_linux_current_sid = (int32_t)state.sid;
                lpr_linux_current_pgrp = (int32_t)state.pgrp;
                lpr_memcpy(&lpr_state.process.credentials, &state.credentials, sizeof(state.credentials));
                lpr_state.process.filed_rights = state.filed_rights;
                lpr_linux_next_pid = lpr_linux_current_pid + 1;
            }
        } else {
            lpr_linux_current_pid = (int32_t)lpr_process_manifest.linux_pid;
            if (lpr_linux_current_pid <= 0) {
                lpr_linux_current_pid = fallback_pid;
            }
            lpr_linux_current_ppid = (int32_t)lpr_process_manifest.linux_ppid;
            lpr_linux_current_sid = (int32_t)lpr_process_manifest.linux_sid;
            lpr_linux_current_pgrp = (int32_t)lpr_process_manifest.linux_pgrp;
            lpr_linux_next_pid = (int32_t)lpr_process_manifest.linux_next_pid;
        }
    } else {
        lpr_linux_current_pid = fallback_pid;
        lpr_linux_current_ppid = 0;
        lpr_linux_current_sid = lpr_linux_current_pid;
        lpr_linux_current_pgrp = lpr_linux_current_pid;
        lpr_linux_next_pid = lpr_linux_current_pid + 1;
    }
    if (lpr_linux_current_sid <= 0) {
        lpr_linux_current_sid = lpr_linux_current_pid;
    }
    if (lpr_linux_current_pgrp <= 0) {
        lpr_linux_current_pgrp = lpr_linux_current_pid;
    }
    if (lpr_linux_next_pid <= lpr_linux_current_pid) {
        lpr_linux_next_pid = lpr_linux_current_pid + 1;
    }
    /* Resolve optional diagnostic identity during ordinary bootstrap, never
     * by doing a supervisor RPC from a synchronous fault or signal frame. */
    lprs_process_query_t info;
    if (lpr_supervisor_enabled &&
        !lpr_supervisor_query_process((uint64_t)lpr_linux_current_pid, &info))
        lpr_fault_comm_record(info.comm);
}

lpr_linux_process_entry_t *lpr_linux_process_find(int32_t linux_pid)
{
    if (linux_pid <= 0) {
        return 0;
    }
    for (uint64_t i = 0; i < LPR_LINUX_PROCESS_TABLE_SIZE; i++) {
        if (lpr_linux_processes[i].active &&
            lpr_linux_processes[i].linux_pid == linux_pid)
        {
            return &lpr_linux_processes[i];
        }
    }
    return 0;
}

static lpr_linux_process_entry_t *lpr_linux_process_slot(void)
{
    for (uint64_t i = 0; i < LPR_LINUX_PROCESS_TABLE_SIZE; i++) {
        if (!lpr_linux_processes[i].active) {
            return &lpr_linux_processes[i];
        }
    }
    return 0;
}

int32_t lpr_linux_alloc_child_pid(void)
{
    lpr_linux_process_state_init();
    for (uint64_t tries = 0; tries < 32768u; tries++) {
        int32_t pid = lpr_linux_next_pid++;
        if (pid <= 1) {
            lpr_linux_next_pid = 2;
            pid = lpr_linux_next_pid++;
        }
        if (pid == lpr_linux_current_pid || lpr_linux_process_find(pid) != 0) {
            continue;
        }
        return pid;
    }
    return -1;
}

int lpr_linux_process_register(
    int32_t linux_pid,
    int32_t linux_ppid,
    int32_t linux_sid,
    int32_t linux_pgrp,
    pacha_fd_t process_fd)
{
    if (linux_pid <= 0 || process_fd < 16) {
        return -LPR_LINUX_EINVAL;
    }
    lpr_linux_process_entry_t *entry = lpr_linux_process_find(linux_pid);
    if (entry == 0) {
        entry = lpr_linux_process_slot();
    }
    if (entry == 0) {
        return -LPR_LINUX_EAGAIN;
    }
    lpr_memset(entry, 0, sizeof(*entry));
    entry->active = 1;
    entry->linux_pid = linux_pid;
    entry->linux_ppid = linux_ppid;
    entry->linux_sid = linux_sid;
    entry->linux_pgrp = linux_pgrp;
    entry->process_fd = process_fd;
    lpr_trace_process_event("process_register", (uint64_t)(uint32_t)linux_pid, (uint64_t)(uint32_t)process_fd, 0);
    return 0;
}

void lpr_linux_process_clear_children(void)
{
    lpr_memset(lpr_linux_processes, 0, sizeof(lpr_linux_processes));
}
