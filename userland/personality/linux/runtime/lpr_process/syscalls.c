#include "../lpr_input/wire.h"
#include "../lpr_filed_internal.h"
#include "../lpr_fd/emfile_diag.h"
#include "../lpr_fd/allocate.h"
#include "../lpr_gui_detail.h"
#include "../lpr_unix/cache.h"
#include "../lpr_vfs/control_cache.h"
#include "../lpr_mlock.h"
#include "../lpr_sysv_shm.h"
#include "../lpr_clock.h"
#include "../lpr_entry_stack.h"
#include "../lpr_thread_page.h"
#include "../lpr_isolation.h"
#include <personality/lpr_prctl.h>
#if defined(LPR_BOOT_DIAGNOSTICS) && LPR_BOOT_DIAGNOSTICS
#include "../lpr_common/boot_diagnostic.h"
#endif

enum {
    LPR_CLONE_VM = 0x00000100ull,
    LPR_CLONE_FS = 0x00000200ull,
    LPR_CLONE_FILES = 0x00000400ull,
    LPR_CLONE_SIGHAND = 0x00000800ull,
    LPR_CLONE_PIDFD = 0x00001000ull,
    LPR_CLONE_VFORK = 0x00004000ull,
    LPR_CLONE_THREAD = 0x00010000ull,
    LPR_CLONE_SYSVSEM = 0x00040000ull,
    LPR_CLONE_SETTLS = 0x00080000ull,
    LPR_CLONE_PARENT_SETTID = 0x00100000ull,
    LPR_CLONE_CHILD_CLEARTID = 0x00200000ull,
    LPR_CLONE_DETACHED = 0x00400000ull,
    LPR_CLONE_CHILD_SETTID = 0x01000000ull,
    LPR_PR_SET_PDEATHSIG = 1u,
    LPR_PR_GET_PDEATHSIG = 2u,
};

_Static_assert(offsetof(lpr_thread_record_t, unix_context) == 80u, "thread launch prefix size");

struct lpr_thread_launch {
    lpr_thread_record_t record;
    struct lpr_linux_user_frame frame;
    _Alignas(16) unsigned char fp_state[512];
};
enum { LPR_THREAD_LAUNCH_BYTES = (sizeof(struct lpr_thread_launch) + 4095u) & ~4095u };

/* Linux musl's x86_64 __unmapself switches directly from SYS_munmap to
 * SYS_exit without touching its former stack.  LPR's zpoline dispatch needs
 * an equivalent stack outside the mapping being removed.  Serializing it is
 * sufficient because THREAD_EXIT clears and wakes the lock only after the
 * exiting thread can no longer execute on this stack. */
static volatile uint32_t lpr_unmapself_lock;
static unsigned char lpr_unmapself_stack[4096] __attribute__((aligned(16)));

enum { LPR_FORK_CHILD_STACK_BYTES = 64u * 1024u };

static char *lpr_fork_diag_append_text(
    char *out, const char *end, const char *text)
{
    if (out == 0 || end == 0 || text == 0) {
        return out;
    }
    while (out < end && *text != '\0') {
        *out++ = *text++;
    }
    return out;
}

static char *lpr_fork_diag_append_i64(
    char *out, const char *end, int64_t value)
{
    char digits[20];
    uint64_t count = 0;
    uint64_t magnitude = (uint64_t)value;
    if (value < 0) {
        if (out < end) {
            *out++ = '-';
        }
        magnitude = (~magnitude) + 1u;
    }
    do {
        digits[count++] = (char)('0' + (magnitude % 10u));
        magnitude /= 10u;
    } while (magnitude != 0 && count < sizeof(digits));
    while (out < end && count != 0) {
        *out++ = digits[--count];
    }
    return out;
}

#if (defined(LPR_EXEC_DIAG) && LPR_EXEC_DIAG) || \
    (defined(LPR_EXEC_PATH_DIAG) && LPR_EXEC_PATH_DIAG)
static void lpr_exec_diag(const char *path)
{
    char line[384];
    char *out = line;
    const char *end = line + sizeof(line);
    out = lpr_fork_diag_append_text(out, end, "[lpr-exec] native_pid=");
    out = lpr_fork_diag_append_i64(
        out, end, lpr_pacha_syscall0(PACHAOS_SYSCALL_GETPID));
    out = lpr_fork_diag_append_text(out, end, " native_tid=");
    out = lpr_fork_diag_append_i64(
        out, end, lpr_pacha_syscall0(PACHAOS_SYSCALL_GETTID));
    out = lpr_fork_diag_append_text(out, end, " linux_pid=");
    out = lpr_fork_diag_append_i64(out, end, lpr_linux_current_pid);
    out = lpr_fork_diag_append_text(out, end, " path=");
    out = lpr_fork_diag_append_text(out, end, path);
    if (out < end) {
        *out++ = '\n';
    }
    (void)lpr_pacha_syscall2(
        PACHAOS_SYSCALL_LOG,
        (uint64_t)(uintptr_t)line,
        (uint64_t)(out - line));
}
#endif

static int64_t lpr_fork_fail(
    const char *stage, int64_t status)
{
    if (status == -LPR_LINUX_EMFILE)
        lpr_fd_emfile(stage, lpr_fd_table_capacity);
    char line[128];
    char *out = line;
    const char *end = line + sizeof(line);
    out = lpr_fork_diag_append_text(out, end, "[lpr] fork failure stage=");
    out = lpr_fork_diag_append_text(out, end, stage);
    out = lpr_fork_diag_append_text(out, end, " status=");
    out = lpr_fork_diag_append_i64(out, end, status);
    if (out < end) {
        *out++ = '\n';
    }
    (void)lpr_pacha_syscall2(
        PACHAOS_SYSCALL_LOG,
        (uint64_t)(uintptr_t)line,
        (uint64_t)(out - line));
    return status;
}

extern void lpr_fork_child_entry(void);

static volatile uint32_t lpr_process_fork_lock;
static unsigned char lpr_fork_child_stack[LPR_FORK_CHILD_STACK_BYTES]
    __attribute__((aligned(16)));
static struct lpr_linux_user_frame lpr_fork_child_return_frame;
static unsigned char lpr_fork_child_fp_state[512] __attribute__((aligned(16)));
static lpr_exec_transaction_t *lpr_fork_child_transaction;

static int lpr_reserve_fork_bootstrap_fd(void)
{
    /* Private capabilities do not survive native fork. Reserve the vacated
     * manifest slot before any child RPC can allocate reply capabilities.
     * This empty event conveys no I/O or process authority; the management
     * rights are only for self-exec's replacement/rollback of the slot. */
    const uint64_t rights = PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_DUP |
        PACHA_FD_RIGHT_SET_FLAGS | PACHA_FD_RIGHT_CLOSE;
    const int64_t event_fd = lpr_pacha_syscall3(
        PACHA_FD_SYSCALL_EVENTFD_CREATE, 0, rights, PACHA_FD_FLAG_PRIVATE);
    if (event_fd < 16) return -1;
    if (event_fd == LPR_BOOTSTRAP_FD) return 0;
    const int64_t reserved_fd = lpr_pacha_syscall4(
        PACHA_FD_SYSCALL_DUP, (uint64_t)event_fd, LPR_BOOTSTRAP_FD,
        rights, PACHA_FD_FLAG_PRIVATE);
    (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, (uint64_t)event_fd);
    if (reserved_fd == LPR_BOOTSTRAP_FD) return 0;
    if (reserved_fd >= 16)
        (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, (uint64_t)reserved_fd);
    return -1;
}

const struct lpr_linux_user_frame *lpr_fork_child_bootstrap(void)
{
    lpr_thread_page_after_fork_child();
    lpr_input_wire_after_fork_child();
    if (lpr_fork_child_return_frame.fp_state) {
        lpr_memcpy(lpr_fork_child_fp_state,
            (const void *)(uintptr_t)lpr_fork_child_return_frame.fp_state, 512);
        lpr_fork_child_return_frame.fp_state = (uint64_t)(uintptr_t)lpr_fork_child_fp_state;
    }
    lpr_mlock_after_fork_child();
    lpr_clock_after_fork_child();
    lpr_drm_mapping_fork_child();
#if LPR_ISOLATION_ENABLED
    lpr_isolation_rwx_fork_child();
#endif
    if (lpr_fs_control_fork_child() != 0 || lpr_unix_cache_fork_child() != 0) {
        (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_PROCESS_EXIT, 127);
        for (;;) {}
    }
    lpr_exec_transaction_t *transaction = lpr_fork_child_transaction;
    if (lpr_reserve_fork_bootstrap_fd() != 0) {
        (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_PROCESS_EXIT, 127);
        for (;;) {
        }
    }

    /* Only the calling thread survives a process fork.  Locks owned by any
     * vanished sibling must not reach child-side transaction cleanup. */
    __atomic_store_n(&lpr_state.thread_count, 1u, __ATOMIC_RELEASE);
    lpr_control_fd_table.lock.word = 0;
    lpr_state.threads.lock_word = 0;
    lpr_state.filed_rpc.lock_word = 0;
    lpr_state.filed_rpc.readv_lock_word = 0;
    lpr_state.termd_rpc.lock_word = 0;
    lpr_state.drm_rpc.lock_word = 0;
    lpr_state.netd_rpc.lock_word = 0;
    lpr_unmapself_lock = 0;
    lpr_backend_state_after_fork_child();
    lpr_drm_after_fork_child();

    if (transaction == 0 ||
        lpr_fork_transaction_commit_child(transaction) != 0)
    {
        if (transaction != 0) {
            lpr_destroy_exec_transaction(transaction);
        }
        (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_PROCESS_EXIT, 127);
        for (;;) {
        }
    }
    if (lpr_supervisor_pending_child_token) {
        void *page = 0;
        const pacha_fd_t page_fd = lpr_create_standalone_wire_page(&page);
        const int64_t status = page_fd < 16 ? page_fd :
            lpr_process_client_activate(&lpr_request_id, lpr_pacha_status_to_errno,
                transaction->supervisor_bootstrap_fd, lpr_supervisor_pending_child_token, page_fd, page);
        if (page_fd >= 16) lpr_destroy_standalone_wire_page(page_fd, page);
        if (status != 0) {
            lpr_destroy_exec_transaction(transaction);
            (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_PROCESS_EXIT, 127);
            for (;;) {}
        }
    }
    lpr_destroy_exec_transaction(transaction);
    lpr_fork_child_transaction = 0;

    /* Drop inherited RPC channels before musl atfork handlers or any child
     * code can observe them, then publish the child process identity. */
    lpr_linux_apply_pending_fork_child();
    lpr_process_fork_lock = 0;
    lpr_shm_after_fork_child();
    lpr_linux_signal_runtime_init();
    return &lpr_fork_child_return_frame;
}

static void lpr_thread_record_add(lpr_thread_record_t *record)
{
    lpr_state_lock(&lpr_state.threads.lock_word);
    record->next = lpr_state.threads.head;
    lpr_state.threads.head = record;
    lpr_state_unlock(&lpr_state.threads.lock_word);
}

