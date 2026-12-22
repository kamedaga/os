#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statfs.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

static void check(int condition, int line)
{
    if (!condition) {
        fprintf(stderr, "SELinux probe failed at %d errno=%d\n", line, errno);
        exit(91);
    }
}

#define CHECK(expr) check((expr), __LINE__)

static void expect_private(const char *path)
{
    char context[256] = {0};
    ssize_t size = getxattr(path, "security.selinux", context, sizeof context - 1);
    CHECK(size > 0);
    CHECK(!strcmp(context, "system_u:object_r:private_t"));
}

static void check_file(const char *path, int allowed)
{
    struct stat info;
    CHECK(!stat(path, &info));
    CHECK(info.st_mode & S_IROTH);

    int fd = open(path, O_RDONLY);
    if (!allowed) {
        CHECK(fd < 0 && errno == EACCES);
        CHECK(access(path, R_OK) < 0 && errno == EACCES);
        return;
    }

    CHECK(fd >= 0);
    char value;
    CHECK(read(fd, &value, 1) == 1 && value == 'P');
    CHECK(!close(fd));
    CHECK(!access(path, R_OK));
}

static int read_number(const char *path)
{
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    char value[32] = {0};
    CHECK(read(fd, value, sizeof value - 1) > 0);
    CHECK(!close(fd));
    return atoi(value);
}

static int begin_query(const char *path, const char *request)
{
    int fd = open(path, O_RDWR);
    CHECK(fd >= 0);
    size_t size = strlen(request);
    CHECK(write(fd, request, size) == (ssize_t)size);
    return fd;
}

static void check_answer(int fd, const char *expected)
{
    char answer[256] = {0};
    CHECK(read(fd, answer, sizeof answer - 1) > 0);
    CHECK(!strcmp(answer, expected));
    CHECK(!close(fd));
}

static void check_selinuxfs(int permissive)
{
    struct statfs fs;
    CHECK(!statfs("/sys/fs/selinux", &fs));
    CHECK(fs.f_type == 0xf97cff8c);
    CHECK(read_number("/sys/fs/selinux/enforce") == !permissive);
    CHECK(read_number("/sys/fs/selinux/policyvers") > 0);
    CHECK(!read_number("/sys/fs/selinux/mls"));

    const char *writer = "system_u:system_r:workload_t";
    const char *reader = "system_u:system_r:reader_t";
    const char *private = "system_u:object_r:private_t";
    const char *plain = "system_u:object_r:file_t";

    /* 同じノードへの二つの照会を逆順で読み出す。 */
    int a = begin_query("/sys/fs/selinux/context", writer);
    int b = begin_query("/sys/fs/selinux/context", reader);
    check_answer(b, reader);
    check_answer(a, writer);

    int file = read_number("/sys/fs/selinux/class/file/index");
    int permission = read_number("/sys/fs/selinux/class/file/perms/read");
    CHECK(file > 0 && permission > 0 && permission <= 32);

    char request[256];
    snprintf(request, sizeof request, "%s %s %d marked", writer, plain, file);
    check_answer(begin_query("/sys/fs/selinux/create", request), private);
    snprintf(request, sizeof request, "%s %s %d", writer, plain, file);
    check_answer(begin_query("/sys/fs/selinux/relabel", request), plain);
    check_answer(begin_query("/sys/fs/selinux/user", "system_u:system_r:workload_t system_u"), "0");

    snprintf(request, sizeof request, "%s %s %d", reader, private, file);
    int fd = begin_query("/sys/fs/selinux/access", request);
    char result[128] = {0};
    CHECK(read(fd, result, sizeof result - 1) > 0);
    unsigned allowed, generation;
    CHECK(sscanf(result, "%x %*x %*x %*x %u", &allowed, &generation) == 2);
    CHECK(generation > 0 && !(allowed & (1U << (permission - 1))));
    CHECK(!close(fd));
    puts("Linux selinuxfs passed");
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    CHECK(getuid() == 1000 && geteuid() == 1000);
    CHECK(getgid() == 1000 && getegid() == 1000);
    int writer = !strcmp(argv[1], "writer");
    if (writer) {
        umask(0022);
        int fd = open("/scratch/marked", O_CREAT | O_EXCL | O_RDWR, 0644);
        CHECK(fd >= 0);
        CHECK(write(fd, "P", 1) == 1);
        CHECK(!close(fd));
        expect_private("/scratch/marked");
        expect_private("/labelled");
        expect_private("/scratch/explicit");
    }

    int permissive = !access("/permissive-test", F_OK);
    if (writer) {
        check_selinuxfs(permissive);
        int fd = open("/etc/selinux/kobox/enforce", O_WRONLY);
        if (permissive) {
            CHECK(fd >= 0);
            CHECK(!close(fd));
        } else {
            CHECK(fd < 0 && errno == EACCES);
        }
    }

    int allowed = writer || permissive;
    check_file("/data", 1);
    check_file("/labelled", allowed);
    check_file("/scratch/marked", allowed);
    check_file("/scratch/explicit", allowed);
    puts(writer ? "SELinux writer passed" : "SELinux reader passed");
    return 0;
}
