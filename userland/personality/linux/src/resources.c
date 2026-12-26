#define _GNU_SOURCE
#include "descriptors.h"
#include "../../../lpr_supervisor/include/lpr_supervisor/capabilities.h"
#include <sched.h>
#include <fcntl.h>
#include <sys/mount.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/sysinfo.h>

/* fork は表を複製し、exec は維持する。NOFILE は Linux 番号だけに適用し、
 * Supervisor や FileD と通信するための native FD には適用しない。 */
static struct rlimit limits[RLIM_NLIMITS];
static int initialized;

static void init_limits(void)
{
    if (initialized) {
        return;
    }
    for (size_t i = 0; i < RLIM_NLIMITS; ++i) {
        limits[i] = (struct rlimit){RLIM_INFINITY, RLIM_INFINITY};
    }
    limits[RLIMIT_NOFILE] = (struct rlimit){1u << 20, 1u << 20};
    limits[RLIMIT_STACK].rlim_cur = 1024 * 1024;
    limits[RLIMIT_MEMLOCK].rlim_cur = 65536;
    limits[RLIMIT_MSGQUEUE].rlim_cur = 819200;
    limits[RLIMIT_RTPRIO] = limits[RLIMIT_NICE] = (struct rlimit){0, 0};
    initialized = 1;
}

_Static_assert(RLIM_NLIMITS == 16, "Unexpected resource limit count");

void save_limits(struct lprs_arguments *args)
{
    init_limits();
    memcpy(args->limits, limits, sizeof limits);
}

void restore_limits(const struct lprs_arguments *args)
{
    memcpy(limits, args->limits, sizeof limits);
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
    if (pid && pid != process_id()) {
        return -ESRCH;
    }
    if (resource >= RLIM_NLIMITS) {
        return -EINVAL;
    }
    init_limits();
    struct rlimit previous = limits[resource];
    if (next) {
        struct rlimit value = *next;
        if (value.rlim_cur > value.rlim_max) {
            return -EINVAL;
        }
        if (value.rlim_max > previous.rlim_max &&
            job_call(LPRS_RAISE_LIMIT, 0, 0)) {
            return -EPERM;
        }
        limits[resource] = value;
    }
    if (out) {
        *out = previous;
    }
    return 0;
}

static int self(int id)
{
    return !id || id == process_id() || id == thread_id();
}

static long scheduling(registers *r)
{
    int n = r->rax, id = r->rdi;
    if (n == SYS_sched_get_priority_min || n == SYS_sched_get_priority_max) {
        if (id == SCHED_RR || id == SCHED_FIFO) {
            return n == SYS_sched_get_priority_min ? 1 : 99;
        }
        return id == SCHED_OTHER || id == SCHED_IDLE || id == SCHED_BATCH ? 0 : -EINVAL;
    }
    if (id < 0) {
        return -EINVAL;
    }
    if (!self(id)) {
        return -ESRCH;
    }
    if (n == SYS_sched_getscheduler) {
        return SCHED_OTHER;
    }
    if (n == SYS_sched_getaffinity) {
        struct pacha_system_info info;
        if (pacha_sys_system_info(&info)) {
            return -EIO;
        }
        size_t bytes = (info.cpus + 63) / 64 * 8;
        if (r->rsi < bytes || r->rsi % 8) {
            return -EINVAL;
        }
        unsigned char *mask = (void *)r->rdx;
        if (!mask) {
            return -EFAULT;
        }
        memset(mask, 0, bytes);
        for (unsigned i = 0; i < info.cpus; ++i) {
            mask[i / 8] |= 1u << (i % 8);
        }
        return bytes;
    }
    int *priority = (void *)(n == SYS_sched_setscheduler ? r->rdx : r->rsi);
    if (!priority) {
        return -EFAULT;
    }
    if (n == SYS_sched_getparam) {
        *priority = 0;
        return 0;
    }
    if (n == SYS_sched_setscheduler && r->rsi != SCHED_OTHER) {
        return -EPERM;
    }
    return *priority ? -EINVAL : 0;
}

/* 分離できない要求を通常の fork として実行しない。 */
bool requests_namespace(uint64_t flags)
{
    unsigned namespaces = CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWUSER |
                          CLONE_NEWPID | CLONE_NEWNET | CLONE_NEWCGROUP;
    return (flags & namespaces) != 0;
}

static int unshare_state(unsigned long flags)
{
    if (requests_namespace(flags)) {
        return -EPERM;
    }
    if (flags & ~(unsigned long)(CLONE_FS | CLONE_FILES | CLONE_SYSVSEM)) {
        return -EINVAL;
    }
    if (flags == CLONE_FILES) {
        return files_unshare();
    }
    /* 単独の Thread は既に独立した FD 表と作業ディレクトリを持つ。 */
    return !flags || single_thread() ? 0 : -EOPNOTSUPP;
}