static int lpr_thread_record_remove(lpr_thread_record_t *record)
{
    lpr_thread_record_t **cursor = &lpr_state.threads.head;
    while (*cursor != 0 && *cursor != record) {
        cursor = &(*cursor)->next;
    }
    if (*cursor == record) {
        *cursor = record->next;
        record->next = 0;
        /* The registry lock also pins this capability during tkill. Close it
         * before the thread's stack/record can disappear or its FD be reused. */
        if (record->signal_fd >= 16) {
            (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, record->signal_fd);
            record->signal_fd = 0;
        }
    }
    return lpr_state.threads.head == 0;
}

static lpr_thread_record_t *lpr_thread_record_find(uint32_t tid)
{
    for (lpr_thread_record_t *record = lpr_state.threads.head;
         record != 0;
         record = record->next)
    {
        if (record->tid == tid) {
            return record;
        }
    }
    return 0;
}

static pacha_fd_t lpr_thread_open_signal_fd(void)
{
    const int64_t fd = lpr_pacha_syscall4(PACHAOS_SYSCALL_FD_DUP,
        PACHAOS_THREAD_SELF_FD, 16,
        PACHA_FD_RIGHT_PROCESS_SIGNAL | PACHA_FD_RIGHT_CLOSE,
        PACHA_FD_FLAG_PRIVATE | PACHA_FD_FLAG_CLOEXEC);
    return fd >= 16 ? (pacha_fd_t)fd : (fd ? lpr_pacha_status_to_errno(fd) : -LPR_LINUX_EIO);
}

static int lpr_thread_find_or_create_current(lpr_thread_record_t **out)
{
    const int64_t raw_tid = lpr_linux_gettid();
    if (raw_tid < 0 || raw_tid > UINT32_MAX) {
        return -LPR_LINUX_EINVAL;
    }
    const uint32_t tid = (uint32_t)raw_tid;
    lpr_state_lock(&lpr_state.threads.lock_word);
    lpr_thread_record_t *record = lpr_thread_record_find(tid);
    if (record == NULL) {
        record = &lpr_state.threads.main_thread;
        if (record->started != 0u && record->tid != tid) {
            lpr_state_unlock(&lpr_state.threads.lock_word);
            return -LPR_LINUX_EINVAL;
        }
        const pacha_fd_t signal_fd = lpr_thread_open_signal_fd();
        if (signal_fd < 0) {
            lpr_state_unlock(&lpr_state.threads.lock_word);
            return signal_fd;
        }
        lpr_memset(record, 0, sizeof(*record));
        record->signal_fd = signal_fd;
        __atomic_store_n(&record->tid, tid, __ATOMIC_RELEASE);
        record->started = 1;
        record->parent_ready = 1;
        record->next = lpr_state.threads.head;
        lpr_state.threads.head = record;
    }
    if (out) *out = record;
    lpr_state_unlock(&lpr_state.threads.lock_word);
    return 0;
}

static int lpr_thread_ensure_current_record(void)
{
    return lpr_thread_find_or_create_current(NULL);
}

int lpr_thread_current_record(lpr_thread_record_t **out)
{
    if (!out) return -LPR_LINUX_EINVAL;
    *out = NULL;
    /* Only this thread removes its record, so it remains valid after unlock. */
    return lpr_thread_find_or_create_current(out);
}

static void lpr_thread_count_start(void)
{
    (void)__atomic_add_fetch(&lpr_state.thread_count, 1u, __ATOMIC_ACQ_REL);
}

static void lpr_thread_count_start_failed(void)
{
    /* A failed start can restore count==1; force the survivor to republish
     * its slot before a later signal entry uses the fast pointer. */
    lpr_signal_thread_state_single_invalidate();
    (void)__atomic_sub_fetch(&lpr_state.thread_count, 1u, __ATOMIC_ACQ_REL);
}

void lpr_thread_after_fork_child(void)
{
    lpr_entry_stack_after_fork_child();
    /* Clone publication and exit reclamation hold the fork lock. The copied
     * registry is therefore complete, and this child runs on the independent
     * fork bootstrap stack while discarding all inherited launch pages. */
    for (lpr_thread_record_t *record = lpr_state.threads.head; record != NULL;) {
        lpr_thread_record_t *next = record->next;
        if (record->allocation)
            (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_MUNMAP, record->allocation, LPR_THREAD_LAUNCH_BYTES);
        record = next;
    }
    /* Context capabilities were excluded by native fork. Do not destroy the
     * inherited contexts or close copied FD numbers in this new process. */
    lpr_memset(&lpr_state.threads, 0, sizeof(lpr_state.threads));
    lpr_signal_thread_state_single_invalidate();
    __atomic_store_n(&lpr_state.thread_count, 1u, __ATOMIC_RELEASE);
    /* The child inherits the parent's "signal runtime already registered" flag,
     * which would otherwise skip re-registration and leave the child with no
     * kernel signal-owner thread (process-directed signals would then fall back
     * to whichever thread blocks first).  Clear it so the child's main thread
     * re-registers and reclaims signal ownership on its next syscall. */
    lpr_linux_signal_runtime_registered = 0;
    lpr_linux_signal_hint_reset_for_fork_child();
}

int64_t lpr_linux_gettid(void)
{
    /* Use the same bounded, migration-safe identity reader as syscall entry.
     * Bootstrap/reentrant entry and an unavailable page still use the native
     * syscall. No TLS/FS/GS ownership or TID lifetime cache is introduced. */
    uint64_t tid = lpr_thread_page_read();
    if (tid && tid <= UINT32_MAX) return (int64_t)tid;
    return lpr_pacha_syscall0(PACHAOS_SYSCALL_GETTID);
}

/* The supervisor assigns process IDs independently of native thread IDs.
 * Swap the leader's two names at the Linux ABI boundary. This also leaves
 * a distinct name for a worker whose native ID equals the supervisor PID.
 * The first clone registers the leader before any worker can start. */
static int64_t lpr_translate_tid(int64_t tid)
{
    if (tid <= 0) return tid;
    const int64_t pid = lpr_linux_getpid();
    const uint32_t registered = __atomic_load_n(&lpr_state.threads.main_thread.tid, __ATOMIC_ACQUIRE);
    const int64_t leader = registered ? (int64_t)registered : lpr_linux_gettid();
    if (tid == leader) return pid;
    if (tid == pid) return leader;
    return tid;
}

int64_t lpr_linux_guest_tid_of(uint32_t native_tid)
{
    return lpr_translate_tid(native_tid);
}

int64_t lpr_linux_guest_tid(void)
{
    return lpr_translate_tid(lpr_linux_gettid());
}

uint64_t lpr_linux_futex_pi_tid_options(void)
{
    const int64_t guest = lpr_linux_getpid();
    const uint32_t registered = __atomic_load_n(&lpr_state.threads.main_thread.tid, __ATOMIC_ACQUIRE);
    const int64_t leader = registered ? (int64_t)registered : lpr_linux_gettid();
    if (guest == leader || guest <= 0 || leader <= 0 ||
        (uint64_t)guest > PACHA_FUTEX_PI_TID_MASK ||
        (uint64_t)leader > PACHA_FUTEX_PI_TID_MASK) return 0;
    return ((uint64_t)guest << PACHA_FUTEX_PI_GUEST_TID_SHIFT) |
        ((uint64_t)leader << PACHA_FUTEX_PI_LEADER_TID_SHIFT);
}

int lpr_linux_thread_exists(uint64_t tid)
{
    if (tid == 0) return 1;
    if (tid > UINT32_MAX) return 0;
    /* Linux's process ID also names its leader thread. Supervisor PIDs and
     * native TIDs are different namespaces here; comparing only native IDs
     * makes sched_getaffinity(getpid()) incorrectly return ESRCH. */
    const int64_t process_pid=lpr_linux_getpid();
    if (process_pid>0 && tid==(uint64_t)process_pid) return 1;
    tid = (uint64_t)lpr_translate_tid((int64_t)tid);
    const int64_t current = lpr_linux_gettid();
    if (current >= 0 && tid == (uint64_t)current) return 1;
    lpr_state_lock(&lpr_state.threads.lock_word);
    const int found = lpr_thread_record_find((uint32_t)tid) != 0;
    lpr_state_unlock(&lpr_state.threads.lock_word);
    return found;
}

int64_t lpr_linux_set_tid_address(uint64_t tid_address)
{
    const int64_t raw_tid = lpr_linux_gettid();
    if (raw_tid < 0 || raw_tid > UINT32_MAX) {
        return -LPR_LINUX_EINVAL;
    }
    const uint32_t tid = (uint32_t)raw_tid;
    const int ensure_status = lpr_thread_ensure_current_record();
    if (ensure_status != 0) {
        return ensure_status;
    }
    lpr_state_lock(&lpr_state.threads.lock_word);
    lpr_thread_record_t *record = lpr_thread_record_find(tid);
    if (record == 0) {
        lpr_state_unlock(&lpr_state.threads.lock_word);
        return -LPR_LINUX_EINVAL;
    }
    record->child_tid = (volatile uint32_t *)(uintptr_t)tid_address;
    lpr_state_unlock(&lpr_state.threads.lock_word);
    return lpr_translate_tid(raw_tid);
}

/* SIG != 0: the thread ends as do_exit(SIG) would end it. The last thread
 * takes the process with it, by SIG. */
static _Noreturn void lpr_linux_exit_thread_common(uint64_t code, uint32_t sig)
{
    lpr_seccomp_thread_exiting();
    lpr_state_lock(&lpr_process_fork_lock);
    const int64_t raw_tid = lpr_linux_gettid();
    volatile uint32_t *clear_tid = 0;
    int last_thread = 0;
    lpr_state_lock(&lpr_state.threads.lock_word);
    lpr_thread_record_t *record = raw_tid >= 0 && raw_tid <= UINT32_MAX ?
        lpr_thread_record_find((uint32_t)raw_tid) : 0;
    if (record != 0) {
        clear_tid = record->child_tid;
        last_thread = lpr_thread_record_remove(record);
    } else {
        last_thread = lpr_state.threads.head == 0;
    }
    lpr_state_unlock(&lpr_state.threads.lock_word);

    if (record != NULL) { lpr_wait_thread_release(record); lpr_unix_context_destroy(&record->unix_context); }
    if (last_thread && sig != 0) {
        /* No sibling remains to observe clear_tid; the process ends here. */
        lpr_state_unlock(&lpr_process_fork_lock);
        if (sig == LPR_LINUX_SIGKILL) {
            /* The native self-kill reports a SIGKILL death to the parent. */
            lpr_linux_prepare_process_exit(128u + sig);
            (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_PROCESS_SIGNAL,
                PACHA_PROCESS_SELF_FD, LPR_LINUX_SIGKILL);
        }
        lpr_linux_exit_for_signal(sig);
    }
    if (last_thread) {
        lpr_linux_prepare_process_exit(code);
    }
    lpr_signal_thread_state_release_current();
    if (record != NULL && record->allocation)
        (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_MUNMAP, record->allocation, LPR_THREAD_LAUNCH_BYTES);
    lpr_state_unlock(&lpr_process_fork_lock);
    (void)lpr_pacha_syscall3(
        PACHAOS_SYSCALL_THREAD_EXIT,
        code,
        (uint64_t)(uintptr_t)clear_tid,
        clear_tid != 0 ? PACHAOS_THREAD_EXIT_CLEAR_TID : 0u);
    for (;;) {
    }
}

