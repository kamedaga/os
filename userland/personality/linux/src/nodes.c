#define _GNU_SOURCE
#include "virtual.h"
#include <dirent.h>
#include <stdio.h>
#include <fcntl.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <string.h>

/* 一覧と名前解決の両方がこの表を参照する。PID、FD、CPU 番号は
 * 対応する名前空間を列挙して補う。 */
struct node {
    const char *path;
    int type;
    int number;
};
static const struct node nodes[] = {
    {"/proc", DT_DIR, 0}, {"/proc/self", DT_LNK, 0},
    {"/proc/thread-self", DT_LNK, 0}, {"/proc/cmdline", DT_REG, 0},
    {"/proc/cpuinfo", DT_REG, 0}, {"/proc/meminfo", DT_REG, 0},
    {"/proc/stat", DT_REG, 0}, {"/proc/uptime", DT_REG, 0}, {"/proc/version", DT_REG, 0},
    {"/proc/mounts", DT_LNK, 0}, {"/proc/filesystems", DT_REG, 0},
    {"/proc/sys", DT_DIR, 0}, {"/proc/sys/kernel", DT_DIR, 0},
    {"/proc/sys/kernel/random", DT_DIR, 0}, {"/proc/sys/kernel/random/boot_id", DT_REG, 0},
    {"/proc/sys/kernel/hostname", DT_REG, 0}, {"/proc/sys/kernel/ostype", DT_REG, 0},
    {"/proc/sys/kernel/overflowuid", DT_REG, 0}, {"/proc/sys/kernel/overflowgid", DT_REG, 0},
    {"/dev", DT_DIR, 0}, {"/dev/console", DT_LNK, 0},
    {"/dev/dri", DT_DIR, 0}, {"/dev/dri/card0", DT_CHR, 226},
    {"/dev/dri/renderD128", DT_CHR, 227},
    {"/dev/net", DT_DIR, 0}, {"/dev/net/tun", DT_CHR, 200},
    {"/dev/null", DT_CHR, 3}, {"/dev/zero", DT_CHR, 5},
    {"/dev/full", DT_CHR, 7}, {"/dev/random", DT_CHR, 8}, {"/dev/urandom", DT_CHR, 9},
    {SLAVE_DIRECTORY, DT_DIR, 0},
    {"/dev/ptmx", DT_CHR, 2}, {SLAVE_PREFIX "ptmx", DT_CHR, 2},
    {"/dev/tty", DT_CHR, 0}, {"/dev/fd", DT_LNK, 0},
    {"/dev/stdin", DT_LNK, 0}, {"/dev/stdout", DT_LNK, 1}, {"/dev/stderr", DT_LNK, 2},
    {"/sys/fs", DT_DIR, 0}, {CGROUP_ROOT, DT_DIR, 0},
    {"/sys", DT_DIR, 0}, {"/sys/devices", DT_DIR, 0},
    {"/sys/devices/system", DT_DIR, 0}, {"/sys/devices/system/cpu", DT_DIR, 0},
    {"/sys/devices/system/cpu/online", DT_REG, 0},
    {"/sys/devices/system/cpu/possible", DT_REG, 0},
    {"/sys/devices/system/cpu/present", DT_REG, 0},
};

int decimal(const char *s)
{
    int n = 0;
    if (!*s) return -1;
    for (; *s; ++s) {
        int digit = *s - '0';
        if (digit < 0 || digit > 9 || n > (INT32_MAX - digit) / 10) return -1;
        n = 10 * n + digit;
    }
    return n;
}

/* マウント ID はセッション内で固定。FileD のデバイス番号は実際に
 * マウントされているディレクトリから取得する。 */
static void mount_entry(struct virtual_file *v, int id, int parent, const char *source,
                        const char *path, const char *type, const char *options, bool native)
{
    if (!v->mountinfo) {
        append_text(v, "%s %s %s %s 0 0\n", source, path, type, options);
        return;
    }
    struct stat st = {0};
    if (native) backing_stat(AT_FDCWD, path, 0, &st);
    append_text(v, "%d %d %u:%u / %s %s - %s %s %s\n", id, parent,
                (unsigned)major(st.st_dev), (unsigned)minor(st.st_dev), path, options,
                type, source, !strncmp(options, "ro", 2) ? "ro" : "rw");
}

