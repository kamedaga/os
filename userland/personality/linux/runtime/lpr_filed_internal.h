#ifndef LPR_FILED_INTERNAL_H
#define LPR_FILED_INTERNAL_H

#include "lpr_error.h"
#include "lpr_epoll.h"
#include "lpr_wait.h"
#include "lpr_fd/table.h"
#include "lpr_fd/event.h"
#include "lpr_fd/memfd.h"
#include "lpr_filed.h"
#include "lpr_vfs/rpc.h"

#define LPR_LINUX_PATH_MAX 4096u
#define LPR_CONTROL_PAGE_BYTES 8192u
#define LPR_LINUX_SYMLINK_MAX 4096u
#include "lpr_linux_syscall.h"
/* LPR_ISOLATION_ENABLED: an #if on it without this header is silently 0. */
#include "lpr_isolation.h"
#include "lpr_seccomp.h"
#include "lpr_process/capability.h"
#include "lpr_process/credentials.h"
#include "lpr_process/compat.h"
#include "lpr_process/client.h"
#include "lpr_unix/context.h"
#include "lpr_unix/socket.h"
#include "lpr_input/client.h"
#include "lpr_block/client.h"
#include "lpr_socket.h"
#include "support/string.h"
#include "support/syscall.h"
#include "support/native_wait.h"
#include <pacha/ipc.h>
#include <pacha/abi.h>
#include <pacha/service_abi.h>
#include <pacha/status.h>
#include <pacha/trace.h>
#include <pachaos/abi.h>
#include <personality/lpr_client_abi.h>
#include <personality/linux_lpr.h>
#include <gpud/drm_protocol.h>
#include <inputd/ipc_protocol.h>
#include <stddef.h>
#include <stdint.h>
#include "lpr_vfs/open_flags.h"

#define LPR_FD_TABLE_INITIAL_SIZE 256ull
int lpr_user_range_plausible(uint64_t ptr, uint64_t bytes);
#define LPR_FD_TABLE_MAX_SIZE (LPR_LINUX_FD_MAX + 1ull)
#define LPR_LINUX_AT_FDCWD (-100)
#define LPR_LINUX_AT_SYMLINK_NOFOLLOW 0x100ull
#define LPR_LINUX_AT_SYMLINK_FOLLOW 0x400ull
#define LPR_LINUX_AT_EMPTY_PATH 0x1000ull
#define LPR_LINUX_AT_EACCESS 0x200ull
#define LPR_LINUX_AT_REMOVEDIR 0x200ull
#define LPR_LINUX_MFD_CLOEXEC 0x0001ull
#define LPR_LINUX_MFD_ALLOW_SEALING 0x0002ull
#define LPR_LINUX_DMA_BUF_SYNC_READ (1u << 0)
#define LPR_LINUX_DMA_BUF_SYNC_WRITE (1u << 1)
#define LPR_LINUX_DMA_BUF_SYNC_RW \
    (LPR_LINUX_DMA_BUF_SYNC_READ | LPR_LINUX_DMA_BUF_SYNC_WRITE)
#define LPR_LINUX_DMA_BUF_IOCTL_EXPORT_SYNC_FILE 0xc0086202ull
#define LPR_LINUX_DMA_BUF_IOCTL_IMPORT_SYNC_FILE 0x40086203ull
#define LPR_LINUX_CLOSE_RANGE_UNSHARE (1ull << 1u)
#define LPR_LINUX_CLOSE_RANGE_CLOEXEC (1ull << 2u)
#define LPR_LINUX_F_DUPFD 0ull
#define LPR_LINUX_F_GETFD 1ull
#define LPR_LINUX_F_SETFD 2ull
#define LPR_LINUX_F_GETFL 3ull
#define LPR_LINUX_F_SETFL 4ull
#define LPR_LINUX_F_GETLK 5ull
#define LPR_LINUX_F_SETLK 6ull
#define LPR_LINUX_F_SETLKW 7ull
#define LPR_LINUX_F_DUPFD_CLOEXEC 1030ull
#define LPR_LINUX_F_ADD_SEALS 1033ull
#define LPR_LINUX_F_GET_SEALS 1034ull
#define LPR_LINUX_FD_CLOEXEC 1ull
#define LPR_LINUX_F_UNLCK 2
#define LPR_LINUX_LOCK_SH 1ull
#define LPR_LINUX_LOCK_EX 2ull
#define LPR_LINUX_LOCK_NB 4ull
#define LPR_LINUX_LOCK_UN 8ull
#define LPR_LINUX_TCGETS 0x5401ull
#define LPR_LINUX_TCSETS 0x5402ull
#define LPR_LINUX_TCSETSW 0x5403ull
#define LPR_LINUX_TCSETSF 0x5404ull
/* Linux x86_64 TCGETS/TCSETS use 4 flags + line + NCCS=19: 36 bytes.
 * libc struct termios (NCCS=32 and speeds) is a different userspace type. */
#define LPR_LINUX_KERNEL_TERMIOS_BYTES 36u
#define LPR_LINUX_TCGETS2 0x802c542aull
#define LPR_LINUX_TCSETS2 0x402c542bull
#define LPR_LINUX_TCSETSW2 0x402c542cull
#define LPR_LINUX_TCSETSF2 0x402c542dull
#define LPR_LINUX_KERNEL_TERMIOS2_BYTES 44u
#define LPR_LINUX_TIOCSCTTY 0x540eull
#define LPR_LINUX_TIOCGPGRP 0x540full
#define LPR_LINUX_TIOCSPGRP 0x5410ull
#define LPR_LINUX_TIOCGWINSZ 0x5413ull
#define LPR_LINUX_TIOCSWINSZ 0x5414ull
#define LPR_LINUX_FIONREAD 0x541bull
#define LPR_LINUX_FIONBIO 0x5421ull
#define LPR_LINUX_TIOCNOTTY 0x5422ull
#define LPR_LINUX_TIOCGPTN 0x80045430ull
#define LPR_LINUX_TIOCSPTLCK 0x40045431ull
#define LPR_LINUX_TIOCPKT 0x5420ull
#define LPR_LINUX_TIOCGPTPEER 0x5441ull
#define LPR_LINUX_UTIME_NOW 1073741823ll
#define LPR_LINUX_UTIME_OMIT 1073741822ll
#define LPR_LINUX_PIPE_BUF_BYTES 4096ull
#define LPR_EXEC_LOCAL_FD_TABLE_INITIAL_FDS 16ull
#define LPR_LINUX_PROCESS_TABLE_SIZE 64u
#define LPR_LINUX_SIGNAL_MAX 64u
#define LPR_LINUX_WNOHANG 1ull
#define LPR_LINUX_WUNTRACED 2ull
#define LPR_LINUX_WCONTINUED 8ull
#define LPR_LINUX_SIG_BLOCK 0ull
#define LPR_LINUX_SIG_UNBLOCK 1ull
#define LPR_LINUX_SIG_SETMASK 2ull
#define LPR_LINUX_SIG_DFL 0ull
#define LPR_LINUX_SIGKILL 9u
#define LPR_LINUX_SIGPIPE 13u
#define LPR_LINUX_SIGALRM 14u
#define LPR_LINUX_SIGCHLD 17u
#define LPR_LINUX_SIGCONT 18u
#define LPR_LINUX_SIGSTOP 19u
#define LPR_LINUX_SIGTSTP 20u
#define LPR_LINUX_SIGTTIN 21u
#define LPR_LINUX_SIGTTOU 22u
#define LPR_LINUX_SIGURG 23u
#define LPR_LINUX_SIGWINCH 28u
#define LPR_LINUX_SIG_IGN 1ull
#define LPR_LINUX_SA_SIGINFO 0x00000004ull
#define LPR_LINUX_SA_RESTORER 0x04000000ull
#define LPR_LINUX_SA_ONSTACK 0x08000000ull
#define LPR_LINUX_SA_RESTART 0x10000000ull
#define LPR_LINUX_EFD_SEMAPHORE 1u
#define LPR_LINUX_SA_NODEFER 0x40000000ull
#define LPR_LINUX_SA_RESETHAND 0x80000000ull
#define LPR_LINUX_SS_ONSTACK 1u
#define LPR_LINUX_SS_DISABLE 2u
#define LPR_LINUX_SS_AUTODISARM 0x80000000u
#define LPR_LINUX_MINSIGSTKSZ 20480ull
#define LPR_LINUX_CLOCK_REALTIME 0ull
#define LPR_LINUX_CLOCK_MONOTONIC 1ull
#define LPR_LINUX_CLOCK_MONOTONIC_RAW 4ull
#define LPR_LINUX_CLOCK_REALTIME_COARSE 5ull
#define LPR_LINUX_CLOCK_MONOTONIC_COARSE 6ull
#define LPR_LINUX_CLOCK_BOOTTIME 7ull
#define LPR_LINUX_TIMER_ABSTIME 1ull
#define LPR_LINUX_S_IFMT 0170000ull
#define LPR_LINUX_S_IFIFO 0010000ull
#define LPR_LINUX_S_IFCHR 0020000ull
#define LPR_LINUX_S_IFDIR 0040000ull
#define LPR_LINUX_S_IFBLK 0060000ull
#define LPR_LINUX_S_IFREG 0100000ull
#define LPR_LINUX_S_IFLNK 0120000ull
#define LPR_LINUX_S_IFSOCK 0140000ull

