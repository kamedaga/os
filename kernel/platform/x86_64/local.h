#ifndef PACHA_X86_LOCAL_H
#define PACHA_X86_LOCAL_H
#include "hardware.h"
#include "entry_internal.h"
#include "internal.h"
#include "parallel.h"

extern struct sys_runtime *boot_runtime(void);
extern struct factory *boot_factory(void);

/* entry.Sと共有する先頭3語。入口でスタックを借りられるよう、ユーザー実行時も
 * この領域はカーネルの上位写像に置く。個々の待機文脈はThreadに所属する。 */
struct local {
    _Alignas(64) struct local *self;
    uintptr_t user_rsp, stack;
    struct cpu *cpu;
    struct lock_context normal;
    struct address_space *active;
    uint64_t kicks[(MAX_CPUS + 63) / 64];
    uint32_t events;
    uint64_t armed_deadline;
    bool ready, stopped, timer_irq;
    _Alignas(64) bool polling; /* 遠隔CPUの書込みを通常の入口から分離する。 */
};

enum event {
    RAN_USER = 1, PREEMPTED = 2, REMOTE_WAKE = 4, RECEIVED_IPI = 8,
    SHOT_DOWN = 16, MIGRATED = 32, IPC_LOCAL = 64, TLB_INTERRUPT = 128, TIMER_FIRED = 256
};

extern bool pku_enabled;

/* handler が非ゼロの間は PKRU の値によらず native syscall を受け付けない。 */
struct domain {
    uint64_t handler, gs;
    uint32_t pkru, caller_pkru;
};

struct signal_context {
    struct domain interrupted;
    struct pacha_signal_state settings;
    struct signal_queue pending;
    uint64_t generation, frame, defer;
    _Alignas(64) unsigned char saved[832];
};

struct execution {
    struct sys_context call;
    _Alignas(64) unsigned char xstate[832];
    struct alarm alarm;
    struct signal_context signals;
    struct domain domain;
    struct pager_waiter fault;
    uint64_t address;
    unsigned fault_access, fault_code;
    struct execution *watch;
    struct execution **previous;
    bool initialized, yield;
};
_Static_assert(sizeof(struct execution) <= PAGE_SIZE, "Thread execution state exceeds one page");
_Static_assert(offsetof(struct local, user_rsp) == 8 && offsetof(struct local, stack) == 16,
               "Unexpected GS offsets");

static inline struct local *here(void)
{
    struct local *p;
    __asm__ volatile("mov %%gs:0, %0" : "=r"(p));
    return p;
}

static inline void check(int error)
{
    if (error)
        user_stop(error);
}

static inline struct sys_node *node_of(struct thread *th)
{
    return (struct sys_node *)((char *)th - offsetof(struct sys_node, thread));
}

static inline struct sys_node *current(void)
{
    return node_of(here()->cpu->current);
}

extern struct local locals[MAX_CPUS];
struct lock_context *cpu_locks(void);
extern struct publication graph;
extern uint64_t kernel_root;

static inline void enter(void)
{
    parallel_enter(&graph, here()->cpu->id);
}

static inline void leave(void)
{
    parallel_leave(&graph, here()->cpu->id);
}

int64_t replace_image(struct sys_context *);
int64_t signal_call(struct sys_context *);
bool signal_ready(struct sys_node *);
void deliver_signal(void);
void deliver_exception(unsigned vector, uint64_t address, uint64_t code);
int64_t system_call(struct sys_context *);
int64_t log_transfer(struct sys_context *, bool write);
uint64_t console_deadline(void);
void console_service(void);
void install_system(struct fd_table *);
void kick(struct cpu *dest);
void flush_kicks(void);
void notify_thread(struct thread *th);
void observe(struct execution *state);
void check_observers(void);
void expire_deadlines(void);
bool continue_user(struct sys_node *, bool yield);
bool space_available(const struct address_space *);
bool space_admit(struct address_space *space);
void space_depart(struct address_space *space);
void drain_space(struct address_space *space);
int drain_call(struct sys_context *c, const struct pacha_regs *r);
_Noreturn void return_to_user(void);
void resume_call(struct sys_context *c);
void join_processors(uint32_t mask);
_Noreturn void schedule(void);
#endif
