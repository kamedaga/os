#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "mounts failed at %d errno=%d\n", __LINE__, errno); _exit(93); \
} } while (0)

static void absent(int dir, const char *path)
{
    CHECK(openat(dir, path, O_RDONLY) == -1 && errno == ENOENT);
}

static void write_text(int dir, const char *path, const char *text)
{
    int fd = openat(dir, path, O_CREAT | O_TRUNC | O_RDWR, 0600);
    CHECK(fd >= 0);
    CHECK(write(fd, text, strlen(text)) == (ssize_t)strlen(text));
    CHECK(!close(fd));
}

static void check_text(int dir, const char *path, const char *text)
{
    char data[32] = {0};
    int fd = openat(dir, path, O_RDONLY);
    CHECK(fd >= 0);
    CHECK(read(fd, data, sizeof data) == (ssize_t)strlen(text));
    CHECK(!memcmp(data, text, strlen(text)));
    CHECK(!close(fd));
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "after-exec")) {
        CHECK(geteuid() == 1000);
        return 0;
    }

    if (argc == 2 && !strcmp(argv[1], "verify-nosuid")) {
        /* PID 1 の初期資格情報とは別に、実際の exec で判定させる。 */
        struct stat st;
        CHECK(!stat("/bin/mounts", &st));
        CHECK(st.st_uid == 0 && (st.st_mode & S_ISUID));
        int child = fork();
        CHECK(child >= 0);
        if (!child) {
            execl("/bin/mounts", "mounts", "after-exec", NULL);
            _exit(94);
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child && !status);
        puts("Linux nosuid passed");
    }

    int work = open("/work", O_RDONLY | O_DIRECTORY);
    int view = open("/view", O_RDONLY | O_DIRECTORY);
    CHECK(work >= 0 && view >= 0);
    absent(AT_FDCWD, "/hello");
    absent(work, "../../hello");
    absent(AT_FDCWD, "/scratch");
    CHECK(!symlinkat("/hello", work, "hidden-link"));
    absent(view, "hidden-link");
    CHECK(!unlinkat(work, "hidden-link", 0));

    /* 同一ファイルでも、別マウントから開いた場合の書き込み権限は異なる。 */
    write_text(work, "allowed", "visible");
    check_text(view, "allowed", "visible");
    /* 二つの bind mount は同じ SELinux ラベルを参照する。 */
    write_text(work, "marked", "label");
    char label[128] = {0};
    CHECK(getxattr("/view/marked", "security.selinux", label, sizeof label - 1) > 0);
    CHECK(!strcmp(label, "system_u:object_r:private_t"));
    CHECK(openat(view, "marked", O_RDWR) < 0 && errno == EROFS);
    CHECK(!unlinkat(work, "marked", 0));

    const char *attribute = "user.workspace";
    CHECK(!setxattr("/work/allowed", attribute, "ok", 2, 0));
    char value[2];
    CHECK(getxattr("/view/allowed", attribute, value, sizeof value) == 2);
    CHECK(!memcmp(value, "ok", 2));
    CHECK(setxattr("/view/allowed", attribute, "x", 1, 0) < 0 && errno == EROFS);
    CHECK(removexattr("/view/allowed", attribute) < 0 && errno == EROFS);
    CHECK(!removexattr("/work/allowed", attribute));

    CHECK(openat(view, "allowed", O_RDWR) < 0 && errno == EROFS);
    CHECK(openat(view, "new", O_CREAT | O_WRONLY, 0600) < 0 && errno == EROFS);
    CHECK(unlinkat(view, "allowed", 0) < 0 && errno == EROFS);
    CHECK(renameat(view, "allowed", view, "other") < 0 && errno == EROFS);
    int fd = openat(view, "allowed", O_RDONLY);
    CHECK(fd >= 0);
    CHECK(mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED);
    CHECK(!close(fd));
    CHECK(!close(work) && !close(view));

    write_text(AT_FDCWD, "/tmp/local", "temporary");
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        check_text(AT_FDCWD, "/tmp/local", "temporary");
        absent(AT_FDCWD, "/hello");
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && status == 0);
    puts("Mount namespace operations passed");
    return 0;
}
