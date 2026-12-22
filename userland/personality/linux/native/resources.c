#define _GNU_SOURCE
#include "descriptors.h"
#include "../runtime/lpr_process/capability.h"
#include <sched.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/time.h>

/* fork は表を複製し、exec は維持する。NOFILE は Linux 番号だけに適用し、
 * Supervisor や FileD と通信するための native FD には適用しない。 */
static struct rlimit limits[RLIM_NLIMITS];
static int initialized;

static void init_limits(void)
{
    if (initialized) return;
    for (size_t i = 0; i < RLIM_NLIMITS; ++i)
        limits[i] = (struct rlimit){RLIM_INFINITY, RLIM_INFINITY};
    limits[RLIMIT_NOFILE] = (struct rlimit){1u << 20, 1u << 20};
    limits[RLIMIT_STACK].rlim_cur = 1024 * 1024;
    limits[RLIMIT_MEMLOCK].rlim_cur = 65536;
    limits[RLIMIT_MSGQUEUE].rlim_cur = 819200;
    limits[RLIMIT_RTPRIO] = limits[RLIMIT_NICE] = (struct rlimit){0, 0};
    initialized = 1;
}

uint64_t memlock_limit(void)
{
    init_limits();
    return limits[RLIMIT_MEMLOCK].rlim_cur;
}

unsigned nofile_limit(void)
{
    init_limits();
    return limits[RLIMIT_NOFILE].rlim_cur;
}

static int limit(int pid, unsigned resource, const struct rlimit *next, struct rlimit *out)
{
    if (pid && pid != process_id()) return -ESRCH;
    if (resource >= RLIM_NLIMITS) return -EINVAL;
    init_limits();
    struct rlimit previous = limits[resource];
    if (next) {
        struct rlimit value = *next;
        if (value.rlim_cur > value.rlim_max) return -EINVAL;
        if (value.rlim_max > previous.rlim_max) return -EPERM;
        limits[resource] = value;
    }
    if (out) *out = previous;
    return 0;
}

static int self(int id)
{
    return !id || id == process_id() || id == thread_id();
}

/* PachaOS の権限 FD を Linux の capability ビットとして公開しない。 */
static int capabilities(lpr_linux_capability_header_t *head, lpr_linux_capability_data_t *data, int set)
{
    if (!head || (set && !data)) return -EFAULT;
    unsigned words;
    switch (head->version) {
    case LPR_LINUX_CAPABILITY_VERSION_1: words = 1; break;
    case LPR_LINUX_CAPABILITY_VERSION_2: case LPR_LINUX_CAPABILITY_VERSION_3: words = 2; break;
    default: head->version = LPR_LINUX_CAPABILITY_VERSION_3; return -EINVAL;
    }
    if (!self(head->pid)) return set ? -EPERM : -ESRCH;
    if (!data) return 0;
    for (unsigned i = 0; i < words; ++i) {
        if (!set) data[i] = (lpr_linux_capability_data_t){0};
        else if (data[i].effective || data[i].permitted || data[i].inheritable) return -EPERM;
    }
    return 0;
}

static long scheduling(registers *r)
{
    int n = r->rax, id = r->rdi;
    if (n == SYS_sched_get_priority_min || n == SYS_sched_get_priority_max) {
        if (id == SCHED_RR || id == SCHED_FIFO) return n == SYS_sched_get_priority_min ? 1 : 99;
        return id == SCHED_OTHER || id == SCHED_IDLE || id == SCHED_BATCH ? 0 : -EINVAL;
    }
    if (id < 0) return -EINVAL;
    if (!self(id)) return -ESRCH;
    if (n == SYS_sched_getscheduler) return SCHED_OTHER;
    if (n == SYS_sched_getaffinity) {
        struct pacha_system_info info;
        if (pacha_sys_system_info(&info)) return -EIO;
        size_t bytes = (info.cpus + 63) / 64 * 8;
        if (r->rsi < bytes || r->rsi % 8) return -EINVAL;
        unsigned char *mask = (void *)r->rdx;
        if (!mask) return -EFAULT;
        memset(mask, 0, bytes);
        for (unsigned i = 0; i < info.cpus; ++i) mask[i / 8] |= 1u << (i % 8);
        return bytes;
    }
    int *priority = (void *)(n == SYS_sched_setscheduler ? r->rdx : r->rsi);
    if (!priority) return -EFAULT;
    if (n == SYS_sched_getparam) { *priority = 0; return 0; }
    if (n == SYS_sched_setscheduler && r->rsi != SCHED_OTHER) return -EPERM;
    return *priority ? -EINVAL : 0;
}