#define LPR_LINUX_DT_UNKNOWN 0u
#define LPR_LINUX_DT_FIFO 1u
#define LPR_LINUX_DT_CHR 2u
#define LPR_LINUX_DT_DIR 4u
#define LPR_LINUX_DT_BLK 6u
#define LPR_LINUX_DT_REG 8u
#define LPR_LINUX_DT_LNK 10u
#define LPR_LINUX_DT_SOCK 12u

typedef struct lpr_prepared_lease {
    uint32_t pin_index;
    pacha_fd_t fd;
} lpr_prepared_lease_t;

typedef struct lpr_exec_transaction {
    pacha_fd_t manifest_fd;
    pacha_fd_t supervisor_bootstrap_fd;
    uint64_t map_bytes;
    lpr_manifest_t *manifest;
    lpr_fd_pin_t *pins;
    uint64_t pin_count;
    uint64_t cwd_handle;
    pacha_fd_t cwd_lease_fd;
    lpr_prepared_lease_t *prepared_leases;
    uint64_t prepared_lease_count;
    uint64_t prepared_lease_capacity;
    uint64_t fork_prepared_count;
    uint8_t fork_state;
    uint8_t supervisor_exec_prepared;
    /* An exec's snapshot of the caller's seccomp state, held until the old
     * image ends or the exec fails (lpr_seccomp_exec_*). */
    struct lpr_seccomp_exec seccomp;
} lpr_exec_transaction_t;

typedef struct lpr_linux_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint64_t st_nlink;
    uint32_t st_mode;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t __pad0;
    uint64_t st_rdev;
    int64_t st_size;
    int64_t st_blksize;
    int64_t st_blocks;
    int64_t st_atime_sec;
    int64_t st_atime_nsec;
    int64_t st_mtime_sec;
    int64_t st_mtime_nsec;
    int64_t st_ctime_sec;
    int64_t st_ctime_nsec;
    int64_t __unused[3];
} lpr_linux_stat_t;

typedef struct lpr_linux_statfs {
    uint64_t f_type;
    uint64_t f_bsize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    uint32_t f_fsid[2];
    uint64_t f_namelen;
    uint64_t f_frsize;
    uint64_t f_flags;
    uint64_t f_spare[4];
} lpr_linux_statfs_t;

_Static_assert(sizeof(lpr_linux_statfs_t) == 120, "Linux x86_64 statfs layout");

typedef struct lpr_linux_statx_timestamp {
    int64_t tv_sec;
    uint32_t tv_nsec;
    int32_t reserved;
} lpr_linux_statx_timestamp_t;

typedef struct lpr_linux_statx {
    uint32_t stx_mask;
    uint32_t stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink;
    uint32_t stx_uid;
    uint32_t stx_gid;
    uint16_t stx_mode;
    uint16_t reserved0;
    uint64_t stx_ino;
    uint64_t stx_size;
    uint64_t stx_blocks;
    uint64_t stx_attributes_mask;
    lpr_linux_statx_timestamp_t stx_atime;
    lpr_linux_statx_timestamp_t stx_btime;
    lpr_linux_statx_timestamp_t stx_ctime;
    lpr_linux_statx_timestamp_t stx_mtime;
    uint32_t stx_rdev_major;
    uint32_t stx_rdev_minor;
    uint32_t stx_dev_major;
    uint32_t stx_dev_minor;
    uint64_t stx_mnt_id;
    uint32_t stx_dio_mem_align;
    uint32_t stx_dio_offset_align;
    uint64_t reserved1[12];
} lpr_linux_statx_t;

_Static_assert(sizeof(lpr_linux_statx_t) == 256, "Linux x86_64 statx layout");

typedef struct lpr_linux_iovec {
    uint64_t base;
    uint64_t len;
} lpr_linux_iovec_t;

typedef struct lpr_linux_timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
} lpr_linux_timespec_t;

typedef struct lpr_linux_process_entry {
    uint8_t active;
    uint8_t waited;
    uint16_t reserved0;
    int32_t linux_pid;
    int32_t linux_ppid;
    int32_t linux_sid;
    int32_t linux_pgrp;
    pacha_fd_t process_fd;
    uint32_t reserved1;
} lpr_linux_process_entry_t;

typedef struct lpr_linux_sigaction_record {
    uint64_t handler;
    uint64_t flags;
    uint64_t restorer;
    uint64_t mask;
} lpr_linux_sigaction_record_t;

typedef struct lpr_pacha_process_status {
    uint64_t state;
    uint64_t exit_code;
    uint64_t id;
    uint64_t generation;
} lpr_pacha_process_status_t;

typedef struct lpr_linux_rlimit {
    uint64_t cur;
    uint64_t max;
} lpr_linux_rlimit_t;

enum {
    LPR_LINUX_RLIMIT_CPU = 0,
    LPR_LINUX_RLIMIT_FSIZE = 1,
    LPR_LINUX_RLIMIT_DATA = 2,
    LPR_LINUX_RLIMIT_STACK = 3,
    LPR_LINUX_RLIMIT_CORE = 4,
    LPR_LINUX_RLIMIT_RSS = 5,
    LPR_LINUX_RLIMIT_NPROC = 6,
    LPR_LINUX_RLIMIT_NOFILE = 7,
    LPR_LINUX_RLIMIT_MEMLOCK = 8,
    LPR_LINUX_RLIMIT_AS = 9,
    LPR_LINUX_RLIMIT_LOCKS = 10,
    LPR_LINUX_RLIMIT_SIGPENDING = 11,
    LPR_LINUX_RLIMIT_MSGQUEUE = 12,
    LPR_LINUX_RLIMIT_NICE = 13,
    LPR_LINUX_RLIMIT_RTPRIO = 14,
    LPR_LINUX_RLIMIT_RTTIME = 15,
    LPR_LINUX_RLIMIT_COUNT = 16,
};

typedef struct lpr_fd_storage_state {
    lpr_fd_entry_t entries_initial[LPR_FD_TABLE_INITIAL_SIZE];
    lpr_ofd_t ofds_initial[LPR_FD_TABLE_INITIAL_SIZE];
    lpr_backend_record_t backends_initial[LPR_FD_TABLE_INITIAL_SIZE];
    lpr_fd_entry_t *entries;
    lpr_ofd_t *ofds;
    lpr_backend_record_t *backends;
    uint64_t capacity;
    void *dynamic_base;
    uint64_t dynamic_bytes;
} lpr_fd_storage_state_t;

typedef struct lpr_thread_record {
    struct lpr_thread_record *next;
    uint64_t allocation;
    struct lpr_linux_user_frame *return_frame;
    uint64_t clone_flags;
    volatile uint32_t *parent_tid;
    volatile uint32_t *child_tid;
    volatile uint32_t started;
    uint32_t tid;
    volatile uint32_t parent_ready;
    pacha_fd_t signal_fd;
    uint64_t signal_mask;
    struct lpr_unix_context unix_context;
    /* Thread-owned native subscriptions contain no borrowed logical FD pins.
     * Fork/restart changes process_token; native source close invalidates the
     * kernel set. The bytes here are only an immutable topology comparison. */
    struct lpr_native_wait_cache *native_wait_set;
    /* The creator's seccomp state until this thread adopts it. */
    struct lpr_seccomp_pending seccomp;
} lpr_thread_record_t;

typedef struct lpr_thread_state {
    volatile uint32_t lock_word;
    lpr_thread_record_t *head;
    lpr_thread_record_t main_thread;
} lpr_thread_state_t;

typedef struct lpr_process_state {
    int default_stdio_checked;
    int manifest_checked;
    int manifest_valid;
    int manifest_fds_installed;
    lpr_manifest_t manifest;
    int checked;
    int32_t current_pid;
    int32_t current_ppid;
    int32_t current_sid;
    int32_t current_pgrp;
    /* Read-only compatibility snapshot from the authenticated supervisor.
     * Fork copies it; each exec reloads it. Never use it to authorize IPC. */
    lprs_credentials_t credentials;
    uint32_t filed_rights;
    int32_t next_pid;
    int32_t pending_child_pid;
    int32_t pending_child_ppid;
    int32_t pending_child_sid;
    int32_t pending_child_pgrp;
    uint64_t supervisor_token;
    uint64_t supervisor_pending_child_token;
    int supervisor_enabled;
    /* This process's slot in the supervisor's shared diagnostic page, or null
     * when it never attached.  Written by the syscall hooks with plain stores;
     * nothing else in the runtime may write it.  A forked child inherits both
     * fields by copy and must clear them, or it would write into its parent's
     * slot and corrupt the parent's reported state. */
    struct lprs_diag_slot *diag_slot;
    int diag_attach_attempted;
    lpr_linux_process_entry_t entries[LPR_LINUX_PROCESS_TABLE_SIZE];
} lpr_process_state_t;

