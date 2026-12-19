#ifndef WIN7_LPR_THREAD_H
#define WIN7_LPR_THREAD_H

#include <stdbool.h>
#include <stdint.h>
#include <personality/linux_signal.h>
#include <windows.h>

struct win7_guest_process;
struct win7_guest_process *win7_thread_process(void);
struct win7_syscall_frame;
int win7_thread_start_vfork(struct win7_guest_process *process,
                            const struct win7_syscall_frame *frame, HANDLE *native);
struct win7_fork_memory;
bool win7_thread_fork_save(struct win7_fork_memory *memory);
bool win7_thread_fork_load(struct win7_fork_memory *memory);
bool win7_threads_init(bool allow_fast_fs);
bool win7_start_signal_dispatch(void);
uint32_t win7_guest_tid(void);
struct win7_signal_state *win7_current_signals(void);
int win7_thread_signal(int32_t tid, const lpr_linux_siginfo_t *info);
uintptr_t win7_native_stack(void);
void win7_set_native_stack(uintptr_t stack);
int64_t win7_getaffinity(int32_t tid, uint64_t size, uint64_t *mask);
uint32_t win7_fast_fs_offset(void);
uintptr_t win7_get_fs(void);
int win7_set_fs(uintptr_t base);
int win7_thread_prctl(uint64_t option, char *name);
int64_t win7_clone(uint64_t flags, uintptr_t stack, uint32_t *parent_tid,
                   uint32_t *child_tid, uintptr_t fs, uintptr_t r9, uintptr_t resume_ip);
void win7_set_clear_tid(uint32_t *address);
bool win7_defer_stack_unmap(uintptr_t address, uint64_t length, uintptr_t active_stack);
_Noreturn void win7_exit_current(unsigned status);
int64_t win7_restart_syscall(void);
void win7_save_poll_restart(void *fds, uint32_t count, uint64_t deadline);
void win7_cancel_restart(void);
int64_t win7_futex(uint32_t *address, uint64_t operation, uint32_t value,
                   uintptr_t argument, uint32_t *target, uint32_t bitset);
void win7_release_guest_stack(uintptr_t address, uint64_t length);

#endif
