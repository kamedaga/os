#pragma once
#include "runtime.h"

struct seccomp_state;
struct seccomp_state *seccomp_clone(int tid);
void seccomp_enter_thread(struct seccomp_state *);
void seccomp_drop(struct seccomp_state *);
void seccomp_after_fork(void);
bool seccomp_status(int tid, unsigned *mode, unsigned *count);
int seccomp_pack(struct lprs_arguments *, size_t *used);
int seccomp_restore(const char *, size_t);
long seccomp_call(unsigned op, unsigned flags, const void *arg);
unsigned seccomp_mode(void);
long seccomp_prctl(unsigned mode, const void *arg);
long seccomp_filter(registers *);
void seccomp_trap(registers *, unsigned data);
_Noreturn void seccomp_kill_thread(int sig);

/* ゲスト FS のまま通る ID 取得経路では TLS を参照できない。
 * 最初の登録以降は runtime_lock 内でスレッドごとの状態を調べる。 */
extern bool seccomp_active;
static inline bool seccomp_enabled(void)
{
    return __atomic_load_n(&seccomp_active, __ATOMIC_ACQUIRE);
}