typedef struct lpr_signal_thread_state {
    volatile uint32_t native_pending_hint;
    uint32_t native_pending_hint_active;
    uint64_t fault_stack;
    uint32_t fault_registered;
    uint32_t async_registered;
    uint64_t mask;
    uint64_t pending_mask;
    uint64_t wait_restore_mask;
    uint32_t wait_restore_mask_active;
    volatile uint32_t sigwait_active;
    uint64_t sigwait_set;
    uint64_t sigwait_info;
    uint64_t sigwait_deadline_ns;
    uint32_t sigwait_deadline_finite;
    /* LPR_SECCOMP_MODE_*; read by the clock leaf (lpr_clock_entry.h). */
    uint32_t seccomp_mode;
    uint64_t altstack_sp;
    uint64_t altstack_size;
    uint32_t altstack_flags;
    int dispatching;
    struct pacha_ipc_fd termd_fds[2];
    struct pacha_ipc_msg termd_request;
    struct pacha_ipc_msg termd_reply;
    /* This thread's seccomp chain (lpr_seccomp.c) and whether the thread is
     * past the point where TSYNC may still give it one. */
    const struct lpr_seccomp_filter *seccomp_filter;
    uint32_t seccomp_exiting;
    uint32_t reserved_seccomp;
} lpr_signal_thread_state_t;

enum { LPR_SIGNAL_THREAD_SLOT_COUNT = 256 };
enum { LPR_SIGNAL_FAULT_STACK_BYTES = 4 * 4096 };

typedef struct lpr_signal_thread_slot {
    volatile uint32_t tid;
    uint32_t reserved0;
    lpr_signal_thread_state_t state;
} lpr_signal_thread_slot_t;

// Fault state and per-thread RPC scratch grow together; derive the chunk's
// capacity from its actual slot layout rather than silently exceeding a page.
enum { LPR_SIGNAL_THREAD_CHUNK_SLOT_COUNT =
    (4096 - sizeof(void *)) / sizeof(lpr_signal_thread_slot_t) };

typedef struct lpr_signal_thread_chunk {
    struct lpr_signal_thread_chunk *next;
    lpr_signal_thread_slot_t slots[LPR_SIGNAL_THREAD_CHUNK_SLOT_COUNT];
} lpr_signal_thread_chunk_t;

typedef struct lpr_signal_state {
    lpr_linux_sigaction_record_t actions[LPR_LINUX_SIGNAL_MAX + 1u];
    volatile uint64_t signalfd_pending_mask;
    volatile uint64_t signalfd_mask_union;
    uint32_t runtime_registered;
    volatile uint32_t fault_registry_lock;
    volatile uint32_t grow_lock_word;
    uint32_t start_reservations;
    /* Monotonic for this process image: once a thread queues a local signal,
     * never use the no-local-signals fast path again (including after fork). */
    uint32_t local_pending_ever_queued;
    lpr_signal_thread_chunk_t *overflow_head;
    lpr_signal_thread_slot_t threads[LPR_SIGNAL_THREAD_SLOT_COUNT];
} lpr_signal_state_t;

typedef struct lpr_cwd_state {
    int checked;
    uint64_t handle;
    uint64_t lease_handle;
    pacha_fd_t lease_fd;
} lpr_cwd_state_t;

typedef struct lpr_rlimit_state {
    uint8_t initialized;
    lpr_linux_rlimit_t values[LPR_LINUX_RLIMIT_COUNT];
} lpr_rlimit_state_t;

typedef struct lpr_filed_rpc_state {
    volatile uint32_t lock_word;
    volatile uint32_t connection_lock;
    volatile uint32_t readv_lock_word;
    uint64_t request_id;
    int endpoint_checked;
    pacha_fd_t client_fd;
    uint64_t client_id;
} lpr_filed_rpc_state_t;

typedef struct lpr_device_rpc_state {
    volatile uint32_t lock_word;
    uint64_t request_id;
    pacha_fd_t wire_page_fd;
    void *wire_page;
} lpr_device_rpc_state_t;

enum { LPR_NETD_PAGE_POOL_SLOTS = 8 };

typedef struct lpr_netd_page_slot {
    uint64_t attachment_id;
    pacha_fd_t page_fd;
    pacha_fd_t lease_fd;
    void *page;
    uint8_t busy;
} lpr_netd_page_slot_t;

typedef struct lpr_netd_rpc_state {
    volatile uint32_t lock_word;
    volatile uint32_t page_pool_epoch;
    uint32_t page_pool_waiters; /* Protected by lock_word. */
    uint64_t request_id;
    lpr_netd_page_slot_t page_slots[LPR_NETD_PAGE_POOL_SLOTS];
    uint8_t endpoint_checked;
    uint16_t next_ephemeral_port;
} lpr_netd_rpc_state_t;

typedef struct lpr_file_mapping_state {
    uint32_t shared_file_mapping_active;
} lpr_file_mapping_state_t;

typedef struct lpr_memory_state {
    uint64_t brk_base;
    uint64_t brk_current;
    uint64_t brk_limit;
} lpr_memory_state_t;

typedef struct lpr_state {
    lpr_fd_table_t fd_table;
    lpr_fd_storage_state_t fd_storage;
    volatile uint32_t thread_count;
    lpr_thread_state_t threads;
    lpr_process_state_t process;
    lpr_signal_state_t signal;
    lpr_cwd_state_t cwd;
    lpr_rlimit_state_t rlimits;
    uint64_t umask_value;
    lpr_filed_rpc_state_t filed_rpc;
    lpr_device_rpc_state_t termd_rpc;
    lpr_netd_rpc_state_t netd_rpc;
    lpr_file_mapping_state_t mappings;
    lpr_memory_state_t memory;
    lpr_device_rpc_state_t drm_rpc;
} lpr_state_t;

extern lpr_state_t lpr_state;
lpr_signal_thread_state_t *lpr_signal_thread_state_current(void);
lpr_signal_thread_state_t *lpr_signal_thread_state_single_cached(void);
void lpr_signal_thread_state_single_publish(lpr_signal_thread_state_t *state);
void lpr_signal_thread_state_single_invalidate(void);
int lpr_signal_thread_reserve_start(void);
void lpr_signal_thread_release_start_reservation(void);
void lpr_signal_thread_state_prepare_current(void);
void lpr_linux_signal_hint_reset_for_fork_child(void);
void lpr_signal_thread_state_release_current(void);
/* In the parent, before the native fork copy: the state the child inherits. */
void lpr_signal_thread_state_fork_prepare(void);
/* Every live thread's slot, with the thread's native TID. */
void lpr_signal_thread_for_each(
    void (*visit)(lpr_signal_thread_state_t *state, uint32_t tid, void *context),
    void *context);
