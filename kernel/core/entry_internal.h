#ifndef PACHA_ENTRY_INTERNAL_H
#define PACHA_ENTRY_INTERNAL_H
#include "api.h"
#include "device.h"
#include "job.h"

struct sys_subscription {
    struct object object;
    struct charge body;
    struct wait_source source;
    struct wait_queue waiters;
    struct watch *members, *head, *tail;
    struct slab *pool;
    uint32_t handles;
};

/* 本体用のSlabは生成時に予約する。公開後の解放は最後の参照と
 * 各型固有の回収条件の両方がそろうまで遅らせる。 */
struct sys_node {
    struct sys_node *next;
    struct sys_node **previous;
    struct sys_node *candidate;
    uint16_t type;
    bool retired, queued;
    uint64_t id;
    union {
        struct factory factory;
        struct job job;
        struct shared_memory memory;
        struct pager pager;
        struct sys_subscription subscription;
        struct futex futex;
        struct device device;
        struct {
            struct task task;
            struct address_space *storage;
        };
        struct {
            struct thread thread;
            struct sys_context *execution;
            struct pacha_context context;
            uint64_t ceiling[PACHA_BATCH], active[PACHA_BATCH];
            uint32_t max_weight;
        };
        struct endpoint *endpoint;
        struct io_stream *stream;
    };
};
static inline struct fd_table *sys_files(struct sys_context *c) { return &c->thread->task->files; }
static inline struct address_space *sys_space(struct sys_context *c) { return c->thread->task->space; }
static inline struct buddy *sys_ram(struct sys_context *c) { return c->runtime->vm->ram; }

struct sys_node *sys_new(struct sys_runtime *, uint16_t type);
void sys_free(struct sys_runtime *, struct sys_node *);
void sys_defer(struct sys_context *, struct object *);
void sys_drop(struct sys_runtime *, struct capability *);
void sys_put(struct sys_runtime *, struct object *);
int sys_factory(struct sys_context *, const struct pacha_create *, uint16_t type, struct factory **);
int sys_list(struct sys_context *, struct pacha_list, void *, size_t stride);
const struct capability *sys_cap(struct sys_context *, int32_t number);
int sys_storage(struct buddy *, uint32_t, struct frame **);
int sys_grow(struct sys_context *, struct fd_table *, uint32_t);
int64_t sys_machine(struct sys_context *);
int64_t sys_device(struct sys_context *);
int64_t sys_resources(struct sys_context *);
bool valid_context(const struct pacha_context *);
int sys_space_init(struct sys_runtime *, struct sys_node *, struct factory *);
int sys_thread_init(struct sys_runtime *, struct sys_node *, struct task *, struct factory *,
                    uint32_t words, uint64_t entry, uint64_t stack, uint32_t limit);
int64_t sys_execution(struct sys_context *);
int64_t sys_channels(struct sys_context *);
void sys_reap_idle_futexes(struct sys_runtime *);
int sys_page_request(struct sys_context *);
int64_t sys_delay(struct sys_context *, uint64_t deadline);
int64_t sys_vm(struct sys_context *);
int64_t sys_dma_buffer(struct sys_context *);
int64_t sys_pending(struct sys_context *);
int watch_pool_init(struct sys_runtime *);
int watch_validate(uint16_t, uint32_t);
int64_t subscription_call(struct sys_context *);
void subscription_abort(struct sys_context *);
void watch_once_attach(struct sys_context *);
void watch_once_detach(struct sys_context *);
int64_t sys_watch(struct sys_context *);
int64_t sys_recheck(struct sys_context *);
#endif
