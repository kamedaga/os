#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <termios.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { dprintf(2, "Job probe failed at %d (%d)\n", __LINE__, errno); return 1; } } while (0)

/* 同じPIDとPGIDを二つのSupervisorで使う。片方は停止と再開を、
 * もう片方はその間の前景グループと入力の独立性を検査する。 */
static int background(int sig)
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!setpgid(0, 0));
        CHECK(signal(sig, SIG_DFL) != SIG_ERR);
        char c;
        if (sig == SIGTTIN) read(0, &c, 1);
        else write(1, "unexpected output", 17);
        _exit(91);
    }
    int status;
    CHECK(waitpid(child, &status, WUNTRACED) == child);
    CHECK(WIFSTOPPED(status) && WSTOPSIG(status) == sig);
    CHECK(!kill(child, SIGKILL));
    CHECK(waitpid(child, &status, 0) == child && WTERMSIG(status) == SIGKILL);
    return 0;
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    /* A がこの名前を残した状態で B も同じ名前を作成する。 */
    CHECK(!mkfifo("/session-fifo", 0600));
    pid_t group = getpgrp();
    CHECK(getpid() == group && group == 2 && getpgid(0) == group);
    CHECK(getsid(0) == 1 && tcgetpgrp(0) == group && tcgetsid(0) == 1);
    CHECK(setsid() == -1 && errno == EPERM);
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        CHECK(getpgrp() == group && setsid() == getpid());
        CHECK(getsid(0) == getpid() && getpgrp() == getpid());
        CHECK(open("/dev/tty", O_RDWR) == -1 && errno == ENXIO);
        CHECK(tcsetpgrp(0, group) == -1 && errno == ENOTTY);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    CHECK(!background(SIGTTIN));
    struct termios original;
    CHECK(!tcgetattr(0, &original));
    struct termios settings = original;
    settings.c_lflag |= TOSTOP;
    CHECK(!tcsetattr(0, TCSANOW, &settings));
    CHECK(!background(SIGTTOU));
    CHECK(!tcsetattr(0, TCSANOW, &original));
    CHECK(tcsetpgrp(0, 9999) == -1 && errno == EPERM);
    dprintf(1, "foreground-%c=%d\n", argv[1][0], group);
    if (argv[1][0] == 'A') {
        /* ashは前景の移動前にコマンドを表示する。表示順に依存せず、
         * 実際のグループ変更を観測してから次のキーを受け取る。 */
        while (tcgetpgrp(0) == group) usleep(10000);
        dprintf(1, "background-A ready\n");
        while (tcgetpgrp(0) != group) usleep(10000);
        dprintf(1, "foreground-A restored\n");
        for (;;) __asm__ volatile("pause");
    }
    char line[16];
    CHECK(read(0, line, sizeof line) == 3 && line[0] == 'o' && line[1] == 'k');
    CHECK(tcgetpgrp(0) == group);
    dprintf(1, "foreground-B survived\n");
    return 0;
}
