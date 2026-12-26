#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <shadow.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <termios.h>
#include <unistd.h>

#define CHECK(expr) do {                                                        \
    if (!(expr)) {                                                              \
        dprintf(2, "Login check failed at line %d: %s (%d)\n",                  \
                __LINE__, #expr, errno);                                        \
        exit(1);                                                                \
    }                                                                           \
} while (0)

static void check_domain(const char *expected)
{
    char context[256] = {0};
    int fd = open("/proc/self/attr/current", O_RDONLY);
    CHECK(fd >= 0);
    CHECK(read(fd, context, sizeof context - 1) > 0);
    CHECK(!close(fd));
    CHECK(!strcmp(context, expected));
}

static void check_label(const char *path, const char *expected)
{
    char label[256] = {0};
    CHECK(getxattr(path, "security.selinux", label, sizeof label - 1) > 0);
    CHECK(!strcmp(label, expected));
}

/* pam_exec は開始時の再ラベル前と終了時の復元後に呼ぶ。終了時には
 * ログイン用の親に制御端末がないので、PAM が保存した slave 名で照合する。 */
static void check_session(void)
{
    const char *terminal = getenv("PAM_TTY");
    const char *user = getenv("PAM_USER");
    const char *event = getenv("PAM_TYPE");

    CHECK(terminal && !strcmp(terminal, "/dev/pts/0"));
    CHECK(user && event);
    CHECK(getuid() == 0);
    check_domain("system_u:system_r:login_t");
    check_label(terminal, "system_u:object_r:pty_t");
    dprintf(1, "PAM %s %s %s\n", event, user, terminal);
}

static void check_account(void)
{
    struct passwd *pw = getpwnam("guest");
    CHECK(pw && pw->pw_uid == 1000 && pw->pw_gid == 1000);
    CHECK(!strcmp(pw->pw_dir, "/home/guest"));
    CHECK(!strcmp(pw->pw_shell, "/bin/sh"));
    CHECK(!getpwnam("absent"));
    CHECK(!getspnam("guest"));

    struct group *audio = getgrnam("audio");
    CHECK(audio && audio->gr_gid == 29);
    gid_t groups[8];
    CHECK(getgroups(8, groups) == 3);
    CHECK(groups[0] == 29 && groups[1] == 44 && groups[2] == 1000);

    uid_t real, effective, saved;
    CHECK(!getresuid(&real, &effective, &saved));
    CHECK(real == 1000 && effective == 1000 && saved == 1000);
    gid_t gid, egid, sgid;
    CHECK(!getresgid(&gid, &egid, &sgid));
    CHECK(gid == 1000 && egid == 1000 && sgid == 1000);
    CHECK(setuid(0) < 0 && errno == EPERM);
    CHECK(setgroups(0, NULL) < 0 && errno == EPERM);
}

static void check_terminal(void)
{
    CHECK(getsid(0) > 1);
    CHECK(tcgetsid(0) == getsid(0));
    CHECK(tcgetpgrp(0) == getpgrp());
    const char *name = ttyname(0);
    CHECK(name && !strcmp(name, "/dev/pts/0"));
    check_label("/dev/pts/0", "system_u:object_r:guest_pty_t");

    struct stat st;
    CHECK(!fstat(0, &st));
    CHECK(st.st_uid == 1000 && st.st_gid == 5);
    CHECK((st.st_mode & 0777) == 0600);
    CHECK(fchown(0, 0, 0) < 0 && errno == EPERM);

    /* 新しい SID を作っても、別のセッションの制御端末を奪えない。 */
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(setsid() == getpid());
        CHECK(ioctl(0, TIOCSCTTY, 1) < 0 && errno == EPERM);
        CHECK(open("/dev/tty", O_RDWR) < 0 && errno == ENXIO);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(tcgetsid(0) == getsid(0));
}

/* PTY と診断出力が混じっても判定できるよう、起動先で直接照合する。 */
static void check_limits(int restricted)
{
    char status[4096] = {0};
    FILE *input = fopen("/proc/self/status", "r");
    CHECK(input);
    CHECK(fread(status, 1, sizeof status - 1, input) > 0);
    CHECK(!ferror(input));
    CHECK(!fclose(input));

    CHECK(strstr(status, "CapInh:\t0000000000000000\n"));
    CHECK(strstr(status, "CapPrm:\t0000000000000000\n"));
    CHECK(strstr(status, "CapEff:\t0000000000000000\n"));
    CHECK(strstr(status, "CapBnd:\t00000000002000c9\n"));
    CHECK(strstr(status, "CapAmb:\t0000000000000000\n"));
    CHECK(strstr(status, restricted ? "NoNewPrivs:\t1\n" : "NoNewPrivs:\t0\n"));
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "session")) {
        check_session();
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "limits")) {
        CHECK(!strcmp(argv[2], "0") || !strcmp(argv[2], "1"));
        check_limits(argv[2][0] == '1');
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "no-new-privs")) {
        CHECK(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
        execv("/bin/capsule", argv + 2);
        perror("execv capsule");
        return 1;
    }

    check_domain("system_u:system_r:workload_t");
    check_account();
    check_terminal();
    puts("Linux login credentials and terminal passed");
    return 0;
}