void lpr_linux_register_thread_signal_hint(lpr_signal_thread_state_t *state);
int64_t lpr_linux_register_thread_signal_runtime(lpr_signal_thread_state_t *state, int process_owner);
void lpr_signal_thread_state_after_fork_child(void);
#define lpr_control_fd_table (lpr_state.fd_table)
#define lpr_control_entries_initial (lpr_state.fd_storage.entries_initial)
#define lpr_control_ofds_initial (lpr_state.fd_storage.ofds_initial)
#define lpr_control_backends_initial (lpr_state.fd_storage.backends_initial)
#define lpr_control_entries (lpr_state.fd_storage.entries)
#define lpr_control_ofds (lpr_state.fd_storage.ofds)
#define lpr_control_backends (lpr_state.fd_storage.backends)
#define lpr_fd_table_capacity (lpr_state.fd_storage.capacity)
#define lpr_fd_table_dynamic_base (lpr_state.fd_storage.dynamic_base)
#define lpr_fd_table_dynamic_bytes (lpr_state.fd_storage.dynamic_bytes)
#define lpr_shared_file_mapping_active (lpr_state.mappings.shared_file_mapping_active)
#define lpr_request_id (lpr_state.filed_rpc.request_id)
#define lpr_filed_endpoint_checked (lpr_state.filed_rpc.endpoint_checked)
#define lpr_filed_client_fd (lpr_state.filed_rpc.client_fd)
#define lpr_filed_client_id (lpr_state.filed_rpc.client_id)
int lpr_filed_lease_pair(pacha_fd_t *local, pacha_fd_t *remote);
int lpr_filed_adopt(uint64_t *handle, pacha_fd_t lease_fd);
#define lpr_termd_request_id (lpr_state.termd_rpc.request_id)
#define lpr_tty_wire_page_fd (lpr_state.termd_rpc.wire_page_fd)
#define lpr_tty_wire_page (lpr_state.termd_rpc.wire_page)
#define lpr_drm_wire_page_fd (lpr_state.drm_rpc.wire_page_fd)
#define lpr_drm_wire_page (lpr_state.drm_rpc.wire_page)
#define lpr_default_stdio_checked (lpr_state.process.default_stdio_checked)
#define lpr_manifest_checked (lpr_state.process.manifest_checked)
#define lpr_manifest_valid (lpr_state.process.manifest_valid)
#define lpr_manifest_fds_installed (lpr_state.process.manifest_fds_installed)
#define lpr_process_manifest (lpr_state.process.manifest)
#define lpr_linux_process_state_checked (lpr_state.process.checked)
#define lpr_linux_current_pid (lpr_state.process.current_pid)
#define lpr_linux_current_ppid (lpr_state.process.current_ppid)
#define lpr_linux_current_sid (lpr_state.process.current_sid)
#define lpr_linux_current_pgrp (lpr_state.process.current_pgrp)
#define lpr_linux_next_pid (lpr_state.process.next_pid)
#define lpr_linux_pending_child_pid (lpr_state.process.pending_child_pid)
#define lpr_linux_pending_child_ppid (lpr_state.process.pending_child_ppid)
#define lpr_linux_pending_child_sid (lpr_state.process.pending_child_sid)
#define lpr_linux_pending_child_pgrp (lpr_state.process.pending_child_pgrp)
#define lpr_supervisor_token (lpr_state.process.supervisor_token)
#define lpr_supervisor_pending_child_token (lpr_state.process.supervisor_pending_child_token)
#define lpr_supervisor_enabled (lpr_state.process.supervisor_enabled)
#define lpr_diag_slot (lpr_state.process.diag_slot)
#define lpr_diag_attach_attempted (lpr_state.process.diag_attach_attempted)
#define lpr_linux_processes (lpr_state.process.entries)
#define lpr_linux_sigactions (lpr_state.signal.actions)
#define lpr_linux_signal_mask (lpr_signal_thread_state_current()->mask)
#define lpr_linux_pending_signal_mask (lpr_signal_thread_state_current()->pending_mask)
#define lpr_linux_wait_restore_mask (lpr_signal_thread_state_current()->wait_restore_mask)
#define lpr_linux_wait_restore_mask_active (lpr_signal_thread_state_current()->wait_restore_mask_active)
#define lpr_linux_altstack_sp (lpr_signal_thread_state_current()->altstack_sp)
#define lpr_linux_altstack_size (lpr_signal_thread_state_current()->altstack_size)
#define lpr_linux_altstack_flags (lpr_signal_thread_state_current()->altstack_flags)
#define lpr_linux_signal_runtime_registered (lpr_state.signal.runtime_registered)
#define lpr_linux_signal_dispatching (lpr_signal_thread_state_current()->dispatching)
#define lpr_cwd_checked (lpr_state.cwd.checked)
#define lpr_cwd_handle (lpr_state.cwd.handle)
#define lpr_cwd_lease_handle (lpr_state.cwd.lease_handle)
#define lpr_cwd_lease_fd (lpr_state.cwd.lease_fd)
void lpr_linux_rlimits_init(void);
#define lpr_linux_rlimits_initialized (lpr_state.rlimits.initialized)
#define lpr_linux_rlimits (lpr_state.rlimits.values)
#define lpr_linux_umask_value (lpr_state.umask_value)
#define lpr_brk_base (lpr_state.memory.brk_base)
#define lpr_brk_current (lpr_state.memory.brk_current)
#define lpr_brk_limit (lpr_state.memory.brk_limit)
#define lpr_netd_request_id (lpr_state.netd_rpc.request_id)
#define lpr_netd_endpoint_checked (lpr_state.netd_rpc.endpoint_checked)
#define lpr_next_ephemeral_port (lpr_state.netd_rpc.next_ephemeral_port)

int64_t lpr_filed_session_drop(void);
void lpr_zero_bytes(void *ptr, uint64_t len);
/* One native persistent set belongs to the current LPR thread. All LPR
 * callers share its cache so alternating wait lists force REPLACE. */
int64_t lpr_wait_native_retained_fds(struct pacha_pollfd *leaves,
    uint32_t count, uint64_t timeout, uint64_t native_flags);
void lpr_fd_arrays_init(void);
int lpr_fd_table_ensure_capacity(uint64_t required_capacity);
int lpr_fd_table_ensure_fd(uint64_t fd);
int64_t lpr_pacha_status_to_errno(int64_t status);
void lpr_trace_clone_args(uint64_t flags, uint64_t child_stack, uint64_t parent_tid, uint64_t child_tid);
void lpr_trace_clone_frame(const char *event, const struct lpr_linux_user_frame *frame, int64_t status);
void lpr_trace_process_event(const char *event, uint64_t a, uint64_t b, int64_t status);
void lpr_trace_readv_size(uint64_t fd, uint64_t iov_count, uint64_t requested, uint64_t coalesced, uint64_t offset);
void lpr_trace_readv_to_vmo_status(uint64_t fd, uint64_t requested, int64_t status);
void lpr_drm_startup_profile_dump(void);
void lpr_state_dump(const char *reason);
void lpr_state_checkpoint_log(const char *source, int64_t status);

int lpr_pipe_fd_is_active(uint64_t fd);
int lpr_fd_slot_available(uint64_t fd);
int lpr_fd_slot_alloc_from(uint64_t min_fd);
pacha_fd_t lpr_create_tty_wire_page(void **out_page);
void lpr_destroy_tty_wire_page(pacha_fd_t page_fd, void *page);
pacha_fd_t lpr_create_drm_wire_page(void **out_page);
void lpr_destroy_drm_wire_page(pacha_fd_t page_fd, void *page);
void lpr_netd_page_pool_after_fork_child(void);
void lpr_reset_fork_child_rpc_state(void);
void lpr_linux_process_state_init(void);
int lpr_linux_pump_tty_signals(void);
void lpr_linux_raise_sigpipe(void);
uint64_t lpr_linux_unblockable_signal_mask(void);
void lpr_fill_termd_caller(uint64_t *session_id, uint64_t *process_id, uint64_t *pgrp_id);
void lpr_fill_termd_signal_state(uint64_t *signal_mask, uint64_t *signal_ignored);
void *lpr_termd_payload(void *page);
void *lpr_supervisor_payload(void *page);
lpr_linux_process_entry_t *lpr_linux_process_find(int32_t linux_pid);
int64_t lpr_supervisor_call(
    uint32_t op,
    pacha_fd_t page_fd,
    void *page,
    uint32_t payload_size,
    pacha_fd_t transfer_fd,
    uint64_t *out_result);
int64_t lpr_supervisor_call_token(
    uint32_t op,
    uint64_t token,
    pacha_fd_t transfer_fd,
    uint64_t *out_result);
int64_t lpr_supervisor_kill_pid(int32_t pid, uint32_t sig, uint64_t *out_delivered);
int64_t lpr_supervisor_terminate_self(uint32_t sig);
int lpr_supervisor_get_state(lprs_process_state_t *out_state);
int lpr_supervisor_get_owner(lprs_process_state_t *out_state, pacha_fd_t *out_process_fd);
int lpr_supervisor_list_processes(
    uint64_t offset,
    uint64_t *pids,
    uint64_t capacity,
    uint64_t *out_count);
int lpr_supervisor_set_comm(const char *path);
int lpr_supervisor_set_environ(const filed_exec_path_t *exec);
int lpr_supervisor_read_environ(uint64_t pid, uint64_t offset, uint64_t *generation,
    void *buffer, uint64_t capacity, uint64_t *length);
int lpr_supervisor_query_process(uint64_t pid, lprs_process_query_t *out);
int lpr_supervisor_query_process_resources(uint64_t pid, lprs_process_query_t *out);
int lpr_supervisor_diag_attach(void);
int64_t lpr_tty_wait(uint64_t fd, uint32_t events, unsigned *wait_not_ready __attribute__((unused)));
void lpr_fd_after_fork_child(void);
void lpr_cwd_init(void);
int64_t lpr_filed_close_handle(uint64_t handle);
int64_t lpr_filed_dup_handle(uint64_t handle, uint64_t fd_flags, uint64_t *out_handle);
/* Success consumes the supplied server lease endpoint; failure retains it. */
int64_t lpr_filed_transfer_dup_handle(
    uint64_t handle, uint64_t fd_flags, pacha_fd_t lease_fd, uint64_t *out_handle);
int64_t lpr_netd_dup_handle(uint64_t handle);
int64_t lpr_netd_close_handle(uint64_t handle);
pacha_fd_t lpr_create_standalone_wire_page(void **out_page);
void lpr_destroy_standalone_wire_page(pacha_fd_t fd, void *page);
int lpr_exec_local_fd_preserve(uint64_t fd, int *out_preserve);
int lpr_count_exec_local_fds(uint64_t *out_count);
int lpr_prepare_exec_manifest(filed_exec_path_t *exec, lpr_exec_transaction_t *transaction);
int lpr_prepare_fork_manifest(filed_exec_path_t *exec, lpr_exec_transaction_t *transaction);
int lpr_fork_transaction_prepare(lpr_exec_transaction_t *transaction);
int lpr_fork_transaction_commit_child(lpr_exec_transaction_t *transaction);
int lpr_fork_transaction_commit_parent(lpr_exec_transaction_t *transaction);
void lpr_exec_transaction_commit_self(lpr_exec_transaction_t *transaction);
void lpr_fork_transaction_rollback(lpr_exec_transaction_t *transaction);
void lpr_destroy_exec_transaction(lpr_exec_transaction_t *transaction);
int lpr_install_manifest_fds(const lpr_manifest_t *manifest);
uint64_t lpr_page_align_up(uint64_t value);
uint64_t lpr_scatter_iov(const lpr_linux_iovec_t *iov, uint64_t iov_count, const unsigned char *src, uint64_t src_len);
int64_t lpr_linux_readlinkat_to_buffer(uint64_t dirfd, uint64_t path_raw, char *target, uint64_t capacity);
int64_t lpr_linux_readlinkat(uint64_t dirfd, uint64_t path, uint64_t buf, uint64_t bufsiz);
int lpr_resolve_final_symlink_path(const char *path, const char *target, char *out, uint64_t capacity);