static int unshare_state(unsigned long flags)
{
    unsigned namespaces = CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWUSER |
                          CLONE_NEWPID | CLONE_NEWNET | CLONE_NEWCGROUP;
    if (flags & namespaces) return -EPERM;
    if (flags & ~(unsigned long)(CLONE_FS | CLONE_FILES | CLONE_SYSVSEM)) return -EINVAL;
    /* 単独の Thread は既に独立した FD 表と作業ディレクトリを持つ。 */
    return !flags || single_thread() ? 0 : -EOPNOTSUPP;
}

static int xattr(registers *r)
{
    switch (r->rax) {
    case SYS_listxattr: case SYS_llistxattr: case SYS_flistxattr: break;
    default: if (!r->rsi) return -EFAULT;
    }
    switch (r->rax) {
    case SYS_flistxattr: case SYS_fsetxattr: case SYS_fgetxattr: case SYS_fremovexattr:
        if (r->rdi > INT32_MAX || !file_identity(r->rdi)) return -EBADF;
        break;
    default: if (!r->rdi) return -EFAULT;
    }
    return -EOPNOTSUPP;
}

long resource_call(registers *r)
{
    long a = r->rdi, b = r->rsi;
    switch (r->rax) {
    case SYS_setxattr: case SYS_lsetxattr: case SYS_fsetxattr:
    case SYS_getxattr: case SYS_lgetxattr: case SYS_fgetxattr:
    case SYS_listxattr: case SYS_llistxattr: case SYS_flistxattr:
    case SYS_removexattr: case SYS_lremovexattr: case SYS_fremovexattr: return xattr(r);
    case SYS_unshare: return unshare_state(a);
    case SYS_membarrier:
        /* QUERY に対して、全 CPU で保証できる命令だけを広告する。 */
        return !a && !b ? 0 : -EINVAL;
    case SYS_reboot: case SYS_mount: return -EPERM;
    case SYS_clock_settime:
        if (a != CLOCK_REALTIME) return -EINVAL;
        return b ? -EPERM : -EFAULT;
    case SYS_settimeofday:
        if (b) return -EINVAL;
        return a ? -EPERM : 0;
    case SYS_getrlimit: return b ? limit(0, a, NULL, (void *)b) : -EFAULT;
    case SYS_setrlimit: return b ? limit(0, a, (void *)b, NULL) : -EFAULT;
    case SYS_prlimit64: return limit(a, b, (void *)r->rdx, (void *)r->r10);
    case SYS_capget: case SYS_capset: return capabilities((void *)a, (void *)b, r->rax == SYS_capset);
    case SYS_getpriority: case SYS_setpriority:
        if (a != PRIO_PROCESS) return a > PRIO_USER ? -EINVAL : -ENOSYS;
        if (!self(b)) return -ESRCH;
        if (r->rax == SYS_getpriority) return 20;
        return r->rdx ? -EPERM : 0;
    case SYS_time: case SYS_gettimeofday: {
        struct pacha_time now;
        if (pacha_sys_time_read((struct pacha_value){PACHA_REALTIME}, &now)) return -EIO;
        long sec = now.ns / 1000000000;
        if (r->rax == SYS_time) {
            if (a) *(time_t *)a = sec;
            return sec;
        }
        if (a) *(struct timeval *)a = (struct timeval){sec, now.ns % 1000000000 / 1000};
        if (b) memset((void *)b, 0, sizeof(struct timezone));
        return 0;
    }
    default: return scheduling(r);
    }
}
