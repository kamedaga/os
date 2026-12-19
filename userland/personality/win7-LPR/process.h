#ifndef WIN7_LPR_PROCESS_H
#define WIN7_LPR_PROCESS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "process-image.h"

struct win7_futex_key {
    uint64_t device, object, offset;
};

struct win7_futex_wait {
    HANDLE event;
    uint32_t slot, id;
};

uint64_t win7_process_shared_mapping_id(void);
int win7_process_queue_futex(const struct win7_futex_key *key, const uint32_t *address,
                             uint32_t value, uint32_t mask, struct win7_futex_wait *wait);
int win7_process_finish_futex(const struct win7_futex_wait *wait, int result);
int win7_process_wake_futex(const struct win7_futex_key *key, uint32_t count, uint32_t mask,
                            const struct win7_futex_key *target, uint32_t requeue,
                            const uint32_t *address, uint32_t expected);

struct win7_vfs;
struct win7_process_signals;
struct win7_child;
struct win7_syscall_frame;
struct win7_guest_process {
    uint32_t pid;
    struct win7_vfs *vfs;
    struct win7_process_signals *signals;
    struct win7_child *children, *record;
    uint32_t child_count;
};

struct win7_guest_process *win7_current_process(void);
struct win7_guest_process *win7_initial_process(void);

/* Returns true in the guest worker and consumes the supervisor arguments. */
bool win7_process_bootstrap(int *argc, wchar_t ***argv, uint32_t *exit_code);
uint32_t win7_process_pid(void);
uint32_t win7_process_ppid(void);
int64_t win7_process_get_group(int32_t pid, bool session);
int64_t win7_process_set_group(int32_t pid, int32_t group);
int64_t win7_process_set_session(void);
uint32_t win7_alloc_linux_id(void);
const struct win7_exec_image *win7_process_replacement(void);
int win7_process_import_children(const struct win7_exec_image *image);
int64_t win7_process_exec(const char *path, const char *const *argv, const char *const *envp,
                          bool profile, bool veh_only);
void win7_process_ready(void);
void win7_process_startup_error(int status);
struct win7_fork_tids {
    uint32_t *parent_set, *child_set, *child_clear;
};
int64_t win7_process_fork(struct win7_syscall_frame *frame, const struct win7_fork_tids *tids,
                          bool profile, bool veh_only);
int win7_fork_snapshot(const struct win7_syscall_frame *frame, HANDLE supervisor,
                       struct win7_exec_image *image);
int64_t win7_process_vfork(struct win7_syscall_frame *frame);
int64_t win7_process_wait4(int32_t pid, int *status, uint32_t options, void *rusage,
                          struct win7_syscall_frame *frame);
struct win7_signal_wait;
int win7_process_wait_signal(struct win7_signal_wait *signal);
int win7_process_wait_io(HANDLE ready, DWORD timeout);
void win7_process_collect_signals(void);
void win7_process_collect_remote_signals(void);
int win7_process_send_signal(uint32_t pid, const lpr_linux_siginfo_t *info);
int win7_process_signal_group(int32_t selector, const lpr_linux_siginfo_t *info);
void win7_process_stop(unsigned signal, uint32_t continue_epoch);
bool win7_process_interrupt_pending(const struct win7_guest_process *guest);
bool win7_process_image_retired(void);
void win7_process_checkpoint(void);
uint32_t win7_process_continue_epoch(void);
HANDLE win7_process_console_input(void);
int64_t win7_process_read_console(char *buffer, size_t size, bool nonblock);
int64_t win7_process_terminal_group(int32_t group, bool set);
_Noreturn void win7_process_exit(unsigned status, unsigned signal);
void win7_process_thread_ended(struct win7_guest_process *process);
void win7_process_reparent_children(struct win7_guest_process *process, uint32_t old_tid, uint32_t new_tid);

#endif