void append_mounts(struct virtual_file *v)
{
    struct statfs fs;
    const char *root = "rootfs";
    if (!path_statfs("/", &fs)) {
        if (fs.f_type == 0xef53) root = "ext4";
        if (fs.f_type == 0x01021994) root = "tmpfs";
    }
    mount_entry(v, 1, 1, "rootfs", "/", root, "rw", true);
    /* Only report the boot volume when FileD actually exposes a FAT mount. */
    if (!path_statfs("/boot/efi", &fs) && fs.f_type == 0x4d44)
        mount_entry(v, 11, 1, "pacha-esp", "/boot/efi", "vfat",
                    "rw,nosuid,nodev", true);
    mount_entry(v, 2, 1, "proc", "/proc", "proc", "ro", false);
    mount_entry(v, 3, 1, "dev", "/dev", "devtmpfs", "rw", false);
    mount_entry(v, 4, 1, "sysfs", "/sys", "sysfs", "ro", false);
    mount_entry(v, 5, 4, "cgroup2", CGROUP_ROOT, "cgroup2", "rw,nosuid,nodev,noexec", false);
    if (launch_info()->terminal || launch_info()->ptmx)
        mount_entry(v, 6, 3, "devpts", SLAVE_DIRECTORY, "devpts", "rw,nosuid,noexec", false);
    if (selinux_mount("/sys/fs/selinux"))
        mount_entry(v, 7, 4, "selinuxfs", "/sys/fs/selinux", "selinuxfs", "rw,nosuid,nodev,noexec", true);
    const char *paths[] = {"/dev/shm", "/run", "/tmp"};
    for (unsigned i = 0; i < sizeof paths / sizeof *paths; ++i)
        if (!path_statfs(paths[i], &fs) && fs.f_type == 0x01021994)
            mount_entry(v, 8 + i, i ? 1 : 3, "tmpfs", paths[i], "tmpfs", "rw,nosuid,nodev", true);
}

static int directory(struct virtual_file *v, const struct pacha_system_info *sys)
{
    v->st.st_mode = S_IFDIR | 0555;
    size_t len = strlen(v->path);
    for (size_t i = 0; i < sizeof nodes / sizeof *nodes; ++i) {
        const char *path = nodes[i].path;
        if ((!launch_info()->terminal && !strcmp(path, "/dev/console")) ||
            (!launch_info()->gpu && !strncmp(path, "/dev/dri", 8)) ||
            (nodes[i].number == 226 && launch_info()->gpu < 2)) continue;
        if (!launch_info()->ptmx && nodes[i].type == DT_CHR && nodes[i].number == 2) {
            continue;
        }
        if (strncmp(path, v->path, len) || path[len] != '/') continue;
        const char *name = path + len + 1;
        if (!strchr(name, '/')) add_entry(v, name, nodes[i].type);
    }
    if (launch_info()->input && !strcmp(v->path, "/dev")) add_entry(v, "input", DT_DIR);
    if (launch_info()->input || launch_info()->gpu == 2) {
        if (!strcmp(v->path, "/sys/devices")) add_entry(v, "virtual", DT_DIR);
        if (!strcmp(v->path, "/sys")) {
            add_entry(v, "class", DT_DIR);
            add_entry(v, "dev", DT_DIR);
            if (launch_info()->input) add_entry(v, "bus", DT_DIR);
        }
    }
    char number[32];
    if (!strcmp(v->path, "/dev") && launch_info()->terminal && launch_info()->ptmx) {
        for (int vt = 1; vt <= LPRS_VT_COUNT; ++vt) {
            snprintf(number, sizeof number, "tty%d", vt);
            add_entry(v, number, DT_CHR);
        }
    }
    if (!strcmp(v->path, SLAVE_DIRECTORY)) {
        int start = 0;
        for (;;) {
            int next = terminal_next(start);
            if (next == -ENOENT) {
                return v->error;
            }
            if (next < 0) {
                return next;
            }
            if (next < start) {
                return -EPROTO;
            }
            snprintf(number, sizeof number, "%d", next);
            add_entry(v, number, DT_CHR);
            if (v->error || next == INT32_MAX) {
                return v->error;
            }
            start = next + 1;
        }
    }
    if (!strcmp(v->path, "/proc")) {
        int pid = 0;
        while ((pid = job_call(LPRS_PROC_NEXT, pid, 0)) > 0) {
            snprintf(number, sizeof number, "%d", pid);
            add_entry(v, number, DT_DIR);
            if (v->error) return v->error;
        }
        if (pid < 0) return pid;
    }
    if (!strcmp(v->path, "/sys/devices/system/cpu")) {
        for (unsigned long cpu = 0; cpu < sys->cpus; ++cpu) {
            snprintf(number, sizeof number, "cpu%lu", cpu);
            add_entry(v, number, DT_DIR);
        }
    }
    return v->error;
}

