#pragma once
#include "runtime.h"
#include <pacha/channel.h>
#include <poll.h>
#include <pthread.h>
#include <time.h>
#include <stdatomic.h>

enum kind { PIPE_IN, PIPE_OUT, COUNTER, TIMER, SIGNALS, QUEUE, FIFO, MEMFILE, VIRTUAL, LOCAL_SOCKET, PIDFD, NOTIFY };

/* dup は同じ記述を参照する。fork 後も可変なフラグとマスクは共有し、
 * Task 固有のハンドルと参照数は各 Task が別々に管理する。 */
struct shared_state {
    atomic_int flags;
    _Atomic uint64_t mask;
    pthread_mutex_t mutex;
    long length, position;
    unsigned seals, uid, gid;
};

struct description {
    struct description *next;
    enum kind kind;
    unsigned watches;
    unsigned refs;
    int handle, clock, token, writer, state_fd;
    uint64_t origin;
    struct shared_state *state;
    struct virtual_file *file;
    int monitor_fd;
    struct monitor *monitor;
    struct description *next_monitor;
    struct interest *direct, *local;
    int local_first;
};

/* 番号表が記述を所有する。参照先は最後の close まで有効。 */
struct description *description_for(int index);
uint64_t file_identity(int fd);
void inherit_identity(int fd, uint64_t id);
int file_cloexec(int index);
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
size_t monitor_bytes(void);
int install_stream(enum kind kind, int handle, int flags);
int import_stream_at(int index, enum kind, int handle, int flags, int state_fd);
int import_stream(enum kind, int handle, int flags, int state_fd);
void close_stream(int index);
void release_stream(struct description *);
void forget_stream(struct description *);
void stream_changed(struct description *);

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
int subscription(void);
int attach(int set, struct description *, int index, unsigned events, unsigned flags);
int sample(struct description *, int index, unsigned events);

void update_queue(struct description *queue, struct description *source, int closing);
void epoll_fork(struct description *);
long epoll_call(registers *, uint64_t deadline);

long memfd_new(const char *name, unsigned flags);
long memfd_call(struct description *, registers *);
long memfd_map(struct description *, long, size_t, long, long, long);

long unix_create(registers *);
long unix_call(struct description *, registers *);
int unix_events(struct description *, unsigned);
void unix_close(int id);
void unix_after_fork(void);
long unix_path(registers *);
int install_file(int native, int flags);

long monitor_io(struct description *, registers *);
void monitor_close(struct description *);
int monitor_path(int, const char *, char out[4096]);
