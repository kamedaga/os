#include <unistd.h>
#include <errno.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/uio.h>
static _Thread_local const volatile unsigned long marker = 0x1122334455667788ul;
static int writable_vfs(void)
{
    static const char filename[] = "日本語.txt";
    struct stat mode;
    if (umask(0077) != 0022) return 40;
    if (mkdir("/work", 0777) != 0) return 21;
    if (stat("/work", &mode) || (mode.st_mode & 0777) != 0700) return 41;
    int directory = open("/work", O_RDONLY | O_DIRECTORY);
    if (directory < 0) return 22;
    int fd = openat(directory, filename, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0666);
    if (fd < 0 || openat(directory, filename, O_CREAT | O_EXCL | O_RDWR, 0600) != -1 ||
        errno != EEXIST || fcntl(fd, F_GETFD) != FD_CLOEXEC)
        return 23;
    if (fstat(fd, &mode) || (mode.st_mode & 0777) != 0600) return 42;
    if (linkat(directory, filename, directory, "link", 0) ||
        fchmod(fd, 0400) || fstatat(directory, "link", &mode, 0) ||
        (mode.st_mode & 0777) != 0400) return 43;
    if (openat(directory, "link", O_WRONLY) >= 0 || errno != EACCES) return 44;
    if (fchown(fd, getuid(), getgid()) ||
        fchown(fd, getuid() + 1, getgid()) != -1 || errno != EPERM) return 45;
    if (unlinkat(directory, "link", 0)) return 46;
    if (chmod("/work", 0600) || openat(directory, filename, O_RDONLY) != -1 || errno != EACCES ||
        chdir("/work") != -1 || errno != EACCES ||
        fchdir(directory) != -1 || errno != EACCES || chmod("/work", 0700)) return 47;
    char one = 'a', two = 'b', byte;
    struct iovec vectors[] = {{&one, 1}, {&two, 1}};
    if (writev(fd, vectors, 2) != 2 || lseek(fd, 0, SEEK_SET) != 0) return 24;
    int alias = dup(fd);
    if (alias < 0 || read(alias, &byte, 1) != 1 || byte != 'a' ||
        pread(fd, &byte, 1, 0) != 1 || byte != 'a' ||
        read(fd, &byte, 1) != 1 || byte != 'b' ||
        pwrite(fd, "c", 1, 0) != 1 || lseek(alias, 0, SEEK_CUR) != 2 || close(alias))
        return 25;
    if (ftruncate(fd, 8192) || fsync(fd)) return 26;
    char *private = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 4096);
    char *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (private == MAP_FAILED || shared == MAP_FAILED || private[0] != 0 || shared[0] != 'c')
        return 27;
    if (close(fd)) return 28;
    private[0] = 'p';
    shared[0] = 's';
    if (msync(shared, 4096, MS_SYNC) || munmap(private, 4096) || munmap(shared, 4096))
        return 29;
    fd = openat(directory, filename, O_RDONLY);
    if (fd < 0 || pread(fd, &byte, 1, 0) != 1 || byte != 's' ||
        pread(fd, &byte, 1, 4096) != 1 || byte != 0 || close(fd))
        return 30;
    if (dup2(directory, 20) != 20 || close(directory)) return 34;
    unsigned char entries[40];
    if (syscall(SYS_getdents64, 20, entries, 1) != -1 || errno != EINVAL) return 35;
    unsigned names = 0, files = 0;
    for (;;) {
        long got = syscall(SYS_getdents64, 20, entries, sizeof(entries));
        if (got < 0) return 36;
        if (!got) break;
        for (long at = 0; at < got;) {
            unsigned size = entries[at + 16] | (entries[at + 17] << 8);
            if (size < 20 || size > (unsigned)(got - at)) return 37;
            ++names;
            if (entries[at + 18] == 8) ++files;
            at += size;
        }
    }
    if (!names || files != 1 || lseek(20, 0, SEEK_SET) != 0 ||
        syscall(SYS_getdents64, 20, entries, sizeof(entries)) <= 0)
        return 38;
    if (fchdir(20) || close(20)) return 31;
    char cwd[16];
    if (!getcwd(cwd, sizeof(cwd)) || cwd[0] != '/' || cwd[1] != 'w') return 32;
    static const char passed[] = "Writable VFS, permissions, Unicode and mmap passed\n";
    return write(1, passed, sizeof(passed) - 1) == sizeof(passed) - 1 ? 0 : 33;
}

int main(int argc, char **argv)
{
    (void)argv;
    if (argc > 1) return writable_vfs();
    static const char text[] = "hello from static musl\n";
    if (marker != 0x1122334455667788ul) return 10;
    if (write(1, text, sizeof(text) - 1) != sizeof(text) - 1) return 11;

    static const char path[] = "fixture/message.txt";
    struct stat by_path, by_fd;
    if (stat(path, &by_path) || !S_ISREG(by_path.st_mode) || by_path.st_size != 11)
        return 12;
    if (stat("fixture/missing", &by_fd) != -1 || errno != ENOENT) return 13;
    if (stat("fixture/message.txt/..", &by_fd) != -1 || errno != ENOTDIR) return 19;
    if (stat("fixture/missing/..", &by_fd) != -1 || errno != ENOENT) return 20;
    int fd = openat(AT_FDCWD, path, O_RDONLY | O_CLOEXEC);
    if (fd < 0 || fstat(fd, &by_fd) || by_fd.st_mode != by_path.st_mode ||
        by_fd.st_size != by_path.st_size || by_fd.st_ino != by_path.st_ino)
        return 14;
    char bytes[16];
    if (read(fd, bytes, sizeof(bytes)) != 11 || bytes[0] != 'V' ||
        read(fd, bytes, sizeof(bytes)) != 0)
        return 15;
    if (lseek(fd, 4, SEEK_SET) != 4 || read(fd, bytes, 1) != 1 || bytes[0] != 'f')
        return 16;
    if (close(fd) || read(fd, bytes, 1) != -1 || errno != EBADF) return 17;
    static const char vfs_ok[] = "VFS file read OK\n";
    return write(1, vfs_ok, sizeof(vfs_ok) - 1) == sizeof(vfs_ok) - 1 ? 0 : 18;
}
