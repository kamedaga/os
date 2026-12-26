#define _GNU_SOURCE
#include "seccomp.h"
#include "../runtime/guest_pointers.h"
#include <sys/uio.h>
#include <fcntl.h>
#include <sys/prctl.h>
#include <sched.h>
#include "../../../sessiond/include/plan.h"
long capsule_command(void *, size_t);
#include <sys/utsname.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

/* フィルター判定後、引数を native 側で参照する前に鍵を確認する。
 * 先頭の検査だけで長さや間接参照は保証できない。可変長 I/O は範囲も確認する。 */
static bool guest_arguments(const registers *r)
{
    const uintptr_t args[] = {r->rdi, r->rsi, r->rdx, r->r10, r->r8, r->r9};
    unsigned mask = r->rax < sizeof pointer_args ? pointer_args[r->rax] : 0;
    switch (r->rax) {
    case SYS_read: case SYS_pread64: case SYS_getdents64:
        return guest_accessible((void *)r->rsi, r->rdx, PACHA_VM_WRITE);
    case SYS_write: case SYS_pwrite64:
        return guest_accessible((void *)r->rsi, r->rdx, PACHA_VM_READ);
    case SYS_getrandom: case SYS_getcwd:
        return guest_accessible((void *)r->rdi, r->rsi, PACHA_VM_WRITE);
    case SYS_clone:
        if ((r->rdi & CLONE_PARENT_SETTID) &&
            !guest_accessible((void *)r->rdx, sizeof(int), PACHA_VM_WRITE)) return false;
        if ((r->rdi & (CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID)) &&
            !guest_accessible((void *)r->r10, sizeof(int), PACHA_VM_WRITE)) return false;
        break;
    case SYS_uname:
        return guest_accessible((void *)r->rdi, sizeof(struct utsname), PACHA_VM_WRITE);
    case SYS_arch_prctl:
        if (r->rdi == 0x1003 || r->rdi == 0x1004)
            return guest_accessible((void *)r->rsi, sizeof(long), PACHA_VM_WRITE);
        break;
    case SYS_prctl:
        if (r->rdi == CAP_COMMAND || r->rdi == PR_SET_NAME ||
            r->rdi == PR_GET_NAME || r->rdi == PR_GET_CHILD_SUBREAPER ||
            r->rdi == PR_GET_PDEATHSIG)
            mask = 1 << 1;
        break;
    case SYS_fchmodat2: mask = 1 << 1; break;
    case SYS_clone3: mask = 1; break;
    case SYS_execveat: mask = (1 << 1) | (1 << 2) | (1 << 3); break;
    }
    for (unsigned i = 0; mask; ++i, mask >>= 1)
        if ((mask & 1) && args[i] && !guest_accessible((void *)args[i], 1, 0))
            return false;
    return true;
}

/* 検査後に別スレッドが iov_base を置き換えても、実際の I/O は
 * 検査したコピーだけを参照する。元のゲストレジスタは信号用に残す。 */
static long vector_call(registers *r)
{
    if (r->rdx > 1024) return -EINVAL;
    size_t size = r->rdx * sizeof(struct iovec);
    if (!guest_accessible((void *)r->rsi, size, PACHA_VM_READ)) return -EFAULT;
    struct iovec *iov = malloc(size);
    if (!iov && size) return -ENOMEM;
    if (size) memcpy(iov, (void *)r->rsi, size);
    unsigned access = r->rax == SYS_readv ? PACHA_VM_WRITE : PACHA_VM_READ;
    for (size_t i = 0; i < r->rdx; ++i) {
        if (!guest_accessible(iov[i].iov_base, iov[i].iov_len, access)) {
            free(iov);
            return -EFAULT;
        }
    }
    registers call = *r;
    call.rsi = (uintptr_t)iov;
    long result = monitored_call(&call, file_call_linux);
    free(iov);
    return result;
}