void lpr_linux_exit_thread(uint64_t code)
{
    lpr_linux_exit_thread_common(code, 0);
}

void lpr_linux_exit_thread_signaled(uint32_t sig)
{
    lpr_linux_exit_thread_common(128u + sig, sig);
}

int64_t lpr_linux_unmapself_exit(uint64_t base, uint64_t size)
{
    lpr_seccomp_thread_exiting();
    lpr_state_lock(&lpr_unmapself_lock);
    lpr_state_lock(&lpr_process_fork_lock);
    lpr_mlock_fork_lock();
    /* The raw unmap below abandons the caller's stack. Until its success can
     * be committed from that exit stack, reject locked stacks without changing
     * either their mappings or their accounting. */
    if (lpr_mlock_overlaps(base,size)) {
        /* musl's __unmapself cannot recover from an error return. */
        (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_PROCESS_EXIT,127);
        __builtin_trap();
    }

    const int64_t raw_tid = lpr_linux_gettid();
    volatile uint32_t *clear_tid = 0;
    int last_thread = 0;
    lpr_state_lock(&lpr_state.threads.lock_word);
    lpr_thread_record_t *record = raw_tid >= 0 && raw_tid <= UINT32_MAX ?
        lpr_thread_record_find((uint32_t)raw_tid) : 0;
    if (record != 0) {
        clear_tid = record->child_tid;
        last_thread = lpr_thread_record_remove(record);
        /* Clear before publishing count==1. The exiting slot is not the
         * survivor, and its storage is released later in this function. */
        lpr_signal_thread_state_single_invalidate();
        (void)__atomic_sub_fetch(&lpr_state.thread_count, 1u, __ATOMIC_ACQ_REL);
    }
    lpr_state_unlock(&lpr_state.threads.lock_word);

    if (record != NULL) { lpr_wait_thread_release(record); lpr_unix_context_destroy(&record->unix_context); }
    if (last_thread) {
        lpr_linux_prepare_process_exit(0);
    }
    lpr_signal_thread_state_release_current();
    if (record != NULL && record->allocation)
        (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_MUNMAP, record->allocation, LPR_THREAD_LAUNCH_BYTES);
    lpr_state_unlock(&lpr_process_fork_lock);

    register uint64_t syscall_number __asm__("rax") = PACHAOS_SYSCALL_MUNMAP;
    register uint64_t arg0 __asm__("rdi") = base;
    register uint64_t arg1 __asm__("rsi") = size;
    register uint64_t lock_address __asm__("r8") =
        (uint64_t)(uintptr_t)&lpr_unmapself_lock;
    register uint64_t stack_top __asm__("r9") =
        (uint64_t)(uintptr_t)(lpr_unmapself_stack + sizeof(lpr_unmapself_stack));
    register uint64_t clear_tid_address __asm__("r10") =
        (uint64_t)(uintptr_t)clear_tid;
    register uint64_t exit_flags __asm__("r12") =
        clear_tid != 0 ? PACHAOS_THREAD_EXIT_CLEAR_TID : 0u;
    register uint64_t memory_lock __asm__("r13") =
        (uint64_t)(uintptr_t)lpr_mlock_lock_address();
    __asm__ volatile(
        "mov %%r9, %%rsp\n\t"
        "syscall\n\t"
        "test %%rax, %%rax\n\t"
        "jz 1f\n\t"
        "mov %[process_exit], %%rax\n\t"
        "mov $127, %%rdi\n\t"
        "syscall\n\t"
        "ud2\n\t"
        "1:\n\t"
        /* Keep the interval update and actual unmap one transaction, even
         * after abandoning this thread's stack. The lock lives in LPR BSS. */
        "movl $0, (%%r13)\n\t"
        "mov %[futex_wake], %%rax\n\t"
        "mov %%r13, %%rdi\n\t"
        "mov $1, %%rsi\n\t"
        "syscall\n\t"
        /* No instruction after publishing this stack may read or write it:
         * another detached thread can reuse it as soon as FUTEX_WAKE runs. */
        "movl $0, (%%r8)\n\t"
        "mov %[futex_wake], %%rax\n\t"
        "mov %%r8, %%rdi\n\t"
        "mov $1, %%rsi\n\t"
        "syscall\n\t"
        "mov %[thread_exit], %%rax\n\t"
        "xor %%rdi, %%rdi\n\t"
        "mov %%r10, %%rsi\n\t"
        "mov %%r12, %%rdx\n\t"
        "syscall\n\t"
        "ud2"
        : "+a"(syscall_number), "+D"(arg0), "+S"(arg1),
          "+r"(lock_address), "+r"(stack_top), "+r"(clear_tid_address),
          "+r"(exit_flags), "+r"(memory_lock)
        : [futex_wake] "i"(PACHAOS_SYSCALL_FUTEX_WAKE),
          [process_exit] "i"(PACHAOS_SYSCALL_PROCESS_EXIT),
          [thread_exit] "i"(PACHAOS_SYSCALL_THREAD_EXIT)
        : "rcx", "rdx", "r11", "memory");
    __builtin_unreachable();
}

void lpr_linux_exit_group(uint64_t code)
{
    lpr_linux_prepare_process_exit(code);
    (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_PROCESS_EXIT, code);
    for (;;) {
    }
}

static void lpr_thread_bootstrap_log(
    const char *outcome, const char *stage, int64_t status)
{
    char line[128];
    char *out = line;
    const char *end = line + sizeof(line);
    out = lpr_fork_diag_append_text(out, end, "[lpr] thread bootstrap ");
    out = lpr_fork_diag_append_text(out, end, outcome);
    out = lpr_fork_diag_append_text(out, end, " stage=");
    out = lpr_fork_diag_append_text(out, end, stage);
    out = lpr_fork_diag_append_text(out, end, " status=");
    out = lpr_fork_diag_append_i64(out, end, status);
    if (out < end) {
        *out++ = '\n';
    }
    (void)lpr_pacha_syscall2(
        PACHAOS_SYSCALL_LOG,
        (uint64_t)(uintptr_t)line,
        (uint64_t)(out - line));
}

/* Exiting only this thread is not an option here: the creator is parked on
 * `record->started` with no timeout, so it would wait for the life of the
 * process.  Publishing a failure to it is not available either, because
 * `record` and this thread's stack are one mapping and a clone() that returns
 * an error makes musl unmap it while this thread is still running there.
 * Taking the process down is the only outcome that cannot wedge the creator. */
static _Noreturn void lpr_clone_thread_bootstrap_abort(
    const char *stage, int64_t status)
{
    lpr_thread_bootstrap_log("abort", stage, status);
    (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_PROCESS_EXIT, 127);
    for (;;) {
    }
}

