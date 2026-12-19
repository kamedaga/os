#ifndef WIN7_LPR_SIGNAL_H
#define WIN7_LPR_SIGNAL_H

#include <stdbool.h>
#include <windows.h>
#include <personality/linux_signal.h>

struct win7_signal_entry;
struct win7_exec_image;
struct win7_process_signals;
struct win7_guest_process;

struct win7_signal_state {
    uint64_t mask;
    lpr_linux_stack_t altstack;
    struct win7_signal_entry *pending;
};

struct win7_signal_wait {
    struct win7_signal_wait *next;
    struct win7_signal_state *thread;
    struct win7_process_signals *process;
    HANDLE event;
};

bool win7_signals_init(void);
void win7_signals_retire_initial(void);
void win7_signal_state_init(struct win7_signal_state *state, const struct win7_signal_state *parent);
void win7_signal_state_destroy(struct win7_signal_state *state);
struct win7_process_signals *win7_signal_process_clone(void);
void win7_signal_process_destroy(struct win7_process_signals *signals);
void win7_signals_export_exec(struct win7_exec_image *image);
int win7_signals_import_exec(const struct win7_exec_image *image);
int win7_signal_enqueue(struct win7_signal_state *state, const lpr_linux_siginfo_t *info);
int win7_signal_process_event(const lpr_linux_siginfo_t *info);
bool win7_signal_wait_begin(struct win7_signal_wait *wait);
bool win7_signal_wait_pending(struct win7_signal_wait *wait);
bool win7_signal_pending(void);
bool win7_thread_has_pending_signal(struct win7_signal_state *thread,
                                    const struct win7_guest_process *guest);
void win7_signal_wait_end(struct win7_signal_wait *wait);
void win7_signal_wake_waiters(void);
bool win7_signal_keeps_children(void);
bool win7_signal_blocked_or_ignored(unsigned signal);
bool win7_signal_is_stop(unsigned signal);
int64_t win7_rt_sigaction(uint64_t sig, const lpr_linux_sigaction_record_t *action,
                          lpr_linux_sigaction_record_t *old, uint64_t sigsetsize);
int64_t win7_rt_sigprocmask(uint64_t how, const uint64_t *set, uint64_t *old, uint64_t sigsetsize);
int64_t win7_rt_sigsuspend(const uint64_t *mask, uint64_t size, uintptr_t frame);
int64_t win7_rt_sigpending(uint64_t *out, uint64_t sigsetsize);
int64_t win7_sigaltstack(const lpr_linux_stack_t *set, lpr_linux_stack_t *old, uintptr_t frame);
int64_t win7_kill(int32_t pid, int32_t tid, uint64_t sig, bool thread_directed);
_Noreturn void win7_rt_sigreturn(uintptr_t frame);
uintptr_t win7_signal_stack(void);
void win7_deliver_signal(uintptr_t frame);
void win7_deliver_wait_signal(uintptr_t frame);
uint64_t win7_replace_signal_mask(uint64_t mask);
void win7_deliver_temporary_mask_signal(uintptr_t frame, const uint64_t *saved_mask);

struct win7_fork_memory;
bool win7_signal_fork_save(struct win7_fork_memory *memory);
bool win7_signal_fork_load(struct win7_fork_memory *memory);

#endif
