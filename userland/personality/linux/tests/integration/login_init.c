/* SPDX-License-Identifier: MIT */
/* login は wait(-1) でシェルの終了を待つ。バックグラウンド処理が
 * 孤児になっても login が先に回収しないよう、PID 1 が引き取る。 */
#include <errno.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <unistd.h>

int main(void)
{
    pid_t login = fork();
    if (login < 0) return 1;
    if (!login) {
        if (setsid() < 0 || ioctl(0, TIOCSCTTY, 1) < 0) _exit(126);
        execl("/bin/login", "login", (char *)0);
        _exit(127);
    }
    for (;;) {
        int status;
        pid_t child = wait(&status);
        if (child < 0 && errno == EINTR) continue;
        if (child < 0) return 1;
        if (child == login)
            return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }
}
