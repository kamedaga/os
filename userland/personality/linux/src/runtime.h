#pragma once
#include <pacha/capsule.h>
#include <pachaos/start.h>
#include <errno.h>
#include <stdint.h>
#include <stddef.h>
#include <sys/syscall.h>
#include "../../../lpr_supervisor/include/lpr_supervisor/session.h"

static inline const struct lprs_start *launch_info(void)
{
    return (const void *)LPRS_HEADER;
}

typedef struct pacha_context registers;

long __pachaos_native_syscall(long, long, long, long, long, long, long);
int load_at(registers *, int, const char *, char *const [], char *const [], unsigned, unsigned);
int load_program(registers *, const char *, char *const [], char *const []);
long dispatch(registers *);
_Noreturn void enter_linux(registers);

long linux_xattr(registers *);
long process_call(registers *);
int process_id(void);
void restore_pid(int);
void restore_cwd(const char *);
void restore_signals(const struct lprs_start *);
void save_limits(struct lprs_arguments *);
void restore_limits(const struct lprs_arguments *);
int pack_exec_files(struct lprs_arguments *, size_t);
int accept_capsule_file(const struct lprs_start *);
int restore_exec_files(const struct lprs_arguments *);
int exec_image(const char *, int, unsigned, int, struct lprs_load_result *, const void **);
void exec_unmap(const void *, size_t);
int exec_replace(const char *, char *const [], char *const []);
int resume_exec(registers *);
int job_port(void);
int job_notices(void);
int register_thread(int *port);
void thread_port(int port);
int job_query(int op, int target, int value, struct lprs_response *reply);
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
struct file_table;
struct file_table *files_share(void);
void files_enter(struct file_table *);
void files_leave(struct file_table *);
void files_after_fork(void);
int files_unshare(void);
void credentials_after_fork(void);
long clone_process(registers *, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                   uint64_t, uint64_t, uint64_t);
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
int patch_code(unsigned char *, size_t, int fd, uint64_t offset, struct sites **);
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

struct local_credentials;
struct local_credentials *credentials_share(void);
void credentials_enter(struct local_credentials *);
void credentials_release(struct local_credentials *);
void credentials_select(void);
int credentials_exec(void);
int read_credentials(int pid, int tid, const struct file_credentials **out);
const struct file_credentials *current_credentials(void);
void credentials_init(void);
long credential_call(registers *);
void __pacha_files_select(int port, uint64_t owner, unsigned mask);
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
