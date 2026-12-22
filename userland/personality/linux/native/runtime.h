#pragma once
#include <pacha/capsule.h>
#include <pachaos/start.h>
#include <errno.h>
#include <stdint.h>
#include <sys/syscall.h>
#include "../../../lpr_supervisor/include/lpr_supervisor/session.h"

static inline const struct lprs_start *launch_info(void)
{
    return (const void *)LPRS_HEADER;
}

typedef struct pacha_context registers;

long __pachaos_native_syscall(long, long, long, long, long, long, long);
int load_program(registers *, const char *, char *const [], char *const []);
long dispatch(registers *);
_Noreturn void enter_linux(registers);

long process_call(registers *);
int process_id(void);
int job_port(void);
int job_call(int op, int target, int value);
int job_wait(uint64_t notices, uint64_t deadline);
void job_clear(void);
int job_interrupted(void);
uint64_t monotonic_ns(void);

long signal_call(registers *);
void signal_exec(void);
void signal_result(long number, long result);
void receive_signal(registers *, unsigned sig, int sender);
int consume_signal(uint64_t mask, int *sender);
int signal_swap(uint64_t next, uint64_t *old);

void __pacha_files_disconnect(void);
void __pacha_files_detach(int);
void files_exec(void);
void files_split(int child);
int files_prepare(void);
int terminal_events(void);
long terminal_call(registers *);
unsigned nofile_limit(void);
long resource_call(registers *);
long metadata_call(registers *);
long file_call_linux(registers *);

struct description;
long guest_mmap(long, long, long, long, long, long, struct description *);
long guest_unmap(uintptr_t, size_t);
void memory_exec(void);

struct sites;
int patch_code(unsigned char *, size_t, struct sites **);
void install_sites(struct sites *, uintptr_t);
void discard_sites(uintptr_t, uintptr_t);
int syscall_site(uintptr_t);

void runtime_lock(void);
void runtime_unlock(void);
void release_trap_stack(void);
int thread_id(void);
int single_thread(void);
void thread_after_fork(void);
void thread_exec(void);
uint64_t signal_mask(void);
long thread_call(registers *);
long linux_futex(registers *);

extern struct file_credentials identity;
void credentials_init(void);
long credential_call(registers *);
void __pacha_files_rebind(int port, unsigned mask);
void publish_program(const char *path, char *const argv[]);

long shm_call(registers *);
long shm_map(int id, int fd, uintptr_t addr, size_t bytes, unsigned flags);
long shm_detach(uintptr_t base);
void shm_release(int id);
long guest_remap(registers *);
long guest_advice(registers *);

long inotify_call(registers *);
long monitored_call(registers *, long (*call)(registers *));

uint64_t memlock_limit(void);
long guest_lock(registers *);
long lock_pages(uintptr_t, uintptr_t);
int locked_overlap(uintptr_t, uintptr_t);
void unlock_pages(uintptr_t, uintptr_t);
void unlock_all(void);
