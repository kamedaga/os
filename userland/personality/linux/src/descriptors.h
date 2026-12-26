#pragma once
#include "runtime.h"
#include "../../../netd/include/netd/socket.h"
#include <pacha/channel.h>
#include <poll.h>
#include <pthread.h>
#include <time.h>
#include <stdatomic.h>

enum kind {
    PIPE_IN, PIPE_OUT, COUNTER, TIMER, SIGNALS, QUEUE, FIFO,
    MEMFILE, VIRTUAL, LOCAL_SOCKET, PIDFD, NOTIFY,
    NETWORK_SOCKET, NETWORK_TUN, TERMINAL, INPUT_DEVICE, DMA_BUF
};

/* 同じ PTY 番号が再利用されても、開いていた端をキーで識別する。
 * 番号は devpts のパスと stat の生成に使う。 */
struct terminal_ref {
    uint64_t key[2];
    int number;
    int master;
};

/* dup は同じ記述を参照する。fork 後も可変なフラグとマスクは共有し、
 * Task 固有のハンドルと参照数は各 Task が別々に管理する。 */
struct shared_state {
    atomic_int flags;
    _Atomic uint64_t mask;
    pthread_mutex_t mutex;
    long length, position;
    unsigned seals, uid, gid;
    struct net_key socket_key;
    int socket_type;
    bool netlink;
    uint8_t netlink_protocol;
    bool netlink_pktinfo;
    struct terminal_ref terminal;
};

struct description {
    struct description *next, *queue_next;
    enum kind kind;
    unsigned watches;
    unsigned refs;
    int handle, clock, token, writer, state_fd;
    uint64_t origin;
    struct shared_state *state;
    struct virtual_file *file;
    struct drm_file *drm;
    struct input_stream *input;
    int input_fd;
    int monitor_fd;
    struct monitor *monitor;
    struct description *next_monitor;
    struct interest *direct, *local;
    int local_first;
    int wake_tx, wake_rx;
    int waiters, wake_pending;
};

/* 番号表が記述を所有する。参照先は最後の close まで有効。 */
struct description *description_for(int index);
uint64_t file_identity(int fd);
void inherit_identity(int fd, uint64_t id);
int file_cloexec(int index);

struct stat;
int terminal_events(struct description *);
long terminal_call(struct description *, registers *);
int terminal_next(int start);
int terminal_open(int number, int flags);
int terminal_number(const char *path);
int terminal_stat(const struct terminal_ref *, struct stat *);
int terminal_metadata(int number, int op, int target, int value);
const char *terminal_name(const struct description *);

int input_open(unsigned index, int flags);
int input_restore(struct description *, int);
void input_close(struct description *);
long input_call(struct description *, registers *);
int input_ready(struct description *, unsigned);
int drm_open(struct description *, int);
int drm_export(struct drm_file *, struct pacha_message *);
int drm_import(struct description *, int primary, struct ipc_inbox *);
void drm_close(struct drm_file *);
long drm_ioctl(struct drm_file *, unsigned, void *);
long drm_read(struct drm_file *, struct description *, void *, size_t);
int drm_events(struct drm_file *, unsigned);
int drm_event_fd(struct drm_file *);
long drm_map(struct drm_file *, long, size_t, int, int, long);
long memory_map_fd(int, long, size_t, int, int, long, int);
int native_file(int index);
int reserve_handles(unsigned needed);
int inherited_index(struct description *, int);
int stage_descriptions(struct lprs_arguments *);
int stage_description(struct lprs_arguments *, struct description *, int, int);
int stage_close(struct lprs_arguments *, struct description *);
int stage_record(struct lprs_arguments *, struct lprs_inherited, struct pacha_message *);
int stage_interests(struct lprs_arguments *, struct description *, int);
int restore_interest(const struct lprs_inherited *);
int restore_description(const struct lprs_inherited *, struct ipc_inbox *);
void monitor_link(struct description *);
void monitor_cgroups(void);
size_t monitor_bytes(void);
int install_stream(enum kind kind, int handle, int flags);
int import_stream_at(int index, enum kind, int handle, int flags, int state_fd);
int import_stream(enum kind, int handle, int flags, int state_fd);
void close_stream(int index);
void release_stream(struct description *);
void forget_stream(struct description *);
void stream_changed(struct description *);

int open_pidfd(int target, unsigned flags);
long stream_create(registers *);
long stream_call(struct description *, registers *);
long fifo_path(registers *);
int fifo_events(struct description *, unsigned events);
int to_ns(struct timespec, uint64_t *);

long multiplex(registers *);
int wait_stream(struct description *, int writing);
int io_ready(int fd, int condition);
unsigned stream_conditions(struct description *, unsigned events);
unsigned stream_events(struct description *, unsigned conditions);
int subscription(int notices);
int attach(int set, struct description *, int index, unsigned events, unsigned flags);
int peek_ready(struct description *, int index, unsigned events);
int sample(struct description *, int index, unsigned events);

void update_queue(struct description *queue, struct description *source, int closing);
void epoll_fork(struct description *);
int epoll_readable(struct description *);
int epoll_subscribe(int set, struct description *);
long epoll_call(registers *, uint64_t deadline);

long memfd_new(const char *name, unsigned flags);
long memfd_call(struct description *, registers *);
long memfd_map(struct description *, long, size_t, long, long, long);

struct msghdr;
int network_interface(unsigned, void *);
int tunnel_open(int flags);
long network_open(registers *);
long network_call(struct description *, registers *);
long network_message(struct description *, struct msghdr *, int, int, uint64_t);
long socket_transfer(struct description *, registers *);
long socket_batch(struct description *, registers *);
int network_events(struct description *, unsigned);
int network_resolver(uint8_t dns[4]);
void network_after_fork(void);
int wait_stream_until(struct description *, int, uint64_t);

long unix_message(struct description *, struct msghdr *, int, int, uint64_t);
long unix_create(registers *);
long unix_call(struct description *, registers *);
int unix_events(struct description *, unsigned);
void unix_close(int id);
void unix_after_fork(void);
int unix_chmod(const char *, unsigned);
long unix_path(registers *);
int install_file(int native, int flags);

long monitor_io(struct description *, registers *);
void monitor_close(struct description *);
int monitor_path(int, const char *, char out[4096]);