const struct lpr_linux_user_frame *lpr_clone_thread_bootstrap(lpr_thread_record_t *record)
{
    lpr_entry_stack_initialize_current();
    const int64_t raw_tid = lpr_linux_gettid();
    if (record == 0 || raw_tid < 0 || raw_tid > UINT32_MAX) {
        lpr_clone_thread_bootstrap_abort("gettid", raw_tid);
    }
    const uint32_t tid = (uint32_t)raw_tid;
    lpr_signal_thread_state_t *signal_state = lpr_signal_thread_state_current();
    /* Before anything the guest can observe: the creator's seccomp state. */
    lpr_seccomp_clone_adopt(&record->seccomp);
    const int64_t registration_status = lpr_linux_register_thread_signal_runtime(signal_state, 0);
    if (registration_status != 0)
        lpr_clone_thread_bootstrap_abort("signal-scratch", registration_status);
    lpr_linux_fault_runtime_init();
    lpr_linux_register_thread_signal_hint(signal_state);
    const pacha_fd_t signal_fd = lpr_thread_open_signal_fd();
    if (signal_fd < 0) {
        lpr_clone_thread_bootstrap_abort("signal-capability", signal_fd);
    }
    signal_state->mask = record->signal_mask;
    const int64_t mask_status = lpr_linux_sync_native_signal_mask();
    if (mask_status != 0) {
        /* Best effort: a thread carrying a stale native mask is a far smaller
         * fault than never letting its creator return from clone(). */
        lpr_thread_bootstrap_log("degraded", "signal-mask", mask_status);
    }
    lpr_state_lock(&lpr_state.threads.lock_word);
    record->signal_fd = signal_fd;
    record->tid = tid;
    lpr_state_unlock(&lpr_state.threads.lock_word);
    const uint32_t guest_tid = (uint32_t)lpr_translate_tid(tid);
    if ((record->clone_flags & LPR_CLONE_PARENT_SETTID) != 0) {
        __atomic_store_n(record->parent_tid, guest_tid, __ATOMIC_RELEASE);
    }
    if ((record->clone_flags & LPR_CLONE_CHILD_SETTID) != 0) {
        __atomic_store_n(record->child_tid, guest_tid, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&record->started, 1u, __ATOMIC_RELEASE);
    (void)lpr_pacha_syscall2(
        PACHAOS_SYSCALL_FUTEX_WAKE,
        (uint64_t)(uintptr_t)&record->started,
        1u);
    while (__atomic_load_n(&record->parent_ready, __ATOMIC_ACQUIRE) == 0u) {
        (void)lpr_pacha_syscall4(
            PACHAOS_SYSCALL_FUTEX_WAIT,
            (uint64_t)(uintptr_t)&record->parent_ready,
            0u,
            0u, PACHA_WAIT_UNINTERRUPTIBLE);
    }
    return record->return_frame;
}

static int64_t lpr_linux_clone_thread(
    const struct lpr_linux_user_frame *user_frame,
    uint64_t flags,
    uint64_t child_stack,
    uint64_t parent_tid,
    uint64_t child_tid,
    uint64_t tls)
{
    const uint64_t required_flags =
        LPR_CLONE_VM | LPR_CLONE_FS | LPR_CLONE_FILES |
        LPR_CLONE_SIGHAND | LPR_CLONE_THREAD | LPR_CLONE_SETTLS;
    const uint64_t allowed_flags =
        required_flags | LPR_CLONE_SYSVSEM | LPR_CLONE_PARENT_SETTID |
        LPR_CLONE_CHILD_SETTID | LPR_CLONE_CHILD_CLEARTID | LPR_CLONE_DETACHED;
    if (user_frame == 0 || (flags & 0xffu) != 0 ||
        (flags & required_flags) != required_flags ||
        (flags & ~allowed_flags) != 0 || child_stack < 32 || tls == 0 ||
        (((flags & LPR_CLONE_PARENT_SETTID) != 0) && parent_tid == 0) ||
        (((flags & (LPR_CLONE_CHILD_SETTID | LPR_CLONE_CHILD_CLEARTID)) != 0) && child_tid == 0))
    {
        return -LPR_LINUX_EINVAL;
    }
    const int ensure_status = lpr_thread_ensure_current_record();
    if (ensure_status != 0) {
        return ensure_status;
    }
    const int signal_reservation_status = lpr_signal_thread_reserve_start();
    if (signal_reservation_status != 0) {
        return signal_reservation_status;
    }

    /* Resume the syscall with RAX=0 and the caller's child RSP. Registers and
     * stack words belong to the caller: musl and glibc store their pthread
     * function/argument differently. Keep registry metadata outside that stack
     * so normal child calls cannot overwrite it; thread exit owns its page. */
    const int64_t allocation = lpr_pacha_syscall6(PACHAOS_SYSCALL_MMAP,
        0, 0, LPR_THREAD_LAUNCH_BYTES, PACHAOS_PROT_READ | PACHAOS_PROT_WRITE,
        PACHAOS_MMAP_PRIVATE | PACHAOS_MMAP_ANONYMOUS, 0);
    if (allocation < 4096) {
        lpr_signal_thread_release_start_reservation();
        return lpr_pacha_status_to_errno(allocation);
    }
    struct lpr_thread_launch *launch = (void *)(uintptr_t)allocation;
    lpr_thread_record_t *record = &launch->record;
    lpr_memset(record, 0, sizeof(*record));
    record->allocation = (uint64_t)allocation;
    record->return_frame = &launch->frame;
    lpr_memcpy(&launch->frame, user_frame, sizeof(launch->frame));
    if (user_frame->fp_state != 0) {
        lpr_memcpy(launch->fp_state, (const void *)(uintptr_t)user_frame->fp_state,
            sizeof(launch->fp_state));
        launch->frame.fp_state = (uint64_t)(uintptr_t)launch->fp_state;
    }
    launch->frame.rsp = child_stack;
    const uint64_t launch_stack = lpr_entry_stack_acquire_bootstrap() - 16u;
    *(lpr_thread_record_t **)(uintptr_t)launch_stack = record;
    record->clone_flags = flags;
    record->signal_mask = lpr_linux_signal_mask;
    record->parent_tid = (volatile uint32_t *)(uintptr_t)parent_tid;
    if ((flags & (LPR_CLONE_CHILD_SETTID | LPR_CLONE_CHILD_CLEARTID)) != 0) {
        record->child_tid = (volatile uint32_t *)(uintptr_t)child_tid;
    }

    const uint64_t thread_rights =
        PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_WAIT | PACHA_FD_RIGHT_CLOSE |
        PACHA_FD_RIGHT_KILL | PACHA_FD_RIGHT_START;
    const int64_t thread_fd = lpr_pacha_syscall6(
        PACHAOS_SYSCALL_THREAD_CREATE,
        PACHAOS_PROCESS_SELF_FD,
        (uint64_t)(uintptr_t)lpr_clone_thread_entry,
        launch_stack,
        0,
        tls,
        thread_rights);
    if (thread_fd < 16) {
        lpr_entry_stack_release_bootstrap();
        (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_MUNMAP, allocation, LPR_THREAD_LAUNCH_BYTES);
        lpr_signal_thread_release_start_reservation();
        return lpr_pacha_status_to_errno(thread_fd);
    }

    lpr_seccomp_clone_begin(&record->seccomp);
    lpr_thread_record_add(record);
    lpr_thread_count_start();
    const int64_t start_status = lpr_pacha_syscall1(
        PACHAOS_SYSCALL_THREAD_START,
        (uint64_t)(uint32_t)thread_fd);
    if (start_status != 0) {
        lpr_entry_stack_release_bootstrap();
        (void)lpr_pacha_syscall2(
            PACHAOS_SYSCALL_THREAD_KILL,
            (uint64_t)(uint32_t)thread_fd,
            1u);
        lpr_state_lock(&lpr_state.threads.lock_word);
        (void)lpr_thread_record_remove(record);
        lpr_state_unlock(&lpr_state.threads.lock_word);
        lpr_thread_count_start_failed();
        lpr_seccomp_clone_abort(&record->seccomp);
        lpr_signal_thread_release_start_reservation();
        (void)lpr_pacha_syscall1(
            PACHAOS_SYSCALL_FD_CLOSE,
            (uint64_t)(uint32_t)thread_fd);
        (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_MUNMAP, allocation, LPR_THREAD_LAUNCH_BYTES);
        return lpr_pacha_status_to_errno(start_status);
    }
    (void)lpr_pacha_syscall1(
        PACHAOS_SYSCALL_FD_CLOSE,
        (uint64_t)(uint32_t)thread_fd);

    while (__atomic_load_n(&record->started, __ATOMIC_ACQUIRE) == 0u) {
        (void)lpr_pacha_syscall4(
            PACHAOS_SYSCALL_FUTEX_WAIT,
            (uint64_t)(uintptr_t)&record->started,
            0u,
            0u, PACHA_WAIT_UNINTERRUPTIBLE);
    }
    const uint32_t tid = record->tid;
    __atomic_store_n(&record->parent_ready, 1u, __ATOMIC_RELEASE);
    (void)lpr_pacha_syscall2(
        PACHAOS_SYSCALL_FUTEX_WAKE,
        (uint64_t)(uintptr_t)&record->parent_ready,
        1u);
    return lpr_translate_tid(tid);
}

int64_t lpr_linux_clone(uint64_t flags, uint64_t child_stack, uint64_t parent_tid, uint64_t child_tid, uint64_t tls)
{
    return lpr_linux_clone_frame(
        lpr_current_linux_user_frame(),
        flags,
        child_stack,
        parent_tid,
        child_tid,
        tls);
}

static int lpr_clone_pidfd_writable(uint64_t address)
{
    if (!lpr_user_range_plausible(address, sizeof(int32_t))) return 0;
    const uint64_t end = address + sizeof(int32_t);
    while (address < end) {
        pacha_vm_mapping_info_t vm;
        if (lpr_pacha_syscall3(PACHAOS_SYSCALL_VM_QUERY, address,
                (uint64_t)(uintptr_t)&vm, sizeof(vm)) ||
            vm.start > address || vm.size > UINT64_MAX - vm.start ||
            vm.start + vm.size <= address || !(vm.prot & PACHAOS_PROT_WRITE))
            return 0;
        address = vm.start + vm.size;
    }
    return 1;
}

static int64_t lpr_linux_clone_frame_impl(const struct lpr_linux_user_frame *user_frame, uint64_t flags, uint64_t child_stack, uint64_t parent_tid, uint64_t child_tid, uint64_t tls)
{
    lpr_trace_clone_args(flags, child_stack, parent_tid, child_tid);
    const int64_t namespace_status = lpr_linux_clone_namespace_guard(flags);
    if (namespace_status != 0) {
        return namespace_status;
    }
    const uint64_t signal = flags & 0xffu;
    const uint64_t known_process_flags = LPR_CLONE_VM | LPR_CLONE_VFORK | LPR_CLONE_PIDFD |
        LPR_CLONE_PARENT_SETTID | LPR_CLONE_CHILD_SETTID | LPR_CLONE_CHILD_CLEARTID;
    if ((flags & LPR_CLONE_THREAD) != 0) {
        return lpr_linux_clone_thread(user_frame, flags, child_stack, parent_tid, child_tid, tls);
    }
    if (signal != 0 && signal != 17u) {
        return -LPR_LINUX_EINVAL;
    }
    if ((flags & ~(known_process_flags | 0xffull)) != 0) {
        return -LPR_LINUX_EINVAL;
    }
    if (user_frame == 0) {
        return -LPR_LINUX_ENOSYS;
    }
    const int want_pidfd = (flags & LPR_CLONE_PIDFD) != 0;
    if (want_pidfd) {
        /* x86-64 clone reuses parent_tid to return a pidfd. */
        if (flags & LPR_CLONE_PARENT_SETTID) return -LPR_LINUX_EINVAL;
        if (!lpr_clone_pidfd_writable(parent_tid)) return -LPR_LINUX_EFAULT;
    }
    struct lpr_linux_user_frame child_frame;
    lpr_memcpy(&child_frame, user_frame, sizeof(child_frame));
    if (child_stack != 0) {
        child_frame.rsp = child_stack;
    }
    lpr_linux_process_state_init();
    if (want_pidfd && !lpr_supervisor_enabled) return -LPR_LINUX_ENOSYS;
    filed_exec_path_t fork_snapshot;
    lpr_memset(&fork_snapshot, 0, sizeof(fork_snapshot));
    lpr_exec_transaction_t fork_transaction;
    lpr_memset(&fork_transaction, 0, sizeof(fork_transaction));
    fork_transaction.manifest_fd = -1;
    const int manifest_status =
        lpr_prepare_fork_manifest(&fork_snapshot, &fork_transaction);
    if (manifest_status != 0) {
        lpr_destroy_exec_transaction(&fork_transaction);
        return lpr_fork_fail("manifest", manifest_status);
    }
    const int fork_prepare_status =
        lpr_fork_transaction_prepare(&fork_transaction);
    if (fork_prepare_status != 0) {
        lpr_destroy_exec_transaction(&fork_transaction);
        return lpr_fork_fail("transaction_prepare", fork_prepare_status);
    }
    int32_t child_pid = 0;
    uint64_t child_token = 0;
    if (lpr_supervisor_enabled) {
        void *page = 0;
        const pacha_fd_t page_fd = lpr_create_standalone_wire_page(&page);
        if (page_fd < 0) {
            lpr_destroy_exec_transaction(&fork_transaction);
            return lpr_fork_fail("wire_page", page_fd);
        }
        lpr_memset(page, 0, PACHA_SERVICE_PAGE_BYTES);
        lprs_fork_t *fork_req = (lprs_fork_t *)lpr_supervisor_payload(page);
        fork_req->parent_token = lpr_supervisor_token;
        const int64_t fork_status = lpr_process_client_call_with_reply_fd(
            &lpr_request_id, lpr_pacha_status_to_errno,
            LPRS_OP_PROCESS_FORK_BEGIN,
            page_fd,
            page,
            sizeof(lprs_token_request_t),
            -1,
            0, &fork_transaction.supervisor_bootstrap_fd);
        if (fork_status == 0 &&
            fork_req->child_pid != 0 &&
            fork_req->child_pid <= INT32_MAX &&
            fork_req->child_token != 0 && fork_transaction.supervisor_bootstrap_fd >= 16)
        {
            child_pid = (int32_t)fork_req->child_pid;
            child_token = fork_req->child_token;
        }
        lpr_destroy_standalone_wire_page(page_fd, page);
        if (fork_status != 0) {
            lpr_destroy_exec_transaction(&fork_transaction);
            return lpr_fork_fail("supervisor_begin", fork_status);
        }
        if (child_pid <= 0 || child_token == 0) {
            if (child_token != 0) {
                (void)lpr_supervisor_call_token(
                    LPRS_OP_PROCESS_FORK_CANCEL, child_token, -1, 0);
            }
            lpr_destroy_exec_transaction(&fork_transaction);
            return lpr_fork_fail("supervisor_reply", -LPR_LINUX_EIO);
        }
    } else {
        child_pid = lpr_linux_alloc_child_pid();
        if (child_pid <= 0) {
            lpr_destroy_exec_transaction(&fork_transaction);
            return -LPR_LINUX_EAGAIN;
        }
    }
    lpr_linux_pending_child_pid = child_pid;
    lpr_linux_pending_child_ppid = lpr_linux_current_pid;
    lpr_linux_pending_child_sid = lpr_linux_current_sid;
    lpr_linux_pending_child_pgrp = lpr_linux_current_pgrp;
    lpr_supervisor_pending_child_token = child_token;
    lpr_trace_clone_frame("before_syscall", &child_frame, 0);
    uint64_t child_process_rights =
        PACHA_FD_RIGHT_INSPECT |
        PACHA_FD_RIGHT_WAIT |
        PACHA_FD_RIGHT_POLL |
        PACHA_FD_RIGHT_CLOSE |
        PACHA_FD_RIGHT_KILL;
    if (lpr_supervisor_enabled) {
        child_process_rights |= PACHA_FD_RIGHT_TRANSFER;
    }
    struct lpr_linux_user_frame native_child_frame;
    lpr_memcpy(
        &lpr_fork_child_return_frame, &child_frame, sizeof(child_frame));
    lpr_memcpy(&native_child_frame, &child_frame, sizeof(child_frame));
    native_child_frame.rip = (uint64_t)(uintptr_t)lpr_fork_child_entry;
    native_child_frame.rsp = (uint64_t)(uintptr_t)(
        lpr_fork_child_stack + sizeof(lpr_fork_child_stack));
    lpr_fork_child_transaction = &fork_transaction;
    /* Acquire input first: a live lease may enter native VM/identity paths.
     * Snapshot its page/FD pair only after its reply and release complete. */
    lpr_input_wire_fork_lock();
    lpr_mlock_fork_lock();
    lpr_clock_fork_lock();
    lpr_thread_page_fork_lock();
    lpr_unix_cache_fork_lock();
    lpr_fs_control_fork_lock();
    lpr_drm_mapping_fork_lock();
#if LPR_ISOLATION_ENABLED
    lpr_isolation_rwx_fork_lock();
#endif
    /* Child reconstruction may discard post-snapshot entries. Copy only a
     * coherent table, never an allocator's half-published record. The child
     * resets this inherited lock before committing its prepared snapshot. */
    lpr_fd_table_lock(&lpr_control_fd_table);
    // Last userland lock before native VM snapshot: stack allocation and
    // withdrawal cannot leave a copied raw VA referring to reused memory.
    lpr_state_lock(&lpr_state.signal.fault_registry_lock);
    lpr_signal_thread_state_fork_prepare();
    lpr_seccomp_fork_lock();
    const int64_t ret = lpr_pacha_syscall3(
        PACHAOS_SYSCALL_PROCESS_CLONE,
        child_process_rights,
        PACHA_PROCESS_CLONE_CURRENT_THREAD | PACHA_PROCESS_CLONE_USER_FRAME,
        (uint64_t)(uintptr_t)&native_child_frame);
    lpr_seccomp_fork_unlock();
    lpr_state_unlock(&lpr_state.signal.fault_registry_lock);
    lpr_fd_table_unlock(&lpr_control_fd_table);
#if LPR_ISOLATION_ENABLED
    lpr_isolation_rwx_fork_unlock();
#endif
    lpr_drm_mapping_fork_unlock();
    lpr_fs_control_fork_unlock();
    lpr_unix_cache_fork_unlock();
    lpr_thread_page_fork_unlock();
    lpr_clock_fork_unlock();
    lpr_mlock_vm_end();
    lpr_input_wire_fork_unlock();
    lpr_fork_child_transaction = 0;
    lpr_trace_clone_frame("after_syscall", &child_frame, ret);
    if (ret >= 16) {
        lpr_trace_process_event("clone_parent", flags, child_stack, ret);
        int reg_status = 0;
        /* Allocate the pidfd in the parent after the native snapshot so the
         * child never inherits it, and before registering the still-blocked
         * child so an allocation failure can cancel the fork. */
        const int64_t pidfd = want_pidfd ? lpr_linux_pidfd_open((uint64_t)child_pid, 0) : -1;
        if (want_pidfd && pidfd < 0) {
            reg_status = (int)pidfd;
        } else if (want_pidfd && !lpr_clone_pidfd_writable(parent_tid)) {
            reg_status = -LPR_LINUX_EFAULT;
        } else if (lpr_supervisor_enabled && child_token != 0) {
            const int64_t supervisor_status = lpr_supervisor_call_token(
                LPRS_OP_PROCESS_FORK_PARENT_REGISTER,
                child_token,
                (int)(uint32_t)ret,
                0);
            reg_status = supervisor_status == 0 ? 0 : (int)supervisor_status;
        } else {
            reg_status = lpr_linux_process_register(
                child_pid,
                lpr_linux_current_pid,
                lpr_linux_current_sid,
                lpr_linux_current_pgrp,
                (int)(uint32_t)ret);
        }
        lpr_linux_pending_child_pid = 0;
        lpr_linux_pending_child_ppid = 0;
        lpr_linux_pending_child_sid = 0;
        lpr_linux_pending_child_pgrp = 0;
        lpr_supervisor_pending_child_token = 0;
        if (reg_status != 0) {
            if (pidfd >= 0) (void)lpr_linux_close((uint64_t)pidfd);
            (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_PROCESS_KILL, (uint64_t)(uint32_t)ret, 1);
            (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, (uint64_t)(uint32_t)ret);
            if (lpr_supervisor_enabled && child_token != 0) {
                (void)lpr_supervisor_call_token(
                    LPRS_OP_PROCESS_FORK_CANCEL, child_token, -1, 0);
            }
            lpr_destroy_exec_transaction(&fork_transaction);
            return lpr_fork_fail("parent_register", reg_status);
        }
        const int commit_status =
            lpr_fork_transaction_commit_parent(&fork_transaction);
        if (commit_status != 0) {
            if (pidfd >= 0) (void)lpr_linux_close((uint64_t)pidfd);
            (void)lpr_pacha_syscall2(
                PACHAOS_SYSCALL_PROCESS_KILL,
                (uint64_t)(uint32_t)ret,
                1);
            lpr_destroy_exec_transaction(&fork_transaction);
            return lpr_fork_fail("transaction_commit", commit_status);
        }
        if (lpr_supervisor_enabled && child_token != 0) {
            (void)lpr_pacha_syscall1(
                PACHAOS_SYSCALL_FD_CLOSE,
                (uint64_t)(uint32_t)ret);
        }
        lpr_destroy_exec_transaction(&fork_transaction);
        if (want_pidfd) {
            const int32_t guest_pidfd = (int32_t)pidfd;
            lpr_memcpy((void *)(uintptr_t)parent_tid, &guest_pidfd, sizeof(guest_pidfd));
        }
        return (int64_t)child_pid;
    }
    lpr_trace_process_event("clone_error", flags, child_stack, ret);
    if (lpr_supervisor_enabled && child_token != 0) {
        (void)lpr_supervisor_call_token(
            LPRS_OP_PROCESS_FORK_CANCEL, child_token, -1, 0);
    }
    lpr_destroy_exec_transaction(&fork_transaction);
    lpr_linux_pending_child_pid = 0;
    lpr_linux_pending_child_ppid = 0;
    lpr_linux_pending_child_sid = 0;
    lpr_linux_pending_child_pgrp = 0;
    lpr_supervisor_pending_child_token = 0;
    return lpr_fork_fail(
        "native_clone",
        ret == 0 ? -LPR_LINUX_EIO : lpr_pacha_status_to_errno(ret));
}

int64_t lpr_linux_clone_frame(const struct lpr_linux_user_frame *user_frame, uint64_t flags, uint64_t child_stack, uint64_t parent_tid, uint64_t child_tid, uint64_t tls)
{
    /* Also serialize launch-page publication/reclamation with native fork;
     * its child must be able to reclaim a complete copied registry. */
    lpr_state_lock(&lpr_process_fork_lock);
    if (!(flags & LPR_CLONE_THREAD)) lpr_shm_mapping_lock();
    const int64_t result = lpr_linux_clone_frame_impl(
        user_frame, flags, child_stack, parent_tid, child_tid, tls);
    if (!(flags & LPR_CLONE_THREAD)) lpr_shm_mapping_unlock();
    lpr_state_unlock(&lpr_process_fork_lock);
    return result;
}

int64_t lpr_linux_fork(void)
{
    return lpr_linux_clone(17u, 0, 0, 0, 0);
}

int64_t lpr_linux_vfork(void)
{
    return lpr_linux_clone(0x4000ull | 0x100ull | 17u, 0, 0, 0, 0);
}

int64_t lpr_linux_getpid(void)
{
    lpr_linux_process_state_init();
    return lpr_linux_current_pid;
}

int64_t lpr_linux_getppid(void)
{
    lpr_linux_process_state_init();
    return lpr_linux_current_ppid;
}

int64_t lpr_linux_getpgrp(void)
{
    lpr_linux_process_state_init();
    return lpr_linux_current_pgrp;
}

int64_t lpr_linux_getpgid(uint64_t pid_raw)
{
    lpr_linux_process_state_init();
    const int32_t pid = (int32_t)(int64_t)pid_raw;
    if (pid < 0) {
        return -LPR_LINUX_EINVAL;
    }
    if (lpr_supervisor_enabled) {
        void *page = 0;
        const pacha_fd_t page_fd = lpr_create_standalone_wire_page(&page);
        if (page_fd < 0) {
            return page_fd;
        }
        lpr_memset(page, 0, PACHA_SERVICE_PAGE_BYTES);
        lprs_pid_op_t *op = (lprs_pid_op_t *)lpr_supervisor_payload(page);
        op->token = lpr_supervisor_token;
        op->pid = pid;
        const int64_t status = lpr_supervisor_call(
            LPRS_OP_PROCESS_GETPGID,
            page_fd,
            page,
            sizeof(*op),
            -1,
            0);
        const int64_t result = status == 0 ? (int64_t)op->result : status;
        lpr_destroy_standalone_wire_page(page_fd, page);
        return result;
    }
    if (pid == 0 || pid == lpr_linux_current_pid) {
        return lpr_linux_current_pgrp;
    }
    lpr_linux_process_entry_t *entry = lpr_linux_process_find(pid);
    return entry != 0 ? entry->linux_pgrp : -LPR_LINUX_ESRCH;
}

int64_t lpr_linux_setpgid(uint64_t pid_raw, uint64_t pgid_raw)
{
    lpr_linux_process_state_init();
    const int32_t pid = (int32_t)(int64_t)pid_raw;
    int32_t pgid = (int32_t)(int64_t)pgid_raw;
    if (pid < 0 || pgid < 0) {
        return -LPR_LINUX_EINVAL;
    }
    if (lpr_supervisor_enabled) {
        void *page = 0;
        const pacha_fd_t page_fd = lpr_create_standalone_wire_page(&page);
        if (page_fd < 0) {
            return page_fd;
        }
        lpr_memset(page, 0, PACHA_SERVICE_PAGE_BYTES);
        lprs_pid_op_t *op = (lprs_pid_op_t *)lpr_supervisor_payload(page);
        op->token = lpr_supervisor_token;
        op->pid = pid;
        op->value = pgid;
        const int64_t status = lpr_supervisor_call(
            LPRS_OP_PROCESS_SETPGID,
            page_fd,
            page,
            sizeof(*op),
            -1,
            0);
        if (status == 0 && (pid == 0 || pid == lpr_linux_current_pid)) {
            lpr_linux_current_pgrp = (int32_t)op->result;
        }
        lpr_destroy_standalone_wire_page(page_fd, page);
        return status;
    }
    const int32_t target_pid = pid == 0 ? lpr_linux_current_pid : pid;
    if (pgid == 0) {
        pgid = target_pid;
    }
    if (target_pid == lpr_linux_current_pid) {
        lpr_linux_current_pgrp = pgid;
        return 0;
    }
    lpr_linux_process_entry_t *entry = lpr_linux_process_find(target_pid);
    if (entry == 0) {
        return -LPR_LINUX_ESRCH;
    }
    entry->linux_pgrp = pgid;
    return 0;
}

int64_t lpr_linux_setsid(void)
{
    lpr_linux_process_state_init();
    if (lpr_supervisor_enabled) {
        void *page = 0;
        const pacha_fd_t page_fd = lpr_create_standalone_wire_page(&page);
        if (page_fd < 0) {
            return page_fd;
        }
        lpr_memset(page, 0, PACHA_SERVICE_PAGE_BYTES);
        lprs_pid_op_t *op = (lprs_pid_op_t *)lpr_supervisor_payload(page);
        op->token = lpr_supervisor_token;
        const int64_t status = lpr_supervisor_call(
            LPRS_OP_PROCESS_SETSID,
            page_fd,
            page,
            sizeof(*op),
            -1,
            0);
        if (status == 0) {
            lpr_linux_current_sid = (int32_t)op->result;
            lpr_linux_current_pgrp = lpr_linux_current_pid;
        }
        lpr_destroy_standalone_wire_page(page_fd, page);
        return status == 0 ? lpr_linux_current_sid : status;
    }
    if (lpr_linux_current_pgrp == lpr_linux_current_pid) {
        return -LPR_LINUX_EPERM;
    }
    lpr_linux_current_sid = lpr_linux_current_pid;
    lpr_linux_current_pgrp = lpr_linux_current_pid;
    return lpr_linux_current_sid;
}

int64_t lpr_linux_getsid(uint64_t pid_raw)
{
    lpr_linux_process_state_init();
    const int32_t pid = (int32_t)(int64_t)pid_raw;
    if (pid < 0) {
        return -LPR_LINUX_EINVAL;
    }
    if (lpr_supervisor_enabled) {
        void *page = 0;
        const pacha_fd_t page_fd = lpr_create_standalone_wire_page(&page);
        if (page_fd < 0) {
            return page_fd;
        }
        lpr_memset(page, 0, PACHA_SERVICE_PAGE_BYTES);
        lprs_pid_op_t *op = (lprs_pid_op_t *)lpr_supervisor_payload(page);
        op->token = lpr_supervisor_token;
        op->pid = pid;
        const int64_t status = lpr_supervisor_call(
            LPRS_OP_PROCESS_GETSID,
            page_fd,
            page,
            sizeof(*op),
            -1,
            0);
        const int64_t result = status == 0 ? (int64_t)op->result : status;
        lpr_destroy_standalone_wire_page(page_fd, page);
        return result;
    }
    if (pid == 0 || pid == lpr_linux_current_pid) {
        return lpr_linux_current_sid;
    }
    lpr_linux_process_entry_t *entry = lpr_linux_process_find(pid);
    return entry != 0 ? entry->linux_sid : -LPR_LINUX_ESRCH;
}

static int64_t lpr_linux_exec(uint64_t path_raw, uint64_t argv_raw,
                              uint64_t envp_raw, uint64_t variant_raw);

int64_t lpr_linux_prctl(uint64_t option,
                        uint64_t arg2,
                        uint64_t arg3,
                        uint64_t arg4,
                        uint64_t arg5)
{
    if (option == PACHA_PR_EXEC_LPR) {
        return lpr_linux_exec(arg2, arg3, arg4, arg5);
    }
#if LPR_ISOLATION_ENABLED
    /* PR_GET_SECCOMP, PR_SET_SECCOMP. Without isolation these stay EINVAL
     * (lpr_linux_prctl_compat), as on a kernel without CONFIG_SECCOMP. */
    if (option == 21u) return lpr_seccomp_prctl_get();
    if (option == 22u) return lpr_seccomp_prctl_set(arg2, arg3);
#endif
    if (option == LPR_PR_SET_PDEATHSIG) {
        lpr_signal_source_diag("prctl-pdeathsig", (uint32_t)arg2, 0, 0);
    }
    if (option != LPR_PR_SET_PDEATHSIG && option != LPR_PR_GET_PDEATHSIG) {
        return lpr_linux_prctl_compat(option, arg2, arg3, arg4, arg5);
    }
    /* These prctl operations consume arg2 only; variadic callers may leave
     * the remaining argument registers unspecified. */
    if (option == LPR_PR_SET_PDEATHSIG && arg2 > LPR_LINUX_SIGNAL_MAX) {
        return -LPR_LINUX_EINVAL;
    }
    if (option == LPR_PR_GET_PDEATHSIG && arg2 == 0) {
        return -LPR_LINUX_EFAULT;
    }

    lpr_linux_process_state_init();
    if (!lpr_supervisor_enabled) {
        /* Parent-death notification needs the process-lifecycle owner.  Do not
         * claim success when the supervisor is unavailable. */
        return -LPR_LINUX_ENOSYS;
    }

    void *page = 0;
    const pacha_fd_t page_fd = lpr_create_standalone_wire_page(&page);
    if (page_fd < 0) {
        return page_fd;
    }
    lpr_memset(page, 0, PACHA_SERVICE_PAGE_BYTES);
    lprs_pdeathsig_t *request =
        (lprs_pdeathsig_t *)lpr_supervisor_payload(page);
    request->token = lpr_supervisor_token;
    if (option == LPR_PR_SET_PDEATHSIG) {
        request->signal = arg2;
    }
    const int64_t status = lpr_supervisor_call(
        option == LPR_PR_SET_PDEATHSIG ?
            LPRS_OP_PROCESS_SET_PDEATHSIG :
            LPRS_OP_PROCESS_GET_PDEATHSIG,
        page_fd,
        page,
        sizeof(*request),
        -1,
        0);
    if (status == 0 && option == LPR_PR_GET_PDEATHSIG) {
        *(int *)(uintptr_t)arg2 = (int)request->result;
    }
    lpr_destroy_standalone_wire_page(page_fd, page);
    return status;
}

int64_t lpr_linux_kill(uint64_t pid_raw, uint64_t sig_raw)
{
    lpr_linux_process_state_init();
    const int32_t pid = (int32_t)(int64_t)pid_raw;
    const uint32_t sig = (uint32_t)sig_raw;
    lpr_signal_source_diag("kill", sig, (uint64_t)(int64_t)pid, 0);
    if (sig > LPR_LINUX_SIGNAL_MAX) {
        return -LPR_LINUX_EINVAL;
    }
    if (lpr_supervisor_enabled) {
        const int64_t status = lpr_supervisor_kill_pid(pid, sig, 0);
        const int targets_current =
            pid == -1 ||
            pid == 0 ||
            pid == lpr_linux_current_pid ||
            (pid < -1 && lpr_linux_current_pgrp == -pid);
        if (status == 0 && targets_current && sig != 0) {
            const int64_t signal_status = lpr_linux_dispatch_pending_signals();
            return signal_status != 0 ? signal_status : 0;
        }
        return status;
    }
    if (pid == 0) {
        const int64_t status = lpr_linux_signal_pgrp(lpr_linux_current_pgrp, sig);
        if (status == 0) {
            const int64_t signal_status = lpr_linux_dispatch_pending_signals();
            return signal_status != 0 ? signal_status : 0;
        }
        return status;
    }
    if (pid < -1) {
        const int64_t status = lpr_linux_signal_pgrp(-pid, sig);
        if (status == 0) {
            const int64_t signal_status = lpr_linux_dispatch_pending_signals();
            return signal_status != 0 ? signal_status : 0;
        }
        return status;
    }
    if (pid == -1) {
        int delivered = 0;
        if (sig != 0) {
            lpr_linux_queue_signal(sig);
            (void)lpr_linux_dispatch_pending_signals();
        }
        delivered = 1;
        for (uint64_t i = 0; i < LPR_LINUX_PROCESS_TABLE_SIZE; i++) {
            lpr_linux_process_entry_t *entry = &lpr_linux_processes[i];
            if (!entry->active || entry->process_fd < 16) {
                continue;
            }
            if (sig != 0) {
                (void)lpr_linux_signal_process_fd(entry->process_fd, sig);
            }
            delivered = 1;
        }
        return delivered ? 0 : -LPR_LINUX_ESRCH;
    }
    if (pid == lpr_linux_current_pid) {
        if (sig != 0) {
            lpr_linux_queue_signal(sig);
            return lpr_linux_dispatch_pending_signals();
        }
        return 0;
    }
    lpr_linux_process_entry_t *entry = lpr_linux_process_find(pid);
    if (entry == 0) {
        return -LPR_LINUX_ESRCH;
    }
    return sig == 0 ? 0 : lpr_linux_signal_process_fd(entry->process_fd, sig);
}

int64_t lpr_linux_tkill(uint64_t tid_raw, uint64_t sig_raw)
{
    const int64_t tid = lpr_translate_tid((int64_t)tid_raw);
    const uint32_t sig = (uint32_t)sig_raw;
    const struct lpr_linux_user_frame *frame = lpr_current_linux_user_frame();
    lpr_signal_source_diag(
        "tkill", sig, tid_raw, frame != 0 ? frame->rip : 0);
    if (tid <= 0 || tid > UINT32_MAX || sig_raw > LPR_LINUX_SIGNAL_MAX) {
        return -LPR_LINUX_EINVAL;
    }

    const int64_t current_tid = lpr_linux_gettid();
    if (current_tid < 0) {
        return current_tid;
    }
    if (tid != current_tid) {
        lpr_state_lock(&lpr_state.threads.lock_word);
        lpr_thread_record_t *record = lpr_thread_record_find((uint32_t)tid);
        if (record == NULL) {
            lpr_state_unlock(&lpr_state.threads.lock_word);
            return -LPR_LINUX_ESRCH;
        }
        if (sig == 0 || sig == LPR_LINUX_SIGKILL) {
            lpr_state_unlock(&lpr_state.threads.lock_word);
            /* SIGKILL terminates the entire thread group, even for tkill. */
            return sig == 0 ? 0 : lpr_linux_kill(lpr_linux_getpid(), sig);
        }
        const int64_t status = lpr_pacha_syscall2(
            PACHAOS_SYSCALL_THREAD_SIGNAL, record->signal_fd, sig);
        lpr_state_unlock(&lpr_state.threads.lock_word);
        return status == PACHAOS_SYSCALL_OK ? 0 : -LPR_LINUX_ESRCH;
    }
    if (sig == 0) {
        return 0;
    }
    lpr_linux_queue_signal(sig);
    return lpr_linux_dispatch_pending_signals();
}

int64_t lpr_linux_tgkill(uint64_t tgid_raw, uint64_t tid_raw, uint64_t sig_raw)
{
    const int64_t tgid = (int64_t)tgid_raw;
    const int64_t tid = (int64_t)tid_raw;
    lpr_signal_source_diag("tgkill", (uint32_t)sig_raw, tgid_raw, tid_raw);
    if (tgid <= 0 || tgid > INT32_MAX || tid <= 0 || tid > UINT32_MAX) {
        return -LPR_LINUX_EINVAL;
    }
    const int64_t current_pid = lpr_linux_getpid();
    if (current_pid < 0) {
        return current_pid;
    }
    if (tgid != current_pid) {
        return -LPR_LINUX_ESRCH;
    }
    return lpr_linux_tkill(tid_raw, sig_raw);
}

int64_t lpr_linux_rt_sigaction(uint64_t sig_raw, uint64_t act_raw, uint64_t oldact_raw, uint64_t sigsetsize)
{
    const uint64_t sig = sig_raw;
    if (sig == 0 || sig > LPR_LINUX_SIGNAL_MAX || sigsetsize != 8u) {
        return -LPR_LINUX_EINVAL;
    }
    lpr_linux_sigaction_record_t *slot = &lpr_linux_sigactions[sig];
    if (oldact_raw != 0) {
        lpr_memcpy((void *)(uintptr_t)oldact_raw, slot, sizeof(*slot));
    }
    if (act_raw != 0) {
        lpr_memcpy(slot, (const void *)(uintptr_t)act_raw, sizeof(*slot));
    }
    return 0;
}

int64_t lpr_linux_rt_sigprocmask(uint64_t how, uint64_t set_raw, uint64_t oldset_raw, uint64_t sigsetsize)
{
    if (sigsetsize != 8u) {
        return -LPR_LINUX_EINVAL;
    }
    if (oldset_raw != 0) {
        *(uint64_t *)(uintptr_t)oldset_raw = lpr_linux_signal_mask;
    }
    if (set_raw == 0) {
        return 0;
    }
    const uint64_t old_mask = lpr_linux_signal_mask;
    const uint64_t set = *(const uint64_t *)(uintptr_t)set_raw;
    int dispatch_pending = 0;
    switch (how) {
    case LPR_LINUX_SIG_BLOCK:
        lpr_linux_signal_mask |= set;
        lpr_linux_signal_mask &= ~lpr_linux_unblockable_signal_mask();
        break;
    case LPR_LINUX_SIG_UNBLOCK:
        lpr_linux_signal_mask &= ~set;
        lpr_linux_signal_mask &= ~lpr_linux_unblockable_signal_mask();
        dispatch_pending = 1;
        break;
    case LPR_LINUX_SIG_SETMASK:
        lpr_linux_signal_mask = set & ~lpr_linux_unblockable_signal_mask();
        dispatch_pending = 1;
        break;
    default:
        return -LPR_LINUX_EINVAL;
    }
    const int64_t sync_status = lpr_linux_sync_native_signal_mask();
    if (sync_status != 0) {
        lpr_linux_signal_mask = old_mask;
        (void)lpr_linux_sync_native_signal_mask();
        return sync_status;
    }
    return dispatch_pending ? lpr_linux_dispatch_pending_signals_with_result(0) : 0;
}

static int64_t lpr_linux_wait4_impl(uint64_t pid, uint64_t status_raw, uint64_t options, uint64_t rusage, unsigned *wait_not_ready, int nowait, uint32_t *child_uid)
{
    (void)rusage;
    if ((options & ~(LPR_LINUX_WNOHANG | LPR_LINUX_WUNTRACED | LPR_LINUX_WCONTINUED)) != 0) {
        return -LPR_LINUX_EINVAL;
    }
    lpr_linux_process_state_init();
    const int32_t requested = (int32_t)(int64_t)pid;
    lpr_trace_process_event("wait4_request", (uint64_t)(uint32_t)requested, options, 0);
    if (lpr_supervisor_enabled) {
        void *page = 0;
        const pacha_fd_t page_fd = lpr_create_standalone_wire_page(&page);
        if (page_fd < 0) {
            return page_fd;
        }
        lpr_memset(page, 0, PACHA_SERVICE_PAGE_BYTES);
        lprs_wait4_t *wait_req = (lprs_wait4_t *)lpr_supervisor_payload(page);
        wait_req->token = lpr_supervisor_token;
        wait_req->requested_pid = requested;
        wait_req->options = (options & LPR_LINUX_WNOHANG) |
            (nowait ? LPRS_WAIT4_WNOWAIT : 0);
        uint64_t packed_result = 0;
        const int64_t wait_status = lpr_supervisor_call(
            LPRS_OP_PROCESS_WAIT4,
            page_fd,
            page,
            sizeof(*wait_req),
            -1,
            &packed_result);
        int64_t result = 0;
        if ((wait_status == -LPR_LINUX_EAGAIN ||
             wait_status == -LPR_LINUX_EINTR) &&
            (options & LPR_LINUX_WNOHANG) == 0)
        {
            // The supervisor snapshot or its IPC wait can race SIGCHLD and
            // observe EAGAIN/EINTR before Linux signal policy has run.  Let
            // the common restart loop consume an ignored/default SIGCHLD and
            // issue wait4 again; a deliverable handler still turns the wait
            // into EINTR there as Linux requires.
            result = LPR_WAIT_RESTART_SYSCALL;
        } else if (wait_status == 0) {
            const uint32_t result_pid = LPRS_WAIT4_RESULT_PID(packed_result);
            const uint32_t wait_result_status = LPRS_WAIT4_RESULT_STATUS(packed_result);
            if (result_pid == 0) {
                result = 0;
            } else {
                if (status_raw != 0) {
                    *(int *)(uintptr_t)status_raw = (int)wait_result_status;
                }
                result = (int64_t)result_pid;
                if (child_uid != 0) *child_uid = wait_req->uid;
            }
        } else {
            result = wait_status;
        }
        lpr_destroy_standalone_wire_page(page_fd, page);
        return result;
    }
    lpr_linux_process_entry_t *selected = 0;
    for (uint64_t i = 0; i < LPR_LINUX_PROCESS_TABLE_SIZE; i++) {
        lpr_linux_process_entry_t *entry = &lpr_linux_processes[i];
        if (!entry->active || entry->process_fd < 16) {
            continue;
        }
        if (requested > 0 && entry->linux_pid != requested) {
            continue;
        }
        if (requested == 0 && entry->linux_pgrp != lpr_linux_current_pgrp) {
            continue;
        }
        if (requested < -1 && entry->linux_pgrp != -requested) {
            continue;
        }
        selected = entry;
        break;
    }
    if (selected == 0) {
        lpr_trace_process_event("wait4_nochild", (uint64_t)(uint32_t)requested, options, -LPR_LINUX_ECHILD);
        return -LPR_LINUX_ECHILD;
    }

    uint64_t exit_code = 0;
    int64_t status = 0;
    lpr_trace_process_event(
        "wait4_selected",
        (uint64_t)(uint32_t)selected->linux_pid,
        (uint64_t)(uint32_t)selected->process_fd,
        0);
    if ((options & LPR_LINUX_WNOHANG) != 0) {
        lpr_linux_pump_tty_signals();
        status = lpr_linux_try_wait_process_fd((uint64_t)(uint32_t)selected->process_fd, &exit_code);
        if (status == -LPR_LINUX_EAGAIN) {
            return 0;
        }
    } else {
        status = lpr_linux_wait_process_fd((uint64_t)(uint32_t)selected->process_fd, &exit_code, wait_not_ready);
    }
    if (status != 0) {
        return status;
    }
    if (status_raw != 0) {
        int *out_status = (int *)(uintptr_t)status_raw;
        *out_status = (int)((exit_code & 0xffu) << 8);
    }
    const int32_t linux_pid = selected->linux_pid;
    if (nowait) return (int64_t)linux_pid;
    (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, (uint64_t)(uint32_t)selected->process_fd);
    lpr_memset(selected, 0, sizeof(*selected));
    lpr_trace_process_event("wait4_reaped", (uint64_t)(uint32_t)linux_pid, exit_code & 0xffu, 0);
    return (int64_t)linux_pid;
}

int64_t lpr_linux_wait4(uint64_t pid, uint64_t status_raw, uint64_t options, uint64_t rusage, unsigned *wait_not_ready)
{
    return lpr_linux_wait4_impl(pid, status_raw, options, rusage, wait_not_ready, 0, 0);
}

int64_t lpr_linux_pidfd_open(uint64_t pid_raw, uint64_t flags)
{
    const int32_t pid = (int32_t)pid_raw;
    if (pid <= 0 || (flags & ~LPR_LINUX_O_NONBLOCK)) return -LPR_LINUX_EINVAL;
    if (!lpr_supervisor_enabled) return -LPR_LINUX_ENOSYS;
    void *page = 0;
    pacha_fd_t page_fd = lpr_create_standalone_wire_page(&page);
    if (page_fd < 0) return page_fd;
    lprs_process_lifetime_request_t *request = lpr_supervisor_payload(page);
    *request = (lprs_process_lifetime_request_t){ .token = lpr_supervisor_token, .pid = pid };
    uint64_t observed_pid = 0;
    pacha_fd_t observer = -1;
    int64_t status = lpr_process_client_call_with_reply_fd(&lpr_request_id,
        lpr_pacha_status_to_errno, LPRS_OP_PROCESS_LIFETIME, page_fd, page,
        sizeof(*request), -1, &observed_pid, &observer);
    lpr_destroy_standalone_wire_page(page_fd, page);
    if (status != 0) return status;
    if (observer < 16 || observed_pid != (uint64_t)pid) {
        if (observer >= 16) (void)lpr_close_native_fd_if_open(observer);
        return -LPR_LINUX_EIO;
    }
    const lpr_event_backend_t record = {
        .active = 1, .subtype = LPR_EVENT_BACKEND_PIDFD, .counter = observed_pid,
        .flags = flags | LPR_LINUX_O_RDWR, .wait_fd.raw = observer, .notify_fd.raw = -1,
    };
    int fd = lpr_fd_alloc_state(LPR_FD_OPS_EVENT, record.flags | LPR_LINUX_O_CLOEXEC,
        observed_pid, &record, sizeof(record));
    if (fd < 0) (void)lpr_close_native_fd_if_open(observer);
    return fd;
}

int64_t lpr_linux_waitid(uint64_t which, uint64_t id, uint64_t info_raw, uint64_t options, uint64_t rusage, unsigned *wait_not_ready)
{
    enum { WEXITED = 4u, WNOWAIT = 0x01000000u };
    if ((options & ~(LPR_LINUX_WNOHANG | WEXITED | WNOWAIT)) != 0 ||
        (options & WEXITED) == 0)
        return -LPR_LINUX_EINVAL;
    int64_t requested;
    int nonblocking_pidfd = 0;
    switch ((uint32_t)which) {
    case 0: requested = -1; break; /* P_ALL */
    case 1: /* P_PID */
        if (id == 0 || id > INT32_MAX) return -LPR_LINUX_EINVAL;
        requested = (int64_t)id;
        break;
    case 2: /* P_PGID; zero selects the caller's process group. */
        if (id > INT32_MAX) return -LPR_LINUX_EINVAL;
        requested = -(int64_t)id;
        break;
    case 3: { /* P_PIDFD */
        lpr_fd_pin_t pin;
        if (id > LPR_LINUX_FD_MAX || lpr_fd_table_pin(&lpr_control_fd_table, id, &pin))
            return -LPR_LINUX_EBADF;
        const lpr_event_backend_t *event = pin.state;
        if (pin.ops_id != LPR_FD_OPS_EVENT || !event || event->subtype != LPR_EVENT_BACKEND_PIDFD) {
            lpr_fd_unpin(&pin);
            return -LPR_LINUX_EBADF;
        }
        requested = event->counter;
        nonblocking_pidfd = (event->flags & LPR_LINUX_O_NONBLOCK) != 0;
        lpr_fd_unpin(&pin);
        break;
    }
    default: return -LPR_LINUX_EINVAL;
    }
    if (info_raw == 0 || !lpr_user_range_plausible(info_raw, 128u))
        return -LPR_LINUX_EFAULT;
    int status = 0;
    uint32_t uid = 0;
    const int64_t result = lpr_linux_wait4_impl((uint64_t)requested,
        (uint64_t)(uintptr_t)&status, (options & LPR_LINUX_WNOHANG) |
            (nonblocking_pidfd ? LPR_LINUX_WNOHANG : 0),
        rusage, wait_not_ready, (options & WNOWAIT) != 0, &uid);
    if (result < 0) return result;
    if (result == 0 && nonblocking_pidfd && !(options & LPR_LINUX_WNOHANG))
        return -LPR_LINUX_EAGAIN;
    int32_t *info = (int32_t *)(uintptr_t)info_raw;
    lpr_memset(info, 0, 128u);
    if (result != 0) {
        info[0] = 17; /* SIGCHLD */
        info[2] = (status & 0x7f) == 0 ? 1 : ((status & 0x80) ? 3 : 2);
        info[4] = (int32_t)result;
        info[5] = (int32_t)uid;
        info[6] = (status & 0x7f) == 0 ? (status >> 8) & 0xff : status & 0x7f;
    }
    return 0;
}

int64_t lpr_linux_execve(uint64_t path_raw, uint64_t argv_raw, uint64_t envp_raw)
{
    return lpr_linux_exec(path_raw, argv_raw, envp_raw, 0);
}

static int64_t lpr_linux_exec(uint64_t path_raw, uint64_t argv_raw,
                              uint64_t envp_raw, uint64_t variant_raw)
{
    const char *path = (const char *)(uintptr_t)path_raw;
    if (path == 0) {
        return -LPR_LINUX_EFAULT;
    }
    const uint64_t path_len = (uint64_t)lpr_strnlen(path, LPR_LINUX_PATH_MAX);
    if (path_len == 0 || path_len >= LPR_LINUX_PATH_MAX) {
        return -LPR_LINUX_ENAMETOOLONG;
    }

    filed_exec_path_t exec;
    lpr_memset(&exec, 0, sizeof(exec));
    exec.flags = FILED_EXEC_LINUX_LPR | FILED_EXEC_SELF;
    int status = lpr_exec_values_prepare(&exec, path, argv_raw, envp_raw, variant_raw);
    if (status) return status;
#if LPR_ISOLATION_ENABLED
    /* Only an isolated runtime enforces seccomp ("isolated" or
     * "isolated-<profile>", as the build names them). Refuse before the old
     * image gives anything up; the manifest check in the new image (which
     * an unisolated or older runtime fails) is the second line. */
    if (lpr_seccomp_prctl_get() != 0 && !filed_exec_string_ref_empty(exec.lpr_variant)) {
        const char *variant = filed_exec_string(&exec, exec.lpr_variant);
        const uint64_t length = exec.lpr_variant.length - 1u;
        const int isolated = variant && length >= 8u &&
            lpr_memcmp(variant, "isolated", 8u) == 0 &&
            (length == 8u || variant[8] == '-');
        if (!isolated) {
            lpr_exec_values_destroy(&exec);
            return -LPR_LINUX_EPERM;
        }
    }
#endif
    lpr_linux_process_state_init();
#if defined(LPR_BOOT_DIAGNOSTICS) && LPR_BOOT_DIAGNOSTICS
    lpr_boot_diagnostic_emit("exec-request", path_len, exec.argc, exec.envc, 0, 0);
#endif
#if (defined(LPR_EXEC_DIAG) && LPR_EXEC_DIAG) || \
    (defined(LPR_EXEC_PATH_DIAG) && LPR_EXEC_PATH_DIAG)
    lpr_exec_diag(exec.path);
#endif
    lpr_trace_process_event("execve_begin", path_len, 0, 0);

    lpr_exec_transaction_t transaction;
    lpr_memset(&transaction, 0, sizeof(transaction));
    transaction.manifest_fd = -1;
#if defined(LPR_GUI_PROFILE) && LPR_GUI_PROFILE
    uint64_t gui_phase_start = pacha_trace_read_tsc();
#endif
    status = lpr_prepare_exec_manifest(&exec, &transaction);
#if defined(LPR_BOOT_DIAGNOSTICS) && LPR_BOOT_DIAGNOSTICS
    lpr_boot_diagnostic_emit("exec-manifest-prepared", transaction.manifest_fd,
        transaction.supervisor_bootstrap_fd, 0, status, status);
#endif
#if defined(LPR_GUI_PROFILE) && LPR_GUI_PROFILE
    lpr_gui_profile_process(100, gui_phase_start, status);
    gui_phase_start = pacha_trace_read_tsc();
#endif
    if (status != 0) {
        lpr_destroy_exec_transaction(&transaction);
        lpr_exec_values_destroy(&exec);
        return status;
    }
    pacha_fd_t process_fd = -1;
    pacha_fd_t thread_fd = -1;
    pacha_fd_t bootstrap_fd = -1;
    const int64_t exec_status =
        lpr_filed_exec_self(&exec, &transaction, &process_fd, &thread_fd, &bootstrap_fd);
#if defined(LPR_BOOT_DIAGNOSTICS) && LPR_BOOT_DIAGNOSTICS
    lpr_boot_diagnostic_emit("exec-filed-reply", process_fd, thread_fd, bootstrap_fd,
        exec_status, exec_status);
#endif
#if defined(LPR_GUI_PROFILE) && LPR_GUI_PROFILE
    lpr_gui_profile_process(101, gui_phase_start, exec_status);
#endif
    if (exec_status != 0) {
        lpr_exec_values_destroy(&exec);
        lpr_destroy_exec_transaction(&transaction);
        lpr_trace_process_event("execve_error", path_len, 0, exec_status);
        return exec_status;
    }
    status = lpr_install_exec_bootstrap_fd(bootstrap_fd);
#if defined(LPR_BOOT_DIAGNOSTICS) && LPR_BOOT_DIAGNOSTICS
    lpr_boot_diagnostic_emit("exec-bootstrap-installed", bootstrap_fd,
        LPR_BOOTSTRAP_FD, 0, status, status);
#endif
    if (status != 0) {
        lpr_exec_values_destroy(&exec);
        lpr_destroy_exec_transaction(&transaction);
        if (bootstrap_fd >= 16) {
            (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, (uint64_t)(uint32_t)bootstrap_fd);
        }
        (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_PROCESS_KILL, (uint64_t)(uint32_t)process_fd, 1);
        (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, (uint64_t)(uint32_t)thread_fd);
        (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, (uint64_t)(uint32_t)process_fd);
        return status;
    }
    /* The installer consumed the donor. Later RPCs may reuse its FD number. */
    bootstrap_fd = -1;
    lpr_trace_process_event("execve_commit", (uint64_t)(uint32_t)process_fd, (uint64_t)(uint32_t)thread_fd, 0);
    if (lpr_supervisor_enabled) {
        /* Publish the program name while this image can still read it.  The
         * token carries across the commit, so /proc/<pid> reports the process
         * that is about to run rather than the one being replaced.  A failure
         * here only costs a name, so it must not abort the exec. */
        (void)lpr_supervisor_set_comm(exec.path);
    }
    if (lpr_supervisor_enabled) {
        int64_t supervisor_status = lpr_supervisor_call_token(
            LPRS_OP_PROCESS_EXEC_COMMIT_BEGIN,
            lpr_supervisor_token,
            process_fd,
            0);
        if (!supervisor_status) supervisor_status = lpr_supervisor_set_environ(&exec);
#if defined(LPR_BOOT_DIAGNOSTICS) && LPR_BOOT_DIAGNOSTICS
        lpr_boot_diagnostic_emit("exec-commit-begin", process_fd, thread_fd, 0,
            supervisor_status, supervisor_status);
#endif
        if (supervisor_status != 0) {
            lpr_exec_values_destroy(&exec);
            lpr_destroy_exec_transaction(&transaction);
            if (bootstrap_fd >= 16) {
                (void)lpr_pacha_syscall1(
                    PACHAOS_SYSCALL_FD_CLOSE,
                    (uint64_t)(uint32_t)bootstrap_fd);
            }
            (void)lpr_pacha_syscall2(
                PACHAOS_SYSCALL_PROCESS_KILL,
                (uint64_t)(uint32_t)process_fd,
                1);
            (void)lpr_pacha_syscall1(
                PACHAOS_SYSCALL_FD_CLOSE,
                (uint64_t)(uint32_t)thread_fd);
            (void)lpr_pacha_syscall1(
                PACHAOS_SYSCALL_FD_CLOSE,
                (uint64_t)(uint32_t)process_fd);
            return supervisor_status;
        }
    }
    /* Both identity and the pending environment have now been copied. */
    lpr_exec_values_destroy(&exec);
    const int64_t cleanup_status = lpr_close_local_state_before_self_exec(&transaction);
    if (cleanup_status) {
        /* Linux descriptors and cwd are already gone. Returning an exec errno
         * would falsely expose the old image as intact; replacing it without a
         * retirement ACK could discard peer-owned inventory. Cancel only this
         * transaction/donor, then native exit retires the current ownership. */
        lpr_destroy_exec_transaction(&transaction);
        (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_PROCESS_KILL,
            (uint64_t)(uint32_t)process_fd, 1);
        (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, (uint64_t)(uint32_t)thread_fd);
        (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, (uint64_t)(uint32_t)process_fd);
        (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_PROCESS_EXIT, 127);
        for (;;) {}
    }
    lpr_exec_transaction_commit_self(&transaction);
#if defined(LPR_BOOT_DIAGNOSTICS) && LPR_BOOT_DIAGNOSTICS
    lpr_boot_diagnostic_emit("exec-replace-enter", process_fd, thread_fd, 0, 0, 0);
#endif
    const int64_t commit_status = lpr_pacha_syscall3(
        PACHAOS_SYSCALL_PROCESS_EXEC_FROM,
        (uint64_t)(uint32_t)process_fd,
        (uint64_t)(uint32_t)thread_fd,
        0);
#if defined(LPR_BOOT_DIAGNOSTICS) && LPR_BOOT_DIAGNOSTICS
    lpr_boot_diagnostic_emit("exec-replace-return", process_fd, thread_fd, 0,
        lpr_pacha_status_to_errno(commit_status), commit_status);
#endif
    /* A successful native exec never returns to this image. On failure the
     * transaction cancels only its own prepared supervisor handoff. */
    lpr_destroy_exec_transaction(&transaction);
    (void)lpr_pacha_syscall2(PACHAOS_SYSCALL_PROCESS_KILL, (uint64_t)(uint32_t)process_fd, 1);
    (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, (uint64_t)(uint32_t)thread_fd);
    (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, (uint64_t)(uint32_t)process_fd);
    if (commit_status != 0) {
        (void)lpr_pacha_syscall1(PACHAOS_SYSCALL_FD_CLOSE, LPR_BOOTSTRAP_FD);
        return lpr_pacha_status_to_errno(commit_status);
    }
    for (;;) {
    }
}
