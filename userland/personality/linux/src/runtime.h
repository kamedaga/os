#pragma once
#include <pacha/capsule.h>
#include <pachaos/start.h>
#include <errno.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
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
extern bool linux_pku;
bool safe_code(uintptr_t, size_t);
long map_code(int, uintptr_t, size_t, int);
long guest_protect(uintptr_t, size_t, int);
void guest_pages(uintptr_t, size_t);
bool guest_accessible(const void *, size_t, unsigned);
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
int exec_image(const char *, int, unsigned, int, struct lprs_load_result *, const void **, int *, int *, int *, int *);
void exec_unmap(const void *, size_t);
int exec_replace(const char *, char *const [], char *const []);
int resume_exec(registers *);
int job_port(void);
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
void __pacha_files_before_clone(void);
void __pacha_files_after_clone(void);
int __pacha_files_child(void);
void __pacha_files_detach(int);
void files_exec(void);
void files_split(int child);
struct file_table;
struct file_table *files_share(void);
void files_enter(struct file_table *);
void files_leave(struct file_table *);
void files_after_fork(void);
int files_unshare(void);
bool requests_namespace(uint64_t flags);
void credentials_after_fork(void);
long clone_process(registers *, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                   uint64_t, uint64_t, uint64_t);
int files_prepare(int port);
uint64_t credentials_owner(void);
uint64_t credentials_child_owner(void);
void credentials_fork_port(int port);
unsigned nofile_limit(void);
long resource_call(registers *);
long metadata_call(registers *);
long guest_stat(registers *);
long file_call_linux(registers *);

struct description;
long guest_mmap(long, long, long, long, long, long, struct description *);
long guest_unmap(uintptr_t, size_t);
void memory_exec(void);

int install_zpoline(void);

void runtime_lock(void);
void runtime_unlock(void);
long interruptible_futex_wait(struct pacha_futex_wait);
void disable_linux_signals(void);
void release_linux_stacks(void);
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
int read_credentials(int pid, int tid, const struct file_credentials **out, struct lprs_identity *info);
int current_user_maps(void);
static inline unsigned mapped_id(int maps, unsigned kind, unsigned id)
{
    if (!(maps & USER_MAP_PRIVATE)) return id;
    return (maps & kind) && !id ? 0 : 65534;
}
const struct file_credentials *current_credentials(void);
void credentials_init(void);
long credential_call(registers *);
int __pacha_files_prepare_change(void);
void __pacha_files_select(int port, uint64_t owner, unsigned mask);
void publish_program(const char *path, char *const argv[]);
int thread_name(char *name, bool set);

long shm_call(registers *);
long shm_map(int id, int fd, uintptr_t addr, size_t bytes, unsigned flags);
long shm_detach(uintptr_t base);
void shm_release(int id);
long guest_remap(registers *);
long guest_advice(registers *);

long inotify_call(registers *);
long monitored_call(registers *, long (*call)(registers *));
void names_init(void);
bool lpr_named_active(void);
bool lpr_possible_length(unsigned bytes);
bool lpr_possible_path(const void *path, unsigned len);
bool lpr_interrupts_clear(void);
uint64_t cgroup_generation(void);
const char *session_boot_id(void);
uint64_t mount_generation(void);
uint32_t session_hostname(char *name);
int set_session_hostname(const char *, size_t);

uint64_t memlock_limit(void);
long guest_lock(registers *);
long lock_pages(uintptr_t, uintptr_t);
int locked_overlap(uintptr_t, uintptr_t);
void unlock_pages(uintptr_t, uintptr_t);
void unlock_all(void);
