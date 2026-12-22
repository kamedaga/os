#define _GNU_SOURCE
#include "virtual.h"
#include <dirent.h>
#include <stdio.h>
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
    {"/proc/thread-self", DT_LNK, 0},
    {"/proc/cpuinfo", DT_REG, 0}, {"/proc/meminfo", DT_REG, 0},
    {"/proc/stat", DT_REG, 0}, {"/proc/uptime", DT_REG, 0}, {"/proc/version", DT_REG, 0},
    {"/proc/mounts", DT_LNK, 0}, {"/proc/filesystems", DT_REG, 0},
    {"/proc/sys", DT_DIR, 0}, {"/proc/sys/kernel", DT_DIR, 0},
    {"/proc/sys/kernel/hostname", DT_REG, 0}, {"/proc/sys/kernel/ostype", DT_REG, 0},
    {"/dev", DT_DIR, 0}, {"/dev/null", DT_CHR, 3}, {"/dev/zero", DT_CHR, 5},
    {"/dev/full", DT_CHR, 7}, {"/dev/random", DT_CHR, 8}, {"/dev/urandom", DT_CHR, 9},
    {"/dev/pts", DT_DIR, 0}, {PTY_SLAVE_PATH, DT_CHR, 0},
    {"/dev/tty", DT_CHR, 0}, {"/dev/fd", DT_LNK, 0},
    {"/dev/stdin", DT_LNK, 0}, {"/dev/stdout", DT_LNK, 1}, {"/dev/stderr", DT_LNK, 2},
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

void append_mounts(struct virtual_file *v)
{
    append_text(v, "rootfs / rootfs rw 0 0\nproc /proc proc ro 0 0\n"
                   "dev /dev devtmpfs rw 0 0\nsysfs /sys sysfs ro 0 0\n");
    if (launch_info()->terminal) {
        append_text(v, "devpts /dev/pts devpts rw,nosuid,noexec 0 0\n");
    }
    if (selinux_mount("/sys/fs/selinux")) {
        append_text(v, "selinuxfs /sys/fs/selinux selinuxfs rw,nosuid,nodev,noexec 0 0\n");
    }
}

static int directory(struct virtual_file *v, const struct pacha_system_info *sys)
{
    v->st.st_mode = S_IFDIR | 0555;
    size_t len = strlen(v->path);
    for (size_t i = 0; i < sizeof nodes / sizeof *nodes; ++i) {
        const char *path = nodes[i].path;
        if (!launch_info()->terminal && !strcmp(path, PTY_SLAVE_PATH)) {
            continue;
        }
        if (strncmp(path, v->path, len) || path[len] != '/') continue;
        const char *name = path + len + 1;
        if (!strchr(name, '/')) add_entry(v, name, nodes[i].type);
    }
    char number[32];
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
    if (!strcmp(path, "/proc/version")) append_text(v, "Linux version PachaOS LPR\n");
    else if (!strcmp(path, "/proc/sys/kernel/hostname")) append_text(v, "pachaos\n");
    else if (!strcmp(path, "/proc/sys/kernel/ostype")) append_text(v, "Linux\n");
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
    if (!strcmp(node->path, "/proc/mounts")) {
        if (follow) {
            v->st.st_mode = S_IFREG | 0444;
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

int lookup_node(struct virtual_file *v, int follow)
{
    if (!launch_info()->terminal && !strcmp(v->path, PTY_SLAVE_PATH)) {
        return -ENOENT;
    }
    struct pacha_system_info sys;
    if (pacha_sys_system_info(&sys)) return -EIO;
    for (size_t i = 0; i < sizeof nodes / sizeof *nodes; ++i) {
        const struct node *node = nodes + i;
        if (strcmp(v->path, node->path)) continue;
        switch (node->type) {
        case DT_DIR: return directory(v, &sys);
        case DT_REG: return regular(v, &sys);
        case DT_LNK: return link_node(v, node, follow);
        case DT_CHR:
            v->st.st_mode = S_IFCHR | 0666;
            v->st.st_rdev = node->number ? 256 + node->number : 5 * 256;
            switch (node->number) {
            case 0: v->device = DEV_TTY; break;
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
