#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "pseudofs failed at %d errno=%d\n", __LINE__, errno); _exit(91); \
} } while (0)

static char buffer[16384];

static char *contents(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    size_t used = 0;
    for (;;) {
        ssize_t n = read(fd, buffer + used, sizeof buffer - used - 1);
        CHECK(n >= 0);
        if (!n) break;
        used += n;
    }
    CHECK(!close(fd));
    buffer[used] = 0;
    return buffer;
}

static int listed(const char *path, const char *name)
{
    DIR *dir = opendir(path);
    CHECK(dir);
    int found = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)))
        if (!strcmp(entry->d_name, name)) ++found;
    CHECK(!closedir(dir));
    return found == 1;
}

static void processes(void)
{
    char expected[64];
    snprintf(expected, sizeof expected, "Uid:\t%u\t", getuid());
    CHECK(strstr(contents("/proc/1/status"), expected));
    CHECK(!strcmp(contents("/proc/1/comm"), "sh\n"));
    CHECK(!strcmp(contents("/proc/self/cmdline"), "/bin/pseudofs"));
    CHECK(strstr(contents("/proc/self/maps"), "[stack]"));
    CHECK(strstr(contents("/proc/mounts"), "/sys sysfs"));
    CHECK(listed("/proc", "1") && listed("/proc/self", "fd"));
    int dir = open("/proc/self", O_RDONLY | O_DIRECTORY);
    CHECK(dir >= 0);
    int fd = openat(dir, "comm", O_RDONLY);
    CHECK(fd >= 0 && read(fd, buffer, 3) == 3 && !memcmp(buffer, "pse", 3));
    int other = dup(fd);
    CHECK(other >= 0 && read(other, buffer, 3) == 3 && !memcmp(buffer, "udo", 3));
    CHECK(!close(fd) && !close(other));
    ssize_t n = readlinkat(dir, "exe", buffer, sizeof buffer);
    CHECK(n == 13 && !memcmp(buffer, "/bin/pseudofs", 13));
    CHECK(!close(dir));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) _exit(0);
    siginfo_t info;
    CHECK(!waitid(P_PID, child, &info, WEXITED | WNOWAIT));
    snprintf(expected, sizeof expected, "/proc/%d/status", child);
    CHECK(strstr(contents(expected), "State:\tZ"));
    CHECK(waitpid(child, NULL, 0) == child);
    CHECK(open(expected, O_RDONLY) == -1 && errno == ENOENT);
}

static void devices(void)
{
    int fd = open("/dev/null", O_RDWR);
    CHECK(fd >= 0 && write(fd, "x", 1) == 1 && !read(fd, buffer, 1));
    char name[64];
    snprintf(name, sizeof name, "/proc/self/fd/%d", fd);
    CHECK(readlink(name, buffer, sizeof buffer) == 9 && !memcmp(buffer, "/dev/null", 9));
    int alias = open(name, O_RDWR);
    CHECK(alias >= 0 && !close(fd) && !read(alias, buffer, 1) && !close(alias));
    CHECK(readlink(name, buffer, sizeof buffer) == -1 && errno == ENOENT);
    fd = open("/dev/zero", O_RDONLY);
    CHECK(fd >= 0 && read(fd, buffer, 32) == 32);
    for (int i = 0; i < 32; ++i) CHECK(!buffer[i]);
    char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    CHECK(p != MAP_FAILED && !p[0] && !munmap(p, 4096) && !close(fd));
    fd = open("/dev/full", O_WRONLY);
    CHECK(fd >= 0 && write(fd, "x", 1) == -1 && errno == ENOSPC && !close(fd));
    fd = open("/dev/urandom", O_RDONLY);
    CHECK(fd >= 0 && read(fd, buffer, 32) == 32 && !close(fd));
    CHECK(listed("/dev", "tty"));
}

static void published(void)
{
    CHECK(listed("/dev", "provider"));
    CHECK(!strcmp(contents("/dev/provider"), "published"));
    CHECK(listed("/sys", "bus"));
    CHECK(listed("/sys/devices", "system"));

    DIR *dir = opendir("/sys/bus/pci/devices");
    CHECK(dir);
    struct dirent *entry;
    do {
        entry = readdir(dir);
        CHECK(entry);
    } while (entry->d_name[0] == '.');
    ssize_t n = readlinkat(dirfd(dir), entry->d_name, buffer, sizeof buffer - 1);
    CHECK(n > 0);
    buffer[n] = 0;
    CHECK(strstr(buffer, entry->d_name));
    const char *prefix = "../../../devices/";
    CHECK(strstr(buffer, prefix) == buffer);
    char parent[32];
    snprintf(parent, sizeof parent, "pci%.7s", entry->d_name);
    CHECK(listed("/sys/devices", parent));
    char path[320];
    snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/class", entry->d_name);
    CHECK(!strcmp(contents(path), "0x010802\n"));
    CHECK(open(path, O_WRONLY) < 0 && errno == EROFS);
    snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/uevent", entry->d_name);
    CHECK(strstr(contents(path), entry->d_name));
    CHECK(!closedir(dir));
}

static void statistics(void)
{
    unsigned long total, free_kb, available;
    CHECK(sscanf(contents("/proc/meminfo"), "MemTotal: %lu kB MemFree: %lu kB MemAvailable: %lu",
                 &total, &free_kb, &available) == 3);
    CHECK(free_kb && free_kb <= total && available == free_kb);
    CHECK(strstr(contents("/proc/cpuinfo"), "model name"));
    unsigned long user, kernel, idle, irq;
    CHECK(sscanf(contents("/proc/stat"), "cpu %lu 0 %lu %lu 0 %lu", &user, &kernel, &idle, &irq) == 4);
    CHECK(user + kernel > 0 && strstr(buffer, "\ncpu0 "));
    unsigned long seconds, fraction, idle_sec, idle_frac;
    CHECK(sscanf(contents("/proc/uptime"), "%lu.%lu %lu.%lu",
                 &seconds, &fraction, &idle_sec, &idle_frac) == 4);
    CHECK(seconds && idle_sec * 100 + idle_frac >= idle);
}

int main(int argc, char **argv)
{
    if (argc == 1) {
        execl("/proc/self/exe", "/bin/pseudofs", "again", NULL);
        CHECK(0);
    }
    CHECK(argc == 2 && !strcmp(argv[1], "again"));
    processes();
    devices();
    statistics();
    published();
    struct statfs fs;
    CHECK(!statfs("/proc", &fs) && fs.f_type == 0x9fa0);
    CHECK(!chdir("/sys/devices/system/cpu"));
    CHECK(!strcmp(contents("cpu0/online"), "1\n"));
    CHECK(!chdir("/"));
    CHECK(listed("/sys/devices/system/cpu", "cpu0"));
    CHECK(!strcmp(contents("/sys/devices/system/cpu/cpu0/online"), "1\n"));
    CHECK(open("/sys/devices/system/cpu/online", O_WRONLY) == -1 && errno == EROFS);
    CHECK(open("/sys/devices/unknown", O_RDONLY) == -1 && errno == ENOENT);
    printf("Linux virtual files passed uid=%u online=%s", getuid(),
           contents("/sys/devices/system/cpu/online"));
    return 0;
}
