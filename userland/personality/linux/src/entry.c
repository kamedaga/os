#define _GNU_SOURCE
#include "runtime.h"
#include "../../../sessiond/include/plan.h"
long capsule_command(void *, size_t);
#include <sys/utsname.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* 例外入口では FS がゲストの TLS を指す。フレーム直後に退避した
 * FS を先に読み、native のスレッドローカル変数を使えるようにする。 */
struct trap_stack {
    unsigned char bytes[128 * 1024];
    _Alignas(16) struct pacha_signal_frame frame;
    uintptr_t native_fs;
};
static _Thread_local struct trap_stack *stack;
static _Thread_local registers initial;
extern void resume_linux(void);
__asm__(".text\nresume_linux: ud2\n");

static _Noreturn void trap(struct pacha_signal_frame *frame)
{
    /* LinuxのFSで入るため、errnoやstdioに触れる前にnative TLSへ戻す。 */
    struct trap_stack *owner = (void *)((char *)frame - offsetof(struct trap_stack, frame));
    pacha_sys_thread_tls((struct pacha_tls){owner->native_fs, 0});
    runtime_lock();
    registers *r = &frame->context;
    if (frame->signal.number) {
        receive_signal(r, frame->signal.number, frame->signal.value);
    } else if (r->rip == (uintptr_t)resume_linux) {
        *r = initial;
    } else if (frame->vector == 6 && syscall_site(r->rip)) {
        r->rip += 2;
        long syscall = r->rax;
        long result = dispatch(r);
        signal_result(syscall, result);
        r->rax = result;
    } else {
        fprintf(stderr, "lpr: exception %lu at %lx address %lx\n", frame->vector, r->rip, frame->address);
        _Exit(128 + (frame->vector == 6 ? 4 : 11));
    }
    runtime_unlock();
    struct pacha_signal_state old;
    int rc = pacha_sys_thread_signal_state((struct pacha_signal_state){.restore = (uintptr_t)frame}, &old);
    fprintf(stderr, "lpr: restore failed (%d)\n", rc);
    _Exit(126);
}

_Noreturn void enter_linux(registers r)
{
    if (!stack) stack = malloc(sizeof *stack);
    if (!stack) _Exit(126);
    stack->native_fs = (uintptr_t)__builtin_thread_pointer();
    initial = r;
    struct pacha_signal_state old, handler = {
        .handler = (uintptr_t)trap, .restore = (uintptr_t)(&stack->frame + 1)
    };
    if (pacha_sys_thread_signal_state(handler, &old)) _Exit(126);
    resume_linux();
    __builtin_unreachable();
}

void release_trap_stack(void) { free(stack); }

