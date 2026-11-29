#pragma once

#include <stdint.h>
#include <pacha/abi.h>

enum {
    LPR_FD_OPS_NONE = 0u,
    LPR_FD_OPS_FILED = 1u,
    LPR_FD_OPS_CGROUP = 2u,
    LPR_FD_OPS_DEVICE = 3u,
    LPR_FD_OPS_TTY = 4u,
    LPR_FD_OPS_DRM = 5u,
    LPR_FD_OPS_INPUT = 6u,
    LPR_FD_OPS_AUDIO = 7u,
    LPR_FD_OPS_PIPE = 8u,
    LPR_FD_OPS_EVENT = 9u,
    LPR_FD_OPS_SOCKET = 10u,
    LPR_FD_OPS_UNIX = 11u,
    LPR_FD_OPS_EPOLL = 12u,
    LPR_FD_OPS_DMABUF = 13u,
    LPR_FD_OPS_SYNC_FILE = 14u,
    LPR_FD_OPS_INSTALL_DISK = 15u,
    LPR_FD_OPS_COUNT = 16u,

    LPR_FD_ENTRY_CLOEXEC = 1u << 0,

    LPR_OFD_NONBLOCK = 1u << 0,
    LPR_OFD_APPEND = 1u << 1,

    LPR_FD_RIGHT_READ = 1u << 0,
    LPR_FD_RIGHT_WRITE = 1u << 1,
    LPR_FD_RIGHT_IOCTL = 1u << 2,
    LPR_FD_RIGHT_STAT = 1u << 3,
    LPR_FD_RIGHT_MMAP = 1u << 4,
    LPR_FD_RIGHT_DUP = 1u << 5,

    LPR_BACKEND_TRANSFER_LEASE = 1u << 7,

    /* Temporary D-Bus wait-path diagnostic marker. */
    LPR_SOCKET_DIAG_DBUS = 1u << 0,

};

typedef uint32_t lpr_linux_fd_t;

typedef struct lpr_native_fd {
    pacha_fd_t raw;
} lpr_native_fd_t;

/* Private backend identity; low reserved1 bits remain memfd seal state. */
#define LPR_FILED_PROC_FD_DIRECTORY 0x80u
/* reserved2 also carries LPR_BACKEND_TRANSFER_LEASE in bit 7. */
#define LPR_FILED_PROC_ID_MASK 0xffffff7fu

typedef struct lpr_filed_backend {
    uint8_t active;
    uint16_t mode;
    uint8_t reserved1;
    uint32_t flags;
    uint64_t handle;
    lpr_native_fd_t lease_fd;
    uint32_t reserved2;
    uint64_t lease_handle;
} lpr_filed_backend_t;

/* The shared description contains only unprivileged offset/notification state.
 * Object identity stays in this record and is validated by LPRS on each RPC. */
typedef struct lpr_cgroup_backend {
    uint8_t active, kind;
    uint16_t reserved;
    uint32_t flags;
    uint64_t id;
    lpr_native_fd_t description_fd;
    uint32_t reserved2;
    uint64_t description_map;
} lpr_cgroup_backend_t;

typedef struct lpr_pipe_backend {
    uint8_t active;
    uint8_t pipe_id;
    uint8_t readable;
    uint8_t writable;
    uint32_t flags;
    uint64_t last_wait_events;
    uint64_t last_wait_result;
    lpr_native_fd_t native;
    uint32_t reserved0;
} lpr_pipe_backend_t;

typedef struct lpr_event_backend {
    uint8_t active;
    uint8_t subtype;
    uint8_t notify_pending;
    uint8_t reserved1;
    uint32_t flags;
    uint64_t counter;
    union {
        uint64_t deadline_ns;
        uint64_t counter_map; /* eventfd's shared open-description counter */
    };
    uint64_t interval_ns;
    union {
        struct {
            int32_t clock_id;
            uint32_t reserved2;
        };
        lpr_native_fd_t counter_fd; /* eventfd's shared counter VMO */
    };
    lpr_native_fd_t wait_fd;
    lpr_native_fd_t notify_fd;
} lpr_event_backend_t;

enum {
    LPR_EVENT_BACKEND_EVENTFD = 0u,
    LPR_EVENT_BACKEND_TIMERFD = 1u,
    LPR_EVENT_BACKEND_SIGNALFD = 2u,
    LPR_EVENT_BACKEND_INOTIFY = 3u,
    LPR_EVENT_BACKEND_PIDFD = 4u,
};