/* Prototypes for split runtime translation units. */
int lpr_control_dup_fd(uint64_t old_fd, uint64_t new_fd, uint64_t cloexec);
int lpr_control_require_fd(uint64_t fd);
int lpr_control_fd_active(uint64_t fd);
int lpr_control_fd_cloexec(uint64_t fd, int *out_cloexec);
int lpr_control_install_fd(
    uint64_t fd,
    uint8_t ops_id,
    uint64_t linux_flags,
    uint64_t backend_id,
    uint64_t offset);
int lpr_control_set_fd_flags(uint64_t fd, uint64_t flags);
int lpr_control_set_status_flags(uint64_t fd, uint64_t flags);
int lpr_control_set_effective_rights(uint32_t fd, uint32_t rights);
int lpr_count_exec_local_fds(uint64_t *out_count);
pacha_fd_t lpr_create_standalone_wire_page(void **out_page);
pacha_fd_t lpr_create_tty_wire_page(void **out_page);
int lpr_exec_values_prepare(filed_exec_path_t *exec, const char *path,
                            uint64_t argv, uint64_t envp, uint64_t variant);
void lpr_exec_values_destroy(filed_exec_path_t *);
int lpr_exec_local_fd_active(uint64_t fd);
int lpr_exec_local_fd_preserve(uint64_t fd, int *out_preserve);
int lpr_fd_alloc(uint64_t handle, uint64_t flags);
int lpr_fd_is_filed(uint64_t fd);
int lpr_fd_linux_visible_active(uint64_t fd);
int lpr_fd_local_active(uint64_t fd);
int lpr_fd_slot_alloc(void);
int lpr_fd_slot_alloc_from(uint64_t min_fd);
int lpr_fd_slot_available(uint64_t fd);
int lpr_fd_table_ensure_capacity(uint64_t required_capacity);
int lpr_fd_table_ensure_fd(uint64_t fd);
int lpr_fd_table_layout(
    uint64_t capacity,
    uint64_t *entry_offset,
    uint64_t *ofd_offset,
    uint64_t *backend_offset,
    uint64_t *total_bytes);
int lpr_fd_table_segment_bytes(uint64_t capacity, uint64_t element_size, uint64_t *out);
lpr_event_backend_t *lpr_event_backend(uint64_t fd);
lpr_drm_backend_t *lpr_drm_backend(uint64_t fd);
lpr_input_backend_t *lpr_input_backend(uint64_t fd);
lpr_audio_backend_t *lpr_audio_backend(uint64_t fd);
#include "lpr_audio/client.h"
lpr_filed_backend_t *lpr_filed_backend(uint64_t fd);
lpr_pipe_backend_t *lpr_pipe_backend(uint64_t fd);
lpr_socket_backend_t *lpr_socket_backend(uint64_t fd);
lpr_tty_backend_t *lpr_tty_backend(uint64_t fd);
lpr_device_backend_t *lpr_device_backend(uint64_t fd);
lpr_block_backend_t *lpr_block_backend(uint64_t fd);
lpr_dmabuf_backend_t *lpr_dmabuf_backend(uint64_t fd);
lpr_sync_file_backend_t *lpr_sync_file_backend(uint64_t fd);
lpr_epoll_backend_t *lpr_epoll_backend(uint64_t fd);
void *lpr_backend_state_from_ofd(const lpr_ofd_t *ofd);
uint8_t lpr_ofd_ops_id(const lpr_ofd_t *ofd);
int64_t lpr_backend_finish_drop(const lpr_fd_drop_t *drop);
void *lpr_backend_state_alloc(uint64_t state_bytes);
int64_t lpr_backend_state_free(void *state, uint64_t state_bytes);
uint64_t lpr_backend_state_bytes_for_ops(uint8_t ops_id);
void lpr_backend_state_after_fork_child(void);
void lpr_fd_unpin(const lpr_fd_pin_t *pin);
int64_t lpr_fd_prepare_dup(uint64_t fd);
int lpr_fd_transfer_prepare(
    const lpr_fd_pin_t *pin,
    struct unix_transfer_item *item,
    pacha_fd_t *capability_fds,
    uint32_t capability_capacity,
    uint32_t *out_capability_count);
int64_t lpr_netd_transfer_dup_handle(uint64_t handle, pacha_fd_t lease_fd);
int64_t lpr_netd_transfer_hold(uint64_t handle, pacha_fd_t lease_fd);
int64_t lpr_netd_readiness_import(lpr_socket_backend_t *socket);
int lpr_fd_transfer_stage_batch(
    const struct unix_transfer_item *items,
    uint32_t item_count,
    const pacha_fd_t *capability_fds,
    uint32_t capability_count,
    uint32_t receive_flags,
    int *out_fds);