long dispatch(registers *r)
{
    long n = r->rax, a = r->rdi, b = r->rsi, c = r->rdx, d = r->r10, e = r->r8, f = r->r9;
    if (n == SYS_prctl && a == CAP_COMMAND) return capsule_command((void *)b, c);
    switch (n) {
    case SYS_arch_prctl:
        if ((a == 0x1001 || a == 0x1002) && (uintptr_t)b >= (1ull << 47)) return -EPERM;
        switch (a) {
        case 0x1001: r->gs = b; return 0;
        case 0x1002: r->fs = b; return 0;
        case 0x1003: *(long *)b = r->fs; return 0;
        case 0x1004: *(long *)b = r->gs; return 0;
        default: return -EINVAL;
        }
    case SYS_setxattr: case SYS_lsetxattr: case SYS_fsetxattr:
    case SYS_getxattr: case SYS_lgetxattr: case SYS_fgetxattr:
    case SYS_listxattr: case SYS_llistxattr: case SYS_flistxattr:
    case SYS_removexattr: case SYS_lremovexattr: case SYS_fremovexattr:
    case SYS_unshare: case SYS_membarrier: case SYS_mount: case SYS_reboot:
    case SYS_settimeofday: case SYS_clock_settime:
    case SYS_time: case SYS_gettimeofday: case SYS_getrlimit: case SYS_setrlimit: case SYS_prlimit64:
    case SYS_getpriority: case SYS_setpriority:
    case SYS_sched_getaffinity: case SYS_sched_getscheduler: case SYS_sched_setscheduler:
    case SYS_sched_getparam: case SYS_sched_setparam:
    case SYS_sched_get_priority_min: case SYS_sched_get_priority_max: return resource_call(r);
    case SYS_uname: {
        struct utsname *u = (void *)a;
        *u = (struct utsname){.sysname = "Linux", .nodename = "pachaos", .machine = "x86_64"};
        return 0;
    }
    case SYS_capget: case SYS_capset:
    case SYS_getuid: case SYS_geteuid: case SYS_getgid: case SYS_getegid:
    case SYS_getresuid: case SYS_getresgid: case SYS_getgroups: case SYS_setgroups:
    case SYS_setuid: case SYS_setgid: case SYS_setreuid: case SYS_setregid:
    case SYS_setresuid: case SYS_setresgid: case SYS_setfsuid: case SYS_setfsgid:
    case SYS_umask: return credential_call(r);
    case SYS_rename: case SYS_renameat: case SYS_renameat2: case SYS_link: case SYS_linkat:
    case SYS_symlink: case SYS_symlinkat: case SYS_chmod: case SYS_fchmodat: case SYS_chown:
    case SYS_lchown: case SYS_fchownat: case SYS_utimensat: case SYS_statx: case SYS_sync:
        return monitored_call(r, metadata_call);
    case SYS_inotify_init: case SYS_inotify_init1: case SYS_inotify_add_watch: case SYS_inotify_rm_watch:
        return inotify_call(r);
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
    case SYS_mknod: case SYS_mknodat: case SYS_stat: case SYS_lstat: case SYS_unlink:
    case SYS_open: case SYS_openat: case SYS_newfstatat: case SYS_mkdirat: case SYS_unlinkat:
    case SYS_pread64: case SYS_pwrite64: case SYS_getdents64: case SYS_fsync: case SYS_ftruncate:
    case SYS_pipe: case SYS_pipe2: case SYS_eventfd: case SYS_eventfd2:
    case SYS_signalfd: case SYS_signalfd4: case SYS_timerfd_create:
    case SYS_timerfd_settime: case SYS_timerfd_gettime:
    case SYS_epoll_create: case SYS_epoll_create1: case SYS_epoll_ctl:
    case SYS_epoll_wait: case SYS_epoll_pwait: case SYS_ppoll: case SYS_select: case SYS_pselect6:
    case SYS_poll: case SYS_ioctl: case SYS_lseek: case SYS_fstat: case SYS_fcntl: case SYS_close:
    case SYS_dup: case SYS_dup2: case SYS_dup3: case SYS_mmap:
        return monitored_call(r, file_call_linux);
    case SYS_futex: return linux_futex(r);
    case SYS_shmget: case SYS_shmat: case SYS_shmdt: case SYS_shmctl: return shm_call(r);
    case SYS_mlock: case SYS_munlock: case SYS_mlockall: case SYS_munlockall: return guest_lock(r);
    case SYS_mremap: return guest_remap(r);
    case SYS_mincore: case SYS_madvise: return guest_advice(r);
    case SYS_munmap: return guest_unmap(a, b);
    case SYS_sendfile: return -ENOSYS; /* 呼出側のread/write経路を選ばせる。 */
    case SYS_mprotect: case SYS_msync:
    case SYS_clock_gettime: case SYS_clock_getres: case SYS_getrandom:
    case SYS_sched_yield: case SYS_brk:
        break;
    default: return process_call(r);
    }
    return __pachaos_native_syscall(n, a, b, c, d, e, f);
}

int main(int argc, char **argv)
{
    if (argc != 1) return 126;
    if (launch_info()->exec_pid) {
        restore_pid(launch_info()->exec_pid);
        credentials_init();

        registers context;
        if (resume_exec(&context)) {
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