long dispatch(registers *r)
{
    long n = r->rax, a = r->rdi, b = r->rsi, c = r->rdx, d = r->r10, e = r->r8, f = r->r9;
    if (linux_pku) {
        if (n == SYS_readv || n == SYS_writev) return vector_call(r);
        if (!guest_arguments(r)) return -EFAULT;
    }
    if (n == SYS_prctl && a == CAP_COMMAND) {
        /* 旧 PACHA_PR_EXEC_LPR と番号が同じ。旧形式の argv を
         * Capsule のバッファ長として扱わない。 */
        if (d || e) return seccomp_mode() ? -EPERM : -EINVAL;
        return capsule_command((void *)b, c);
    }
    switch (n) {
    case SYS_arch_prctl:
        if ((a == 0x1001 || a == 0x1002) && (uintptr_t)b >= (1ull << 47)) return -EPERM;
        switch (a) {
        case 0x1001: return b ? -EOPNOTSUPP : 0; /* GS はスレッド別の入口に使用 */
        case 0x1002: r->fs = b; return 0;
        case 0x1003: *(long *)b = r->fs; return 0;
        case 0x1004: *(long *)b = r->gs; return 0;
        default: return -EINVAL;
        }
    case SYS_setxattr: case SYS_lsetxattr: case SYS_fsetxattr:
    case SYS_getxattr: case SYS_lgetxattr: case SYS_fgetxattr:
    case SYS_listxattr: case SYS_llistxattr: case SYS_flistxattr:
    case SYS_removexattr: case SYS_lremovexattr: case SYS_fremovexattr:
    case SYS_unshare: case SYS_membarrier: case SYS_fsopen: case SYS_mount: case SYS_reboot:
    case SYS_settimeofday: case SYS_clock_settime:
    case SYS_sysinfo:
    case SYS_time: case SYS_gettimeofday: case SYS_getrlimit: case SYS_setrlimit: case SYS_prlimit64:
    case SYS_getpriority: case SYS_setpriority:
    case SYS_sched_getaffinity: case SYS_sched_getscheduler: case SYS_sched_setscheduler:
    case SYS_sched_getparam: case SYS_sched_setparam:
    case SYS_sched_get_priority_min: case SYS_sched_get_priority_max: return resource_call(r);
    case SYS_personality:
        /* x86_64 の PER_LINUX のみ。照会と同一設定以外は拒否する。 */
        return (unsigned)a == UINT32_MAX || !(unsigned)a ? 0 : -EINVAL;
    case SYS_sethostname: return set_session_hostname((const char *)a, b);
    case SYS_uname: {
        struct utsname *u = (void *)a;
        *u = (struct utsname){.sysname = "Linux", .machine = "x86_64"};
        session_hostname(u->nodename);
        return 0;
    }
    case SYS_capget: case SYS_capset:
    case SYS_getuid: case SYS_geteuid: case SYS_getgid: case SYS_getegid:
    case SYS_getresuid: case SYS_getresgid: case SYS_getgroups: case SYS_setgroups:
    case SYS_setuid: case SYS_setgid: case SYS_setreuid: case SYS_setregid:
    case SYS_setresuid: case SYS_setresgid: case SYS_setfsuid: case SYS_setfsgid:
    case SYS_umask: return credential_call(r);
    case SYS_rename: case SYS_renameat: case SYS_renameat2: case SYS_link: case SYS_linkat:
    case SYS_symlink: case SYS_symlinkat: case SYS_chmod: case SYS_fchmodat: case SYS_fchmodat2: case SYS_chown:
    case SYS_lchown: case SYS_fchownat: case SYS_utimensat: case SYS_sync:
        return monitored_call(r, metadata_call);
    case SYS_statx: case SYS_stat: case SYS_lstat: case SYS_fstat: case SYS_newfstatat:
        return guest_stat(r);
    case SYS_inotify_init: case SYS_inotify_init1: case SYS_inotify_add_watch: case SYS_inotify_rm_watch:
        return inotify_call(r);
    case SYS_creat: {
        registers request = *r;
        request.rax = SYS_open;
        request.rsi = O_WRONLY | O_CREAT | O_TRUNC;
        request.rdx = b;
        return monitored_call(&request, file_call_linux);
    }
    case SYS_fadvise64: case SYS_fchmod: case SYS_fchown: case SYS_fallocate: case SYS_flock: case SYS_syncfs: case SYS_fdatasync:
    case SYS_getcwd: case SYS_chdir: case SYS_fchdir: case SYS_statfs: case SYS_fstatfs:
    case SYS_socket: case SYS_socketpair: case SYS_connect: case SYS_bind: case SYS_listen:
    case SYS_accept: case SYS_accept4: case SYS_getsockname: case SYS_getpeername:
    case SYS_sendmmsg: case SYS_recvmmsg:
    case SYS_sendto: case SYS_recvfrom: case SYS_sendmsg: case SYS_recvmsg:
    case SYS_setsockopt: case SYS_getsockopt: case SYS_shutdown:
    case SYS_mkdir: case SYS_rmdir: case SYS_readlink: case SYS_readlinkat:
    case SYS_access: case SYS_faccessat: case SYS_faccessat2:
    case SYS_read: case SYS_readv: case SYS_write: case SYS_writev:
    case SYS_kcmp: case SYS_close_range: case SYS_memfd_create:
    case SYS_mknod: case SYS_mknodat: case SYS_unlink:
    case SYS_open: case SYS_openat: case SYS_mkdirat: case SYS_unlinkat:
    case SYS_pread64: case SYS_pwrite64: case SYS_getdents64: case SYS_fsync: case SYS_ftruncate:
    case SYS_pipe: case SYS_pipe2: case SYS_eventfd: case SYS_eventfd2:
    case SYS_signalfd: case SYS_signalfd4: case SYS_timerfd_create:
    case SYS_timerfd_settime: case SYS_timerfd_gettime:
    case SYS_epoll_create: case SYS_epoll_create1: case SYS_epoll_ctl:
    case SYS_epoll_wait: case SYS_epoll_pwait: case SYS_epoll_pwait2: case SYS_ppoll: case SYS_select: case SYS_pselect6:
    case SYS_poll: case SYS_ioctl: case SYS_lseek: case SYS_fcntl: case SYS_close:
    case SYS_dup: case SYS_dup2: case SYS_dup3: case SYS_mmap:
        return monitored_call(r, file_call_linux);
    case SYS_futex: return linux_futex(r);
    case SYS_shmget: case SYS_shmat: case SYS_shmdt: case SYS_shmctl: return shm_call(r);
    case SYS_mlock: case SYS_munlock: case SYS_mlockall: case SYS_munlockall: return guest_lock(r);
    case SYS_mremap: return guest_remap(r);
    case SYS_mincore: case SYS_madvise: return guest_advice(r);
    case SYS_munmap: return guest_unmap(a, b);
    case SYS_sendfile: return -ENOSYS; /* 呼出側のread/write経路を選ばせる。 */
    case SYS_mprotect: return guest_protect(a, b, c);
    case SYS_clock_gettime: case SYS_clock_getres:
        /* 現在の PachaOS はサスペンドせず、起動からの時刻は単調時計と一致する。 */
        /* PachaOS の単調時計には NTP の周波数補正も入らない。 */
        if ((int)a == CLOCK_BOOTTIME || (int)a == CLOCK_MONOTONIC_COARSE ||
            (int)a == CLOCK_MONOTONIC_RAW) a = CLOCK_MONOTONIC;
        if ((int)a == CLOCK_REALTIME_COARSE) a = CLOCK_REALTIME;
        break;
    case SYS_msync: case SYS_getrandom:
    case SYS_sched_yield: case SYS_brk:
        break;
    default: return process_call(r);
    }
    return __pachaos_native_syscall(n, a, b, c, d, e, f);
}