int64_t lpr_backend_read(const lpr_fd_pin_t *pin, uint64_t buffer, uint64_t count, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_backend_write(uint64_t fd, uint64_t buffer, uint64_t count, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_backend_readv(const lpr_fd_pin_t *pin, uint64_t iov, uint64_t count, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_backend_writev(uint64_t fd, uint64_t iov, uint64_t count, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_backend_ioctl(const lpr_fd_pin_t *pin, uint64_t request, uint64_t arg, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_backend_fstat(uint64_t fd, uint64_t statbuf);
int64_t lpr_backend_mmap(
    uint64_t addr,
    uint64_t len,
    uint64_t prot,
    uint64_t flags,
    uint64_t fd,
    uint64_t offset, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_fd_dispatch_mmap(
    uint64_t addr,
    uint64_t len,
    uint64_t prot,
    uint64_t flags,
    uint64_t fd,
    uint64_t offset, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_socket_close_backend(void *state);
int lpr_install_exec_bootstrap_fd(pacha_fd_t bootstrap_fd);
int lpr_linux_default_signal_ignored(uint32_t sig);
int lpr_linux_default_signal_stops(uint32_t sig);
int lpr_linux_eventfd_active(uint64_t fd);
int lpr_linux_inotify_active(uint64_t fd);
int lpr_linux_signalfd_active(uint64_t fd);
pacha_fd_t lpr_eventfd_native_wait_fd(uint64_t fd);
void lpr_eventfd_drain_wait(uint64_t fd);
void lpr_event_backend_notify(lpr_event_backend_t *event);
int lpr_linux_timerfd_active(uint64_t fd);
int lpr_linux_drm_fd_active(uint64_t fd);
int lpr_linux_input_fd_active(uint64_t fd);
lpr_dmabuf_backend_t *lpr_dmabuf_backend(uint64_t fd);
int lpr_linux_dmabuf_fd_active(uint64_t fd);
int lpr_linux_sync_file_fd_active(uint64_t fd);
int lpr_linux_filed_fd_active(uint64_t fd);
int lpr_linux_pipe_fd_active(uint64_t fd);
int lpr_linux_process_register( int32_t linux_pid, int32_t linux_ppid, int32_t linux_sid, int32_t linux_pgrp, pacha_fd_t process_fd);
int lpr_linux_signal_pgrp(int32_t pgrp, uint32_t signo);
int lpr_linux_signal_process_fd(pacha_fd_t process_fd, uint32_t signo);
int lpr_linux_tty_fd_active(uint64_t fd);
int lpr_load_manifest(void);
int lpr_native_fd_info(uint64_t fd, struct pacha_fd_info *out);
int lpr_path_is_terminated(const char *path, uint64_t capacity);
int lpr_pipe_fd_is_active(uint64_t fd);
int lpr_pipe_track_native_fd(
    uint64_t fd,
    uint64_t native_fd,
    const struct pacha_fd_info *info);
int lpr_prepare_exec_manifest(filed_exec_path_t *exec, lpr_exec_transaction_t *transaction);
int lpr_resolve_final_symlink_path(const char *path, const char *target, char *out, uint64_t capacity);
int lpr_runtime_reserved_fd(uint64_t fd);
int lpr_supervisor_get_state(lprs_process_state_t *out_state);
int lpr_timespec_less_equal( const struct pachaos_timespec *lhs, const struct pachaos_timespec *rhs);
int lpr_tty_fd_alloc(uint64_t handle, uint64_t flags, pacha_fd_t native_wait_fd);
int64_t lpr_tty_open_peer(uint64_t fd, uint64_t flags);
int64_t lpr_drm_open_path(const char *path, uint64_t flags);
int64_t lpr_filed_device_open_route(uint32_t service, const uint8_t *statx, uint64_t flags);
int64_t lpr_drm_stat_path(const char *path, uint64_t statbuf);
int64_t lpr_drm_ioctl(const lpr_drm_backend_t *drm, uint64_t request, uint64_t arg, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_drm_close_handle(uint64_t handle);
int64_t lpr_drm_dup_handle(uint64_t handle);
int64_t lpr_drm_transfer_dup_handle(
    uint64_t handle, pacha_fd_t lease_fd, uint64_t *out_handle);
int64_t lpr_drm_prime_ref(uint32_t op, uint64_t token);
int64_t lpr_drm_prime_transfer_acquire(uint64_t token, pacha_fd_t lease_fd);
int64_t lpr_dmabuf_mmap(uint64_t fd, uint64_t address, uint64_t length,
    uint64_t prot, uint64_t flags, uint64_t offset);
void lpr_drm_after_fork_child(void);
void lpr_drm_mapping_unmapped(uint64_t address, uint64_t length);
int64_t lpr_drm_native_munmap(uint64_t address, uint64_t length);
int64_t lpr_drm_native_mmap(uint64_t fd, uint64_t address, uint64_t length,
    uint64_t prot, uint64_t flags, uint64_t offset);
int64_t lpr_drm_native_mremap(uint64_t address, uint64_t length,
    uint64_t new_length, uint64_t flags, uint64_t target);
void lpr_drm_mapping_fork_lock(void);
void lpr_drm_mapping_fork_unlock(void);
void lpr_drm_mapping_fork_child(void);
void lpr_drm_mapping_remapped(
    uint64_t old_address, uint64_t old_length,
    uint64_t new_address, uint64_t new_length);
int64_t lpr_dmabuf_ioctl(uint64_t fd, uint64_t request, uint64_t arg);
int64_t lpr_sync_file_create_signaled(void);
int64_t lpr_sync_file_install_wait(pacha_fd_t wait_fd);
pacha_fd_t lpr_sync_file_duplicate_wait(uint64_t fd);
pacha_fd_t lpr_sync_file_native_wait_fd(uint64_t fd);
uint32_t lpr_sync_file_poll_events(uint64_t fd, uint32_t events);
int64_t lpr_drm_mmap(uint64_t fd, uint64_t address, uint64_t length, uint64_t pacha_prot, uint64_t pacha_flags, uint64_t offset);
int32_t lpr_linux_alloc_child_pid(void);
int64_t lpr_close_native_fd_if_open(uint64_t fd);
int64_t lpr_control_get_fd_flags(uint64_t fd);
int64_t lpr_control_get_status_flags(uint64_t fd, uint32_t access_mode);
int64_t lpr_copy_path(char *out, uint64_t capacity, const char *path);
int64_t lpr_cwd_install(uint64_t handle);
int64_t lpr_filed_handle_path(uint64_t handle, char *out, uint64_t capacity, int cwd);
int64_t lpr_dir_handle_for(uint64_t dirfd, const char *path, uint64_t *out);
int64_t lpr_filed_close_handle(uint64_t handle);
int64_t lpr_filed_dup_handle(uint64_t handle, uint64_t fd_flags, uint64_t *out_handle);
int64_t lpr_filed_endpoint_ready(void);
int64_t lpr_filed_fd_binding(uint64_t fd);
int64_t lpr_filed_exec_self( filed_exec_path_t *exec, const lpr_exec_transaction_t *transaction, pacha_fd_t *out_process_fd, pacha_fd_t *out_thread_fd, pacha_fd_t *out_manifest_fd);
int64_t lpr_filed_io(uint32_t op, uint64_t fd, uint64_t buf, uint64_t count, uint64_t offset);
int64_t lpr_filed_poll_events(uint64_t fd, uint32_t events);
int lpr_filed_poll_needs_rescan(uint64_t fd);
int64_t lpr_filed_open_handle_at( uint64_t dirfd, const char *path, uint64_t flags, uint64_t mode, uint64_t *out_handle, uint64_t *out_kind);
int64_t lpr_filed_utimens_handle(uint64_t handle, uint64_t times_raw);
int64_t lpr_install_stdio_fd_from_tty(uint64_t tty_fd, uint64_t target_fd);
int64_t lpr_iov_scalar_io(uint64_t fd, uint64_t iov_raw, uint64_t iov_count, int write, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_linux_access(uint64_t path, uint64_t mode);
int64_t lpr_linux_chdir(uint64_t path_raw);
int64_t lpr_linux_clock_nanosleep(uint64_t clock_id, uint64_t flags, uint64_t req_raw, uint64_t rem_raw, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_linux_clone(uint64_t flags, uint64_t child_stack, uint64_t parent_tid, uint64_t child_tid, uint64_t tls);
int64_t lpr_linux_clone_frame(const struct lpr_linux_user_frame *user_frame, uint64_t flags, uint64_t child_stack, uint64_t parent_tid, uint64_t child_tid, uint64_t tls);
int64_t lpr_linux_prctl(uint64_t option, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5);
int64_t lpr_linux_close(uint64_t fd);
int64_t lpr_linux_close_range(uint64_t first, uint64_t last, uint64_t flags);
int64_t lpr_linux_dispatch_pending_signals(void);
int64_t lpr_linux_dispatch_pending_signals_with_result(int64_t interrupted_result);
int64_t lpr_linux_sync_native_signal_mask(void);
int64_t lpr_linux_dup(uint64_t fd, uint64_t min_fd, uint64_t cloexec);
int64_t lpr_linux_dup2(uint64_t old_fd, uint64_t new_fd, uint64_t flags);
int64_t lpr_linux_dup_into(uint64_t fd, int target_fd, uint64_t min_fd, uint64_t cloexec);
int64_t lpr_linux_eventfd2(uint64_t initval, uint64_t flags);
int64_t lpr_linux_signalfd4(
    uint64_t fd, uint64_t mask, uint64_t sigsetsize, uint64_t flags);
int64_t lpr_linux_timerfd_create(uint64_t clock_id, uint64_t flags);
int64_t lpr_linux_timerfd_settime(uint64_t fd, uint64_t flags, uint64_t new_value, uint64_t old_value);
int64_t lpr_linux_timerfd_gettime(uint64_t fd, uint64_t current_value);
int64_t lpr_linux_timerfd_read(uint64_t fd, uint64_t buf, uint64_t count, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_linux_inotify_init1(uint64_t flags);
int64_t lpr_linux_inotify_add_watch(uint64_t fd, uint64_t path, uint64_t mask, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_linux_inotify_rm_watch(uint64_t fd, uint64_t wd);
int64_t lpr_linux_inotify_fionread(uint64_t fd, uint64_t output);
int64_t lpr_linux_inotify_read(uint64_t fd, uint64_t buf, uint64_t count, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_linux_execve(uint64_t path_raw, uint64_t argv_raw, uint64_t envp_raw);
int64_t lpr_linux_faccessat(uint64_t dirfd, uint64_t path, uint64_t mode, uint64_t flags);
int64_t lpr_linux_fchdir(uint64_t fd, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_linux_fchmod(uint64_t fd, uint64_t mode);
int lpr_linux_proc_self_fd_number(const char *path, uint64_t *out_fd);
int lpr_linux_proc_fd_path(const char *path, uint64_t *out_fd, const char **out_tail);
int64_t lpr_linux_fchmodat(uint64_t dirfd, uint64_t path_raw, uint64_t mode, uint64_t flags);
int64_t lpr_linux_fchownat(uint64_t dirfd, uint64_t path, uint64_t owner, uint64_t group, uint64_t flags);
int64_t lpr_linux_fcntl(uint64_t fd, uint64_t cmd, uint64_t arg);
int64_t lpr_filed_record_lock(uint64_t fd, uint64_t cmd, uint64_t arg);
int64_t lpr_linux_file_vmo(uint64_t fd, uint64_t file_offset, uint64_t length, int executable, uint64_t *out_loaded, uint64_t *out_vmo_offset, int *out_pager);
int64_t lpr_linux_shared_file_vmo(uint64_t fd, uint64_t file_offset, uint64_t length, int writable, int executable, uint32_t initial_prot, uint64_t *out_file_size);
int64_t lpr_linux_flock(uint64_t fd, uint64_t operation, unsigned *wait_not_ready);
int64_t lpr_filed_close_posix_locks(const lpr_fd_pin_t *pin);
int64_t lpr_linux_fork(void);
int64_t lpr_linux_fstat(uint64_t fd, uint64_t statbuf, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_linux_statfs(uint64_t path, uint64_t statfsbuf);
int64_t lpr_linux_fstatfs(uint64_t fd, uint64_t statfsbuf);
int64_t lpr_linux_fsync(uint64_t fd);
int64_t lpr_linux_ftruncate(uint64_t fd, uint64_t length);
int64_t lpr_linux_fallocate(uint64_t fd, uint64_t mode, uint64_t offset, uint64_t length);
int64_t lpr_linux_getcwd(uint64_t buf, uint64_t size);
int64_t lpr_linux_getdents64(uint64_t fd, uint64_t buf, uint64_t count);
int64_t lpr_linux_proc_getdents64(uint64_t fd, uint64_t buf, uint64_t count);
int64_t lpr_linux_getpgid(uint64_t pid_raw);
int64_t lpr_linux_getpgrp(void);
int64_t lpr_linux_getpid(void);
int64_t lpr_linux_gettid(void);
int64_t lpr_linux_guest_tid(void);
/* The Linux TID a native thread ID has for the guest. */
int64_t lpr_linux_guest_tid_of(uint32_t native_tid);
uint64_t lpr_linux_futex_pi_tid_options(void);
int lpr_linux_thread_exists(uint64_t tid);
int64_t lpr_linux_getppid(void);
int64_t lpr_linux_getsid(uint64_t pid_raw);
int64_t lpr_linux_ioctl(uint64_t fd, uint64_t request, uint64_t arg, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_linux_kill(uint64_t pid_raw, uint64_t sig_raw);
int64_t lpr_linux_tkill(uint64_t tid_raw, uint64_t sig_raw);
int64_t lpr_linux_tgkill(uint64_t tgid_raw, uint64_t tid_raw, uint64_t sig_raw);
int64_t lpr_linux_linkat(uint64_t old_dirfd, uint64_t old_path_raw, uint64_t new_dirfd, uint64_t new_path_raw, uint64_t flags);
int64_t lpr_linux_lseek(uint64_t fd, uint64_t offset, uint64_t whence);
int64_t lpr_linux_mkdirat(uint64_t dirfd, uint64_t path_raw, uint64_t mode);
int64_t lpr_linux_memfd_create(uint64_t name_raw, uint64_t flags);
int64_t lpr_linux_mknodat(uint64_t dirfd, uint64_t path, uint64_t mode, uint64_t dev);
int64_t lpr_linux_nanosleep(uint64_t req_raw, uint64_t rem_raw, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_linux_newfstatat(uint64_t dirfd, uint64_t path_raw, uint64_t statbuf, uint64_t flags, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_linux_now(lpr_linux_timespec_t *out);
int64_t lpr_linux_open_metadata(uint64_t dirfd, uint64_t path_raw, uint64_t flags, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_linux_openat(uint64_t dirfd, uint64_t path_raw, uint64_t flags, uint64_t mode, unsigned *wait_not_ready __attribute__((unused)));
int lpr_linux_proc_snapshot_access(const char *path, uint64_t mode, uint64_t flags, int64_t *status);
int64_t lpr_linux_proc_snapshot_open(const char *path, uint64_t flags, unsigned *wait_not_ready __attribute__((unused)));
int lpr_linux_proc_root_path(const char *path, int64_t *out_status);
int lpr_linux_proc_readlink(const char *path, char *target, uint64_t capacity, int64_t *out_status);
int lpr_linux_proc_nonlink(const char *path, int64_t *out_status);
int64_t lpr_linux_proc_identity_path(uint32_t identity, char *target, uint64_t capacity);
int lpr_linux_proc_pid_directory(const char *path, uint64_t *out_pid, int64_t *out_status);
int64_t lpr_linux_openat_once(uint64_t dirfd, uint64_t path_raw, uint64_t flags, uint64_t mode, uint64_t *out_kind, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_linux_pipe2(uint64_t fds_raw, uint64_t flags);
int64_t lpr_linux_pread64(uint64_t fd, uint64_t buf, uint64_t count, uint64_t offset);
int64_t lpr_linux_pread_to_vmo( uint64_t fd, uint64_t vmo_fd, uint64_t vmo_offset, uint64_t count, uint64_t file_offset);
int64_t lpr_linux_read(uint64_t fd, uint64_t buf, uint64_t count, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_drm_read_events(uint64_t fd, uint64_t buf, uint64_t count, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_drm_poll_events(uint64_t fd, uint32_t events);
pacha_fd_t lpr_drm_native_wait_fd(uint64_t fd);
int64_t lpr_linux_readlink(uint64_t path, uint64_t buf, uint64_t bufsiz);
int64_t lpr_linux_readlinkat_to_buffer(uint64_t dirfd, uint64_t path_raw, char *target, uint64_t capacity);
int64_t lpr_linux_readv(uint64_t fd, uint64_t iov_raw, uint64_t iov_count, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_linux_renameat(uint64_t old_dirfd, uint64_t old_path_raw, uint64_t new_dirfd, uint64_t new_path_raw);
int lpr_linux_utimens_both_omit(const lpr_linux_timespec_t *times);
int64_t lpr_linux_rt_sigaction(uint64_t sig_raw, uint64_t act_raw, uint64_t oldact_raw, uint64_t sigsetsize);
int64_t lpr_linux_rt_sigprocmask(uint64_t how, uint64_t set_raw, uint64_t oldset_raw, uint64_t sigsetsize);
int64_t lpr_linux_rt_sigpending(uint64_t set_raw, uint64_t sigsetsize);
int64_t lpr_linux_rt_sigtimedwait(
    uint64_t set_raw,
    uint64_t info_raw,
    uint64_t timeout_raw,
    uint64_t sigsetsize, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_linux_sigaltstack(uint64_t ss_raw, uint64_t old_ss_raw);
void lpr_linux_signal_runtime_init(void);
void lpr_linux_fault_runtime_init(void);
void lpr_linux_fault_runtime_destroy(void);
void lpr_linux_signal_after_fork_child(void);
void lpr_linux_deliver_native_pending_frame(int64_t interrupted_result);
/* The output is owned by this call chain, consumed only after pins/RPCs unwind.
 * NOT_READY is authoritative even before the sender copies out its hint. */
void lpr_linux_deliver_native_pending_frame_after_wait(
    int64_t interrupted_result, unsigned *wait_not_ready);
void *lpr_linux_async_signal_prepare(void *native_frame);
_Noreturn void lpr_linux_rt_sigreturn_frame(const struct lpr_linux_user_frame *frame);
_Noreturn void lpr_linux_rt_sigreturn_body(void *body);
int64_t lpr_linux_setpgid(uint64_t pid_raw, uint64_t pgid_raw);
int64_t lpr_linux_set_tid_address(uint64_t tid_address);
int64_t lpr_linux_setsid(void);
int64_t lpr_linux_symlinkat(uint64_t target_raw, uint64_t new_dirfd, uint64_t linkpath_raw);
int64_t lpr_linux_sync(void);
int64_t lpr_linux_syncfs(uint64_t fd);
int64_t lpr_linux_try_wait_process_fd(uint64_t process_fd, uint64_t *out_exit_code);
int64_t lpr_linux_unlinkat(uint64_t dirfd, uint64_t path_raw, uint64_t flags);
int64_t lpr_linux_utimensat(uint64_t dirfd, uint64_t path_raw, uint64_t times, uint64_t flags);
int64_t lpr_linux_validate_timespec(const struct pachaos_timespec *ts);
int64_t lpr_linux_vfork(void);
int64_t lpr_linux_wait4(uint64_t pid, uint64_t status_raw, uint64_t options, uint64_t rusage, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_linux_wait_process_fd(uint64_t process_fd, uint64_t *out_exit_code, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_linux_write(uint64_t fd, uint64_t buf, uint64_t count, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_linux_writev(uint64_t fd, uint64_t iov_raw, uint64_t iov_count, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_pacha_clock_gettime(uint64_t clock_id, struct pachaos_timespec *out);
int64_t lpr_pacha_nanosleep(const struct pachaos_timespec *req);
int64_t lpr_pacha_status_to_errno(int64_t status);
int64_t lpr_pipe_wait(uint64_t fd, uint32_t events, uint64_t min_write_bytes, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_process_client_call( uint64_t *request_counter, int64_t (*status_to_errno)(int64_t status), uint32_t op, pacha_fd_t page_fd, void *page, uint32_t payload_size, pacha_fd_t transfer_fd, uint64_t *out_result);
int64_t lpr_process_client_call_token( uint64_t *request_counter, int64_t (*status_to_errno)(int64_t status), pacha_fd_t (*create_page)(void **out_page), void (*destroy_page)(pacha_fd_t fd, void *page), uint32_t op, uint64_t token, pacha_fd_t transfer_fd, uint64_t *out_result);
int64_t lpr_supervisor_call( uint32_t op, pacha_fd_t page_fd, void *page, uint32_t payload_size, pacha_fd_t transfer_fd, uint64_t *out_result);
int64_t lpr_supervisor_call_token( uint32_t op, uint64_t token, pacha_fd_t transfer_fd, uint64_t *out_result);
int64_t lpr_supervisor_cwd_set(uint64_t handle, const char *path);
int64_t lpr_supervisor_kill_pid(int32_t pid, uint32_t sig, uint64_t *out_delivered);
int64_t lpr_termd_call( uint32_t op, pacha_fd_t page_fd, void *page, uint32_t payload_size, uint64_t *out_result);
int64_t lpr_termd_call_with_fd(uint32_t op,pacha_fd_t page_fd,void *page,uint32_t payload_size,pacha_fd_t transfer_fd,uint64_t *out_result);
int64_t lpr_termd_call_handle(uint32_t op, uint64_t handle, uint64_t *out_result);
int64_t lpr_termd_transfer_dup_handle(uint64_t handle, pacha_fd_t lease_fd, uint64_t *out_handle);
int64_t lpr_tty_io(uint64_t op, uint64_t fd, uint64_t buf, uint64_t count, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_tty_ioctl(uint64_t fd, uint64_t request, uint64_t arg);
int64_t lpr_tty_seek(const lpr_tty_backend_t *tty, uint64_t offset, uint64_t whence);
int64_t lpr_tty_open_path(const char *path, uint64_t flags);
int64_t lpr_tty_session_info(uint64_t sid,uint64_t *device,uint64_t *pgrp,uint64_t *ready);
int64_t lpr_tty_wait(uint64_t fd, uint32_t events, unsigned *wait_not_ready __attribute__((unused)));
uint16_t lpr_control_fd_flags_from_fcntl(uint64_t flags);
uint16_t lpr_control_fd_flags_from_linux(uint64_t flags);
uint16_t lpr_dirent_reclen(uint64_t name_len);
uint32_t lpr_control_merge_backend_flags( uint32_t old_flags, uint16_t fd_flags, uint32_t status_flags);
uint32_t lpr_control_status_flags_from_linux(uint64_t flags);
uint32_t lpr_control_status_flags_to_linux(uint32_t status);
uint32_t lpr_fd_table_live_ofd_count(const lpr_fd_table_t *table);
uint32_t lpr_fd_table_open_count(const lpr_fd_table_t *table);
uint32_t lpr_linux_eventfd_poll_events(uint64_t fd, uint32_t events, unsigned *wait_not_ready __attribute__((unused)));
uint32_t lpr_linux_signalfd_poll_events(uint64_t fd, uint32_t events);
uint32_t lpr_linux_timerfd_poll_events(uint64_t fd, uint32_t events);
uint32_t lpr_linux_inotify_poll_events(uint64_t fd, uint32_t events, unsigned *wait_not_ready __attribute__((unused)));
int64_t lpr_timerfd_remaining_ns(uint64_t fd, uint64_t *out_remaining_ns);
uint32_t lpr_linux_first_pending_signal(uint64_t mask);
uint64_t lpr_signalfd_union_mask(void);
void lpr_signalfd_refresh_mask(void);
int lpr_signalfd_enqueue(uint32_t sig);
int64_t lpr_linux_signalfd_read(uint64_t fd, uint64_t buf, uint64_t count, unsigned *wait_not_ready __attribute__((unused)));
uint32_t lpr_linux_pipe_poll_events(uint64_t fd, uint32_t events);
uint32_t lpr_linux_tty_poll_events(uint64_t fd, uint32_t events);
uint32_t lpr_pipe_flags_from_info(const struct pacha_fd_info *info);
uint32_t lpr_pipe_poll_events_from_pacha(uint64_t native_fd, uint64_t events);
uint64_t lpr_align_up_4096(uint64_t value);
uint64_t lpr_align_up_pow2(uint64_t value, uint64_t align);
uint64_t lpr_fd_table_next_capacity(uint64_t required_capacity);
uint64_t lpr_filed_control_offset(uint64_t fd);
uint64_t lpr_linux_filed_fd_handle(uint64_t fd);
int lpr_linux_device_fd_active(uint64_t fd);
uint64_t lpr_linux_ignored_signal_mask(void);
uint64_t lpr_linux_signal_bit(uint32_t sig);
uint64_t lpr_linux_unblockable_signal_mask(void);
uint64_t lpr_open_flags(uint64_t flags);
uint64_t lpr_open_rights(uint64_t flags);
uint64_t lpr_page_align_up(uint64_t value);
uint64_t lpr_parse_hvc_index(const char *path);
uint64_t lpr_parse_pts_index(const char *path);
uint64_t lpr_pipe_flags_to_pacha(uint64_t flags);
uint64_t lpr_pipe_poll_events_to_pacha(uint32_t events);
uint64_t lpr_pipe_rights(int readable);
uint64_t lpr_pipe_writev_wait_min(uint64_t iov_raw, uint64_t iov_count);
uint64_t lpr_scatter_iov( const lpr_linux_iovec_t *iov, uint64_t iov_count, const unsigned char *src, uint64_t length);
uint8_t lpr_dtype_from_mode(uint64_t mode);
int64_t lpr_close_local_state_before_self_exec(lpr_exec_transaction_t *transaction);
void lpr_control_close_fd(uint64_t fd);
int64_t lpr_control_close_fd_status(uint64_t fd);
int64_t lpr_filed_io_handle(uint32_t op, uint64_t handle,
    uint64_t buf, uint64_t count, uint64_t offset);
int64_t lpr_filed_fstat_pinned(const lpr_fd_pin_t *pin, uint64_t statbuf);
void lpr_control_sync_backend_flags(uint64_t fd);
void lpr_cwd_init(void);
void lpr_cwd_set_root(void);
void lpr_destroy_exec_transaction(lpr_exec_transaction_t *transaction);
void lpr_destroy_standalone_wire_page(pacha_fd_t fd, void *page);
void lpr_destroy_tty_wire_page(pacha_fd_t fd, void *page);
void lpr_fd_arrays_init(void);
void lpr_state_lock(volatile uint32_t *word);
void lpr_state_unlock(volatile uint32_t *word);
uint64_t lpr_next_request_id(volatile uint64_t *counter);
void lpr_linux_exit_thread(uint64_t code) __attribute__((noreturn));
/* do_exit(SIG) for this thread: only it ends, unless it is the last one,
 * when the process ends by SIG. */
void lpr_linux_exit_thread_signaled(uint32_t sig) __attribute__((noreturn));
/* Deliver the forced SIGSYS of a SECCOMP_RET_TRAP for the syscall NR the
 * guest issued with FRAME, which does not run. */
void lpr_linux_seccomp_trap_syscall(const struct lpr_linux_user_frame *frame,
    int32_t nr, uint32_t data) __attribute__((noreturn));
void lpr_linux_exit_group(uint64_t code) __attribute__((noreturn));
int64_t lpr_linux_unmapself_exit(uint64_t base, uint64_t size);
void lpr_clone_thread_entry(void) __attribute__((noreturn));
const struct lpr_linux_user_frame *lpr_clone_thread_bootstrap(lpr_thread_record_t *record);
int lpr_thread_current_record(lpr_thread_record_t **out);
void lpr_filed_control_advance_offset(uint64_t fd, uint64_t old_offset, uint64_t amount);
void lpr_filed_control_set_offset(uint64_t fd, uint64_t offset);
int64_t lpr_filed_session_drop(void);
void lpr_fill_termd_caller(uint64_t *session_id, uint64_t *process_id, uint64_t *pgrp_id);
void lpr_fill_termd_signal_state(uint64_t *signal_mask, uint64_t *signal_ignored);
void lpr_linux_apply_pending_fork_child(void);
void lpr_thread_after_fork_child(void);
void lpr_linux_ensure_default_stdio(unsigned *wait_not_ready __attribute__((unused)));
void lpr_linux_exit_for_signal(uint32_t sig) __attribute__((noreturn));
void lpr_signal_source_diag(
    const char *source, uint32_t sig, uint64_t arg0, uint64_t arg1);
void lpr_linux_prepare_process_exit(uint64_t exit_code);
void lpr_linux_process_clear_children(void);
void lpr_linux_process_state_init(void);
int lpr_linux_pump_tty_signals(void);
void lpr_linux_queue_signal(uint32_t sig);
void lpr_linux_raise_sigpipe(void);
void lpr_fd_after_fork_child(void);
void lpr_timespec_subtract( const struct pachaos_timespec *end, const struct pachaos_timespec *start, struct pachaos_timespec *out);
void lpr_trace_clone_args(uint64_t flags, uint64_t child_stack, uint64_t parent_tid, uint64_t child_tid);
void lpr_trace_clone_frame(const char *event, const struct lpr_linux_user_frame *frame, int64_t status);
void lpr_trace_process_event(const char *event, uint64_t a, uint64_t b, int64_t status);
void lpr_trace_readv_size(uint64_t fd, uint64_t iov_count, uint64_t requested, uint64_t coalesced, uint64_t offset);
void lpr_trace_readv_to_vmo_status(uint64_t fd, uint64_t requested, int64_t status);
void lpr_write_linux_stat(void *statbuf, const uint8_t *wire);
int64_t lpr_linux_statx(uint64_t dirfd, uint64_t path, uint64_t flags, uint64_t mask, uint64_t statxbuf, unsigned *wait_not_ready __attribute__((unused)));
void lpr_zero_bytes(void *ptr, uint64_t len);

#if defined(LPR_GLYCIN_DIAG) && LPR_GLYCIN_DIAG
extern uint32_t lpr_glycin_diag_armed;
extern uint32_t lpr_glycin_diag_socket_fd;
extern uint32_t lpr_glycin_diag_follow_budget;
void lpr_glycin_diag_arm(const char *reason);
void lpr_glycin_diag_event(
    const char *event,
    uint64_t a,
    uint64_t b,
    uint64_t c,
    int64_t result);
#if defined(LPR_WAIT_ENTRY_DIAG) && LPR_WAIT_ENTRY_DIAG
void lpr_wait_native_diag_event(
    const char *stage,
    uint64_t fd,
    uint64_t events,
    uint64_t leaf_count,
    uint64_t timeout_ticks,
    int64_t status);
#endif
#endif

int lpr_input_prepare_wait(uint64_t fd);
void lpr_input_mark_hangup(uint64_t fd);
int64_t lpr_input_poll_sequence(uint64_t fd, uint32_t events, struct unix_poll_sequence *sequence);
int lpr_input_prepare_wait_sequence(uint64_t fd, uint32_t events, uint32_t ignore, const struct unix_poll_sequence *sequence);

#endif

#include "lpr_cgroup.h"

int64_t lpr_linux_proc_openat(uint64_t dirfd, const char *path, uint64_t flags, unsigned *wait_not_ready);