static int regular(struct virtual_file *v, const struct pacha_system_info *sys)
{
    const char *path = v->path;
    v->st.st_mode = S_IFREG | 0444;
    if (!strcmp(path, "/proc/cpuinfo") || !strcmp(path, "/proc/meminfo") ||
        !strcmp(path, "/proc/uptime") || !strcmp(path, "/proc/stat"))
        return statistics(v, sys);
    /* Linux カーネルへの起動引数は渡されていない。PID 1 の argv とは別。 */
    if (!strcmp(path, "/proc/cmdline")) append_text(v, "\n");
    else if (!strcmp(path, "/proc/version")) append_text(v, "Linux version PachaOS LPR\n");
    else if (!strcmp(path, "/proc/sys/kernel/hostname")) v->hostname = true;
    else if (!strcmp(path, "/proc/sys/kernel/random/boot_id")) {
        const char *id = session_boot_id();
        if (!id) return -EIO;
        append_text(v, "%s\n", id);
    }
    else if (!strcmp(path, "/proc/sys/kernel/ostype")) append_text(v, "Linux\n");
    else if (!strcmp(path, "/proc/sys/kernel/overflowuid") ||
             !strcmp(path, "/proc/sys/kernel/overflowgid")) append_text(v, "65534\n");
    else if (!strcmp(path, "/proc/filesystems"))
        append_text(v, "nodev\tproc\nnodev\tdevtmpfs\nnodev\tsysfs\nnodev\tselinuxfs\n");
    else if (sys->cpus == 1) append_text(v, "0\n");
    else append_text(v, "0-%lu\n", sys->cpus - 1);
    return v->error;
}

static int link_node(struct virtual_file *v, const struct node *node, int follow)
{
    v->st.st_mode = S_IFLNK | 0777;
    if (!strcmp(node->path, "/proc/self") || !strcmp(node->path, "/proc/thread-self"))
        return proc_lookup(v, follow);
    if (!strcmp(node->path, "/dev/console")) {
        /* Supervisor の寿命中保持される初期 PTY だけを既存の権限で開く。 */
        if (!launch_info()->terminal) return -ENOENT;
        if (follow) {
            strcpy(v->path, INITIAL_SLAVE);
            return lookup_node(v, 1);
        }
        append_text(v, INITIAL_SLAVE);
        return v->error;
    }
    if (!strcmp(node->path, "/proc/mounts")) {
        if (follow) {
            v->st.st_mode = S_IFREG | 0444;
            v->mounts = true;
            append_mounts(v);
        } else append_text(v, "self/mounts");
    } else if (!strcmp(node->path, "/dev/fd")) {
        if (follow) {
            strcpy(v->path, "/proc/self/fd");
            return proc_lookup(v, 1);
        }
        append_text(v, "/proc/self/fd");
    } else if (follow) v->alias = node->number;
    else append_text(v, "/proc/self/fd/%d", node->number);
    return v->error;
}

/* gpudのVirtIO専用PCI名前空間には一つの機能だけが存在する。
 * 同じデバイスの両minorから、委譲されたノードだけを列挙する。 */
static int gpu_node(struct virtual_file *v, int follow)
{
    const char *path = v->path;
    const char *prefixes[] = {"/sys/dev/char/226:128", "/sys/dev/char/226:0",
                              "/sys/devices/virtual/drm/card0", "/sys/class/drm/card0"};
    for (unsigned i = 0; i < sizeof prefixes / sizeof *prefixes; ++i) {
        if (!launch_info()->gpu || (i && launch_info()->gpu < 2)) break;
        size_t n = strlen(prefixes[i]);
        if (strncmp(path, prefixes[i], n) || (path[n] && path[n] != '/')) continue;
        const char *tail = path+n;
        v->st.st_mode = S_IFDIR | 0555;
        if (!*tail || !strcmp(tail, "/device")) return 0;
        if (!strcmp(tail, "/device/drm")) {
            if (launch_info()->gpu == 2) add_entry(v, "card0", DT_DIR);
            add_entry(v, "renderD128", DT_DIR);
            return v->error;
        }
        if (!strcmp(tail, "/device/subsystem")) {
            if (!follow) {
                v->st.st_mode = S_IFLNK | 0777;
                append_text(v, "/sys/bus/pci");
            }
            return v->error;
        }
        v->st.st_mode = S_IFREG | 0444;
        if (!strcmp(tail, "/device/vendor")) append_text(v, "0x1af4\n");
        else if (!strcmp(tail, "/device/device")) append_text(v, "0x1050\n");
        else if (!strcmp(tail, "/device/uevent"))
            append_text(v, "PCI_SLOT_NAME=0000:00:00.0\nPCI_ID=1AF4:1050\n");
        else if (!strcmp(tail, "/device/revision")) append_text(v, "0x01\n");
        else if (!strcmp(tail, "/device/subsystem_vendor")) append_text(v, "0x1af4\n");
        else if (!strcmp(tail, "/device/subsystem_device")) append_text(v, "0x1100\n");
        else return -ENOENT;
        return v->error;
    }
    return -ENOENT;
}