typedef struct lpr_tty_backend {
    uint8_t active;
    uint8_t reserved0;
    uint16_t reserved1;
    uint32_t flags;
    uint64_t handle;
    lpr_native_fd_t wait_fd;
    lpr_native_fd_t lease_fd;
    /* Pinned FileD inode; independent of terminal I/O and pathname lifetime. */
    lpr_filed_backend_t metadata;
} lpr_tty_backend_t;

enum {
    LPR_TTY_BACKEND_PTY_MASTER = 1u,
    LPR_TTY_BACKEND_PTY_SLAVE = 2u,
};

typedef struct lpr_device_backend {
    uint8_t active;
    uint8_t major;
    uint8_t minor;
    uint8_t reserved0;
    uint32_t flags;
    lpr_native_fd_t description_fd;
    uint32_t reserved1;
    uint64_t description_map;
} lpr_device_backend_t;

typedef struct lpr_block_backend {
    uint8_t active;
    uint8_t device_kind;
    uint8_t reserved0[2];
    uint32_t flags;
    uint64_t size;
} lpr_block_backend_t;

enum {
    LPR_INSTALL_DEVICE_TARGET = 0u,
    LPR_INSTALL_DEVICE_MEDIA = 1u,
    LPR_INSTALL_DEVICE_ROOT = 2u,
    LPR_INSTALL_DEVICE_COUNT = 3u,
};

typedef struct lpr_drm_backend {
    uint8_t active;
    uint8_t node_kind;
    uint16_t reserved1;
    uint32_t flags;
    uint64_t handle;
    lpr_native_fd_t wait_fd;
    lpr_native_fd_t lease_fd;
} lpr_drm_backend_t;

enum {
    LPR_DRM_NODE_PRIMARY = 0u,
    LPR_DRM_NODE_UDMABUF = 1u,
    LPR_DRM_NODE_RENDER = 2u,
};

typedef struct lpr_input_backend {
    uint8_t active;
    uint8_t event_index;
    uint16_t reserved1;
    uint32_t flags;
    uint64_t handle;
    lpr_native_fd_t wait_fd;
    lpr_native_fd_t lease_fd;
    lpr_native_fd_t ring_fd;
    uint64_t ring_address;
} lpr_input_backend_t;

typedef struct lpr_audio_backend {
    uint8_t active;
    uint8_t reserved[3];
    uint32_t flags;
    lpr_native_fd_t native;
} lpr_audio_backend_t;

typedef struct lpr_dmabuf_backend {
    uint8_t active;
    uint8_t writable;
    uint16_t reserved0;
    uint32_t flags;
    uint64_t token;
    uint64_t size;
    lpr_native_fd_t native;
    lpr_native_fd_t lease_fd;
} lpr_dmabuf_backend_t;

typedef struct lpr_sync_file_backend {
    uint8_t active;
    uint8_t reserved0;
    uint16_t reserved1;
    uint32_t flags;
    lpr_native_fd_t wait_fd;
    uint32_t reserved2;
} lpr_sync_file_backend_t;

typedef struct lpr_socket_backend {
    uint8_t active;
    uint8_t type;
    uint8_t readable_hint;
    uint8_t write_blocked;
    uint8_t connected;
    uint8_t connecting;
    uint8_t domain;
    uint8_t netlink_passcred;
    uint16_t protocol;
    uint32_t flags;
    uint32_t sndbuf;
    uint32_t rcvbuf;
    int32_t reuseaddr;
    int32_t keepalive;
    int32_t tcp_nodelay;
    int32_t sndtimeo_ms;
    int32_t rcvtimeo_ms;
    uint64_t handle;
    int32_t last_error;
    uint32_t local_addr_be;
    uint16_t local_port_be;
    uint16_t local_addr_mapped;
    uint32_t peer_addr_be;
    uint16_t peer_port_be;
    uint16_t reserved1;
    int32_t peer_pid;
    uint32_t peer_uid;
    uint32_t peer_gid;
    lpr_native_fd_t wait_fd;
    lpr_native_fd_t lease_fd;
    uint64_t readiness_address;
    uint32_t readiness_lock;
    int32_t poll_watch; /* 0 empty, -1 exclusively held, otherwise a private FD. */
} lpr_socket_backend_t;

typedef struct lpr_epoll_backend {
    uint8_t active;
    uint8_t reserved0;
    uint16_t reserved1;
    uint32_t flags;
    uint64_t instance;
    uint64_t map_bytes;
    lpr_native_fd_t wait_fd;
    lpr_native_fd_t notify_fd;
} lpr_epoll_backend_t;

