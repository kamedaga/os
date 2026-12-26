// Linux comparison guest only. Keep the workload disk in a QEMU snapshot.
#define _GNU_SOURCE
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#define REQUIRE(expr) do { if ((expr) < 0) { perror(#expr); _exit(1); } } while (0)

int main(void)
{
    REQUIRE(mount("devtmpfs", "/dev", "devtmpfs", 0, NULL));
    int console = open("/dev/console", O_RDWR);
    REQUIRE(console);
    for (int i = 0; i <= 2; i++) REQUIRE(dup2(console, i));
    if (console > 2) close(console);
    const char *modules[] = {"crc32c_generic", "nvme-core", "nvme", "crc16", "mbcache", "jbd2", "ext4"};
    for (size_t i = 0; i < sizeof modules / sizeof *modules; ++i) {
        int fd = open(modules[i], O_RDONLY);
        REQUIRE(fd);
        REQUIRE(syscall(SYS_finit_module, fd, "", 0));
        close(fd);
    }
    for (int i = 0; i < 500 && access("/dev/nvme0n1p1", F_OK); i++) usleep(10000);
    REQUIRE(mount("/dev/nvme0n1p1", "/root", "ext4", 0, NULL));
    REQUIRE(mount("devtmpfs", "/root/dev", "devtmpfs", 0, NULL));
    REQUIRE(mkdir("/root/dev/shm", 01777));
    REQUIRE(mount("tmpfs", "/root/dev/shm", "tmpfs", MS_NOSUID|MS_NODEV, "mode=1777"));
    REQUIRE(mount("tmpfs", "/root/tmp", "tmpfs", MS_NOSUID|MS_NODEV, "mode=1777"));
    REQUIRE(mount("proc", "/root/proc", "proc", 0, NULL));
    REQUIRE(mount("sysfs", "/root/sys", "sysfs", 0, NULL));
    REQUIRE(chroot("/root"));
    REQUIRE(chdir("/home/guest"));
    pid_t pid = fork();
    REQUIRE(pid);
    if (!pid) {
        gid_t groups[] = {29,44,1000};
        REQUIRE(setgroups(3, groups));
        REQUIRE(setgid(1000));
        REQUIRE(setuid(1000));
        REQUIRE(execl("/bench", "/bench", NULL));
    }
    int status, child;
    do { child = wait(&status); REQUIRE(child); } while (child != pid);
    printf("LINUX_EXIT %d\n", status);
    sync();
    reboot(RB_POWER_OFF);
}