int lookup_node(struct virtual_file *v, int follow)
{
    if (launch_info()->gpu == 2 || launch_info()->input) {
        int rc = seat_node(v, follow);
        if (rc != -ENOENT) return rc;
    }
    if (launch_info()->input) {
        int rc = input_node(v, follow);
        if (rc != -ENOENT) return rc;
    }
    if (cgroup_path(v->path)) return cgroup_lookup(v);
    if (!strncmp(v->path, "/sys/dev/char/", 14) || !strncmp(v->path, "/sys/class/drm/", 15) ||
        !strncmp(v->path, "/sys/devices/virtual/drm/", 25)) return gpu_node(v, follow);
    if (!strcmp(v->path, "/etc/resolv.conf")) {
        uint8_t dns[4];
        int error = network_resolver(dns);
        if (error) {
            return error;
        }
        v->st.st_mode = S_IFREG | 0444;
        if (dns[0]) {
            append_text(v, "nameserver %u.%u.%u.%u\n", dns[0], dns[1], dns[2], dns[3]);
        }
        return v->error;
    }
    if (terminal_number(v->path) >= 0) {
        v->device = DEV_TTY;
        v->st.st_mode = S_IFCHR;
        return 0;
    }
    struct pacha_system_info sys;
    if (pacha_sys_system_info(&sys)) return -EIO;
    for (size_t i = 0; i < sizeof nodes / sizeof *nodes; ++i) {
        const struct node *node = nodes + i;
        if (strcmp(v->path, node->path)) continue;
        if ((!launch_info()->gpu && !strncmp(node->path, "/dev/dri", 8)) ||
            (node->number == 226 && launch_info()->gpu < 2)) return -ENOENT;
        switch (node->type) {
        case DT_DIR: return directory(v, &sys);
        case DT_REG: return regular(v, &sys);
        case DT_LNK: return link_node(v, node, follow);
        case DT_CHR:
            v->st.st_mode = S_IFCHR | 0666;
            v->st.st_rdev = node->number ? 256 + node->number : 5 * 256;
            switch (node->number) {
            case 0: v->device = DEV_TTY; break;
            case 2:
                if (!launch_info()->ptmx) {
                    return -ENOENT;
                }
                v->st.st_rdev = 5 * 256 + 2;
                v->device = DEV_PTMX;
                break;
            case 226: case 227:
                v->device = DEV_DRM;
                v->st.st_rdev = 226 * 256 + (node->number == 226 ? 0 : 128);
                break;
            case 200:
                v->st.st_rdev = 10 * 256 + 200;
                v->device = DEV_TUN;
                break;
            case 3: v->device = DEV_NULL; break;
            case 5: v->device = DEV_ZERO; break;
            case 7: v->device = DEV_FULL; break;
            default: v->device = DEV_RANDOM;
            }
            return 0;
        }
    }
    if (!strncmp(v->path, "/proc/", 6)) return proc_lookup(v, follow);
    if (!strncmp(v->path, "/dev/fd/", 8)) {
        size_t n = strlen(v->path + 8);
        if (n + 15 > sizeof v->path) return -ENAMETOOLONG;
        memmove(v->path + 14, v->path + 8, n + 1);
        memcpy(v->path, "/proc/self/fd/", 14);
        return proc_lookup(v, follow);
    }
    static const char prefix[] = "/sys/devices/system/cpu/cpu";
    if (!strncmp(v->path, prefix, sizeof prefix - 1)) {
        const char *id = v->path + sizeof prefix - 1;
        size_t len = strcspn(id, "/");
        if (!len || len >= 12) return -ENOENT;
        char buf[12] = {0};
        memcpy(buf, id, len);
        int cpu = decimal(buf);
        if (cpu < 0 || (unsigned)cpu >= sys.cpus) return -ENOENT;
        if (!id[len]) {
            v->st.st_mode = S_IFDIR | 0555;
            add_entry(v, "online", DT_REG);
        } else if (!strcmp(id + len, "/online")) {
            v->st.st_mode = S_IFREG | 0444;
            append_text(v, "1\n");
        } else return -ENOENT;
        return v->error;
    }
    return -ENOENT;
}