typedef struct lpr_backend_ref {
    uint32_t index;
    uint32_t generation;
} lpr_backend_ref_t;

typedef struct lpr_linux_fd_entry {
    uint8_t active; /* 0 free, 1 visible, 2 reserved SCM import */
    uint8_t reserved0;
    uint16_t fd_flags;
    uint32_t ofd_index;
    uint32_t ofd_generation;
    uint32_t effective_rights;
} lpr_fd_entry_t;

typedef struct lpr_ofd {
    uint8_t active;
    uint8_t closing;
    uint16_t access_mode;
    uint32_t refcount;
    uint32_t pin_count;
    uint32_t status_flags;
    uint32_t rights_ceiling;
    uint32_t generation;
    uint32_t reserved0;
    uint64_t offset;
    lpr_backend_ref_t backend;
} lpr_ofd_t;

typedef struct lpr_backend_record {
    uint8_t active;
    uint8_t ops_id;
    uint16_t reserved0;
    uint32_t generation;
    uint64_t state_bytes;
    void *state;
} lpr_backend_record_t;

typedef void (*lpr_futex_wait_fn)(volatile uint32_t *word, uint32_t expected);
typedef void (*lpr_futex_wake_fn)(volatile uint32_t *word, uint32_t count);

typedef struct lpr_lock {
    volatile uint32_t word;
    const volatile uint32_t *thread_count;
    lpr_futex_wait_fn futex_wait;
    lpr_futex_wake_fn futex_wake;
} lpr_lock_t;

typedef struct lpr_fd_table {
    lpr_fd_entry_t *entries;
    uint32_t entry_count;
    lpr_ofd_t *ofds;
    uint32_t ofd_count;
    /* Exclusive upper bound of slots ever occupied by an epoll OFD. */
    uint32_t epoll_ofd_limit;
    lpr_backend_record_t *backends;
    uint32_t backend_count;
    uint32_t generation;
    /* Linux admission policy, protected by lock together with FD publication.
     * Lowering it never invalidates an existing entry or a pinned OFD. */
    uint64_t nofile_soft;
    uint64_t nofile_hard;
    lpr_lock_t lock;
} lpr_fd_table_t;

typedef struct lpr_fd_install {
    uint8_t ops_id;
    uint16_t fd_flags;
    uint16_t access_mode;
    uint32_t status_flags;
    uint32_t rights;
    uint64_t offset;
    void *backend_state;
    uint64_t backend_state_bytes;
} lpr_fd_install_t;

typedef struct lpr_fd_pin {
    lpr_linux_fd_t fd;
    uint16_t fd_flags;
    uint16_t access_mode;
    uint32_t effective_rights;
    uint32_t status_flags;
    uint32_t ofd_index;
    uint32_t ofd_generation;
    uint32_t backend_index;
    uint32_t backend_generation;
    uint8_t ops_id;
    uint8_t reserved0[7];
    uint64_t offset;
    void *state;
} lpr_fd_pin_t;

typedef struct lpr_fd_drop {
    uint8_t ready;
    uint8_t ops_id;
    uint16_t reserved0;
    uint32_t backend_generation;
    uint64_t state_bytes;
    void *state;
} lpr_fd_drop_t;

void lpr_fd_table_init(
    lpr_fd_table_t *table,
    lpr_fd_entry_t *entries,
    uint32_t entry_count,
    lpr_ofd_t *ofds,
    uint32_t ofd_count,
    lpr_backend_record_t *backends,
    uint32_t backend_count);
void lpr_fd_table_configure_lock(
    lpr_fd_table_t *table,
    const volatile uint32_t *thread_count,
    lpr_futex_wait_fn futex_wait,
    lpr_futex_wake_fn futex_wake);
void lpr_fd_table_lock(lpr_fd_table_t *table);
void lpr_fd_table_unlock(lpr_fd_table_t *table);

int lpr_fd_table_install_at(
    lpr_fd_table_t *table,
    lpr_linux_fd_t fd,
    const lpr_fd_install_t *install);
int lpr_fd_table_alloc(
    lpr_fd_table_t *table,
    lpr_linux_fd_t min_fd,
    const lpr_fd_install_t *install,
    lpr_linux_fd_t *out_fd);
int lpr_fd_table_alloc_batch(
    lpr_fd_table_t *table,
    lpr_linux_fd_t min_fd,
    const lpr_fd_install_t *installs,
    uint32_t install_count,
    const lpr_linux_fd_t *excluded_fds,
    uint32_t excluded_count,
    lpr_linux_fd_t *out_fds);