static const struct lprs_names *shared_names;

void names_init(void)
{
    struct pacha_mapping map = {
        .source = LPRS_NAMES,
        .address = 0x50fff000,
        .bytes = 4096,
        .protection = PACHA_VM_READ,
        .ceiling = PACHA_VM_READ,
        .placement = PACHA_HINT,
    };
    struct pacha_value addr;
    if (!pacha_sys_memory_map(PACHA_LIBC_SELF, (struct pacha_list){(uintptr_t)&map, 1},
                              &addr, 1)) {
        shared_names = (const struct lprs_names *)addr.value;
        pacha_sys_fd_close(LPRS_NAMES);
    }
}

uint64_t mount_generation(void)
{
    return shared_names ? __atomic_load_n(&shared_names->mount_generation, __ATOMIC_ACQUIRE) : 0;
}

uint64_t cgroup_generation(void)
{
    if (!shared_names) return UINT64_MAX;
    return __atomic_load_n(&shared_names->cgroup_generation, __ATOMIC_ACQUIRE);
}

const char *session_boot_id(void)
{
    return shared_names && shared_names->boot_id[0] ? shared_names->boot_id : NULL;
}

uint32_t session_hostname(char *name)
{
    if (!shared_names) {
        if (name) strcpy(name, "pachaos");
        return 0;
    }
    for (;;) {
        uint32_t seq = __atomic_load_n(&shared_names->hostname_seq, __ATOMIC_ACQUIRE);
        if (seq & 1) continue;
        if (!name) return seq;
        memcpy(name, shared_names->hostname, sizeof shared_names->hostname);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (seq == __atomic_load_n(&shared_names->hostname_seq, __ATOMIC_RELAXED)) return seq;
    }
}

bool lpr_named_active(void)
{
    if (!shared_names) return true;
    return __atomic_load_n(&shared_names->named_active, __ATOMIC_ACQUIRE) != 0;
}

bool lpr_possible_length(unsigned bytes)
{
    return lprs_possible_length(shared_names, bytes);
}

bool lpr_possible_path(const void *path, unsigned len)
{
    return lprs_possible_path(shared_names, path, len);
}

bool lpr_interrupts_clear(void)
{
    return shared_names &&
           __atomic_load_n(&shared_names->interrupt_state, __ATOMIC_ACQUIRE) == 1;
}

int main(int argc, char **argv)
{
    if (argc != 1 || install_zpoline()) return 126;
    names_init();
    if (launch_info()->exec_pid) {
        restore_pid(launch_info()->exec_pid);
        credentials_init();

        registers context;
        int error = resume_exec(&context);
        if (error) {
            fprintf(stderr, "lpr: resume exec failed (%d)\n", error);
            return 126;
        }

        enter_linux(context);
    }

    credentials_init();

    char *env[] = {"PATH=/bin:/usr/bin", "HOME=/", "TERM=dumb", NULL};
    registers r;
    const struct lprs_start *start = launch_info();
    char *args[sizeof start->arguments / 2 + 2] = {argv[0]};
    unsigned count = 1;
    for (const char *p = start->arguments; *p; p += strlen(p) + 1)
        args[count++] = (char *)p;
    int rc = load_program(&r, argv[0], args, env);
    if (rc) {
        fprintf(stderr, "lpr: load %s failed (%d)\n", argv[0], rc);
        return 126;
    }
    if (start->guest_fd) {
        int error = accept_capsule_file(start);
        if (error) {
            fprintf(stderr, "lpr: file delegation failed (%d)\n", error);
            return 126;
        }
    }
    if (capsule_ready()) return 126;
    enter_linux(r);
}