static long system_info(void *out)
{
    enum { LINUX_SYSINFO_BYTES = 112 };
    if (!guest_accessible(out, LINUX_SYSINFO_BYTES, PACHA_VM_WRITE)) return -EFAULT;
    struct pacha_system_info sys;
    struct pacha_system_usage usage;
    if (pacha_sys_system_info(&sys) ||
        pacha_sys_system_usage((struct pacha_value){0}, &usage))
        return -EIO;

    /* /proc/meminfo と同じページ数をバイトに換算する。
     * 集計していない負荷とタスク数は 0 のまま返す。 */
    struct sysinfo info;
    memset(&info, 0, sizeof info);
    info.uptime = (monotonic_ns() + 999999999) / 1000000000;
    info.totalram = sys.pages * sys.page_bytes;
    info.freeram = usage.free_pages * sys.page_bytes;
    info.mem_unit = 1;
    /* musl の末尾の予約領域は Linux x86_64 の出力に含まれない。 */
    _Static_assert(offsetof(struct sysinfo, mem_unit) == 104, "sysinfo layout");
    memcpy(out, &info, LINUX_SYSINFO_BYTES);
    return 0;
}

static bool mount_argument(uintptr_t value, const char *expected)
{
    size_t size = strlen(expected) + 1;
    return guest_accessible((void *)value, size, PACHA_VM_READ) &&
           !memcmp((void *)value, expected, size);
}

/* BootFS が選択した検査済みの ESP だけをストレージに要求する。
 * Linux の文字列をデバイス名としてストレージには渡さない。 */
static long mount_esp(registers *r)
{
    if (!capable(current_credentials(), LC_SYS_ADMIN) ||
        !mount_argument(r->rdi, "pacha-esp") || !mount_argument(r->rsi, "/boot/efi") ||
        !mount_argument(r->rdx, "vfat") || r->r10 != (MS_NODEV | MS_NOSUID) ||
        !mount_argument(r->r8, "umask=0077")) return -EPERM;
    int fd = __pachaos_native_syscall(SYS_open, (long)"/run/pacha-esp/control",
                                      O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0, 0, 0, 0);
    if (fd < 0) return fd;
    long rc = __pachaos_native_syscall(SYS_write, fd, (long)"mount\n", 6, 0, 0, 0);
    __pachaos_native_syscall(SYS_close, fd, 0, 0, 0, 0, 0);
    if (rc != 6) return rc < 0 ? rc : -EIO;
    return job_call(LPRS_MOUNT_CHANGED, 0, 0);
}

long resource_call(registers *r)
{
    long a = r->rdi, b = r->rsi;
    switch (r->rax) {
    case SYS_setxattr:
    case SYS_lsetxattr:
    case SYS_fsetxattr:
    case SYS_getxattr:
    case SYS_lgetxattr:
    case SYS_fgetxattr:
    case SYS_listxattr:
    case SYS_llistxattr:
    case SYS_flistxattr:
    case SYS_removexattr:
    case SYS_lremovexattr:
    case SYS_fremovexattr:
        return linux_xattr(r);
    case SYS_unshare:
        if (a == CLONE_NEWUSER) return credential_call(r);
        return unshare_state(a);
    case SYS_membarrier:
        /* QUERY に対して、全 CPU で保証できる命令だけを広告する。 */
        return !a && !b ? 0 : -EINVAL;
    case SYS_fsopen:
        if (b & ~1UL) return -EINVAL; /* FSOPEN_CLOEXEC */
        if (mount_argument(a, "vfat")) return -ENOSYS;
        return -EPERM;
    case SYS_mount:
        return mount_esp(r);
    case SYS_reboot:
        return -EPERM;
    case SYS_clock_settime:
        if (a != CLOCK_REALTIME) {
            return -EINVAL;
        }
        return b ? -EPERM : -EFAULT;
    case SYS_settimeofday:
        if (b) {
            return -EINVAL;
        }
        return a ? -EPERM : 0;
    case SYS_getrlimit:
        return b ? limit(0, a, NULL, (void *)b) : -EFAULT;
    case SYS_setrlimit:
        return b ? limit(0, a, (void *)b, NULL) : -EFAULT;
    case SYS_prlimit64:
        return limit(a, b, (void *)r->rdx, (void *)r->r10);
    case SYS_getpriority:
    case SYS_setpriority:
        if (a != PRIO_PROCESS) {
            return a > PRIO_USER ? -EINVAL : -ENOSYS;
        }
        if (!self(b)) {
            return -ESRCH;
        }
        if (r->rax == SYS_getpriority) {
            return 20;
        }
        return r->rdx ? -EPERM : 0;
    case SYS_sysinfo:
        return system_info((void *)a);
    case SYS_time:
    case SYS_gettimeofday: {
        struct pacha_time now;
        if (pacha_sys_time_read((struct pacha_value){PACHA_REALTIME}, &now)) {
            return -EIO;
        }
        long sec = now.ns / 1000000000;
        if (r->rax == SYS_time) {
            if (a) {
                *(time_t *)a = sec;
            }
            return sec;
        }
        if (a) {
            *(struct timeval *)a = (struct timeval){sec, now.ns % 1000000000 / 1000};
        }
        if (b) {
            memset((void *)b, 0, sizeof(struct timezone));
        }
        return 0;
    }
    default:
        return scheduling(r);
    }
}