int lpr_fd_table_close(
    lpr_fd_table_t *table,
    lpr_linux_fd_t fd,
    lpr_fd_drop_t *out_drop);
/* A bind may block while another thread replaces the numeric descriptor.
 * Detach only the OFD pinned before that bind, never the replacement. */
int lpr_fd_table_close_pinned(lpr_fd_table_t *table,
    const lpr_fd_pin_t *pin, lpr_fd_drop_t *out_drop);
/* Reserve all resources before the broker consumes a rights-bearing record.
 * Reserved entries cannot be pinned, closed, duplicated or overwritten. */
int lpr_fd_table_stage_batch(lpr_fd_table_t *table,
    const lpr_fd_install_t *installs, uint32_t count, lpr_linux_fd_t *fds);
int lpr_fd_table_publish_batch(lpr_fd_table_t *table,
    const lpr_linux_fd_t *fds, uint32_t count);
int lpr_fd_table_abort_staged(lpr_fd_table_t *table,
    lpr_linux_fd_t fd, lpr_fd_drop_t *drop);
int lpr_fd_table_dup(
    lpr_fd_table_t *table,
    lpr_linux_fd_t old_fd,
    lpr_linux_fd_t min_fd,
    uint16_t new_fd_flags,
    lpr_linux_fd_t *out_fd);
int lpr_fd_table_dup_excluding(lpr_fd_table_t *table,
    lpr_linux_fd_t old_fd, lpr_linux_fd_t min_fd, uint16_t new_fd_flags,
    const lpr_linux_fd_t *excluded, uint32_t excluded_count,
    lpr_linux_fd_t *out_fd);
/* Atomic dup2 replacement; finish the displaced backend after unlocking. */
int lpr_fd_table_dup_replace(lpr_fd_table_t *table,
    lpr_linux_fd_t old_fd, lpr_linux_fd_t new_fd, uint16_t new_fd_flags,
    lpr_fd_drop_t *drop);
int lpr_fd_table_dup_at(
    lpr_fd_table_t *table,
    lpr_linux_fd_t old_fd,
    lpr_linux_fd_t new_fd,
    uint16_t new_fd_flags);
int lpr_fd_table_pin(
    lpr_fd_table_t *table,
    lpr_linux_fd_t fd,
    lpr_fd_pin_t *out_pin);
int lpr_fd_table_unpin(
    lpr_fd_table_t *table,
    const lpr_fd_pin_t *pin,
    lpr_fd_drop_t *out_drop);
int lpr_fd_table_seek_pinned(
    lpr_fd_table_t *table,
    const lpr_fd_pin_t *pin,
    int64_t delta,
    uint32_t whence,
    uint64_t *out_offset);

int lpr_fd_table_get_fd_flags(const lpr_fd_table_t *table, lpr_linux_fd_t fd, uint16_t *out_flags);
int lpr_fd_table_set_fd_flags(lpr_fd_table_t *table, lpr_linux_fd_t fd, uint16_t flags);
int lpr_fd_table_get_status_flags(const lpr_fd_table_t *table, lpr_linux_fd_t fd, uint32_t *out_flags);
int lpr_fd_table_set_status_flags(lpr_fd_table_t *table, lpr_linux_fd_t fd, uint32_t flags);
int lpr_fd_table_get_offset(const lpr_fd_table_t *table, lpr_linux_fd_t fd, uint64_t *out_offset);
int lpr_fd_table_set_offset(lpr_fd_table_t *table, lpr_linux_fd_t fd, uint64_t offset);
int lpr_fd_table_get_refcount(const lpr_fd_table_t *table, lpr_linux_fd_t fd, uint32_t *out_refcount);
/* 0: same open file description, 1: distinct, -1: invalid descriptor. */
int lpr_fd_table_compare_ofd(const lpr_fd_table_t *table,
    lpr_linux_fd_t first, lpr_linux_fd_t second);
uint32_t lpr_fd_table_open_count(const lpr_fd_table_t *table);
uint32_t lpr_fd_table_live_ofd_count(const lpr_fd_table_t *table);

/* Linux errno results; a null new_limit only snapshots the current policy.
 * The old value is written only after validating the requested transition. */
int lpr_fd_table_prlimit(lpr_fd_table_t *table, const uint64_t *new_limit,
    uint64_t *old_limit);
uint64_t lpr_fd_table_soft_limit(lpr_fd_table_t *table);
