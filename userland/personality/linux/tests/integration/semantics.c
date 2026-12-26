#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/prctl.h>
#include <sys/select.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>
#include <time.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "Linux semantics failed at %d errno=%d\n", __LINE__, errno); \
    _exit(90); \
} } while (0)

static volatile sig_atomic_t phase;
static char alternate[32768];

static void nested(int sig, siginfo_t *info, void *context)
{
    char here;
    if (!context || info->si_signo != sig ||
        (uintptr_t)&here - (uintptr_t)alternate >= sizeof alternate) return;
    if (sig == SIGUSR1 && phase == 0) {
        phase = 1;
        raise(SIGUSR2);
        if (phase == 2) phase = 3;
    } else if (sig == SIGUSR2 && phase == 1) phase = 2;
}

static void signals(void)
{
    stack_t stack = {.ss_sp = alternate, .ss_size = sizeof alternate};
    CHECK(!sigaltstack(&stack, NULL));
    struct sigaction action = {.sa_sigaction = nested, .sa_flags = SA_ONSTACK | SA_SIGINFO | SA_RESTART};
    CHECK(!sigaction(SIGUSR1, &action, NULL) && !sigaction(SIGUSR2, &action, NULL));
    CHECK(!raise(SIGUSR1) && phase == 3);
    sigset_t mask, pending;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    CHECK(!sigprocmask(SIG_BLOCK, &mask, NULL));
    int fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    CHECK(fd >= 0 && !raise(SIGUSR1));
    CHECK(!sigpending(&pending) && sigismember(&pending, SIGUSR1));
    struct pollfd p = {fd, POLLIN, 0};
    CHECK(poll(&p, 1, 10) == 1 && p.revents == POLLIN);
    struct signalfd_siginfo event;
    CHECK(read(fd, &event, sizeof event) == sizeof event && event.ssi_signo == SIGUSR1);
    CHECK(event.ssi_pid == (unsigned)getpid());
    CHECK(!kill(getpid(), SIGUSR1));
    siginfo_t info;
    struct timespec zero = {0};
    CHECK(sigtimedwait(&mask, &info, &zero) == SIGUSR1 && info.si_pid == getpid());
    CHECK(sigtimedwait(&mask, &info, &zero) == -1 && errno == EAGAIN);
    CHECK(read(fd, &event, sizeof event) == -1 && errno == EAGAIN);
    CHECK(!close(fd) && !sigprocmask(SIG_UNBLOCK, &mask, NULL));
}

static void child_status(void)
{
    CHECK(!prctl(PR_SET_CHILD_SUBREAPER, 1));
    int enabled;
    CHECK(!prctl(PR_GET_CHILD_SUBREAPER, &enabled) && enabled);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        pid_t grandchild = fork();
        CHECK(grandchild >= 0);
        _exit(grandchild ? 17 : 18);
    }
    siginfo_t info;
    CHECK(!waitid(P_PID, child, &info, WEXITED | WNOWAIT));
    CHECK(info.si_pid == child && info.si_code == CLD_EXITED && info.si_status == 17);
    /* sudo と同じく __WALL を指定しても通常の子を観測・回収できる。 */
    CHECK(!waitid(P_PID, child, &info, WEXITED | WNOWAIT | __WALL));
    CHECK(info.si_pid == child && info.si_status == 17);
    int status;
    CHECK(waitpid(child, &status, __WALL) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 17);
    CHECK(wait(&status) > 0 && WEXITSTATUS(status) == 18);
    CHECK(wait(&status) == -1 && errno == ECHILD);
}

/* child_status で subreaper に設定された親が孫の終了原因を検査する。 */
static void parent_death(void)
{
    CHECK(prctl(PR_SET_PDEATHSIG, 65) == -1 && errno == EINVAL);
    CHECK(!prctl(PR_SET_PDEATHSIG, SIGUSR1));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        int sig = -1;
        CHECK(!prctl(PR_GET_PDEATHSIG, &sig) && sig == 0);
        int ready[2];
        CHECK(!pipe(ready));
        pid_t grandchild = fork();
        CHECK(grandchild >= 0);
        if (!grandchild) {
            CHECK(!close(ready[0]));
            CHECK(!prctl(PR_SET_PDEATHSIG, SIGKILL));
            CHECK(!prctl(PR_GET_PDEATHSIG, &sig) && sig == SIGKILL);
            CHECK(write(ready[1], "!", 1) == 1);
            sleep(3);
            _exit(100);
        }
        CHECK(!close(ready[1]));
        char c;
        CHECK(read(ready[0], &c, 1) == 1);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    CHECK(wait(&status) > 0 && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    CHECK(!prctl(PR_SET_PDEATHSIG, 0));
}

static void boot_clock(void)
{
    struct timespec now, resolution;
    CHECK(!clock_gettime(CLOCK_MONOTONIC_RAW, &now));
    CHECK(!clock_getres(CLOCK_MONOTONIC_RAW, &resolution));
    CHECK(!clock_gettime(CLOCK_BOOTTIME, &now));
    CHECK(!clock_getres(CLOCK_BOOTTIME, &resolution));
    CHECK(!clock_nanosleep(CLOCK_BOOTTIME, TIMER_ABSTIME, &now, NULL));
    int timer = timerfd_create(CLOCK_BOOTTIME, TFD_NONBLOCK);
    struct itimerspec arm = {.it_value = now};
    CHECK(timer >= 0 && !timerfd_settime(timer, TFD_TIMER_ABSTIME, &arm, NULL));
    struct pollfd p = {timer, POLLIN, 0};
    CHECK(poll(&p, 1, 500) == 1 && (p.revents & POLLIN));
    CHECK(!close(timer));
}

static void nested_epoll(void)
{
    CHECK(!syscall(SYS_personality, 0xffffffffUL));
    CHECK(!syscall(SYS_personality, 0));
    CHECK(syscall(SYS_personality, 1) == -1 && errno == EINVAL);
    int inner = epoll_create1(0), outer = epoll_create1(0);
    int fd = eventfd(0, EFD_NONBLOCK);
    CHECK(inner >= 0 && outer >= 0 && fd >= 0);
    struct epoll_event event = {.events = EPOLLIN, .data.fd = fd};
    CHECK(!epoll_ctl(inner, EPOLL_CTL_ADD, fd, &event));
    event.data.fd = inner;
    CHECK(!epoll_ctl(outer, EPOLL_CTL_ADD, inner, &event));
    CHECK(epoll_ctl(inner, EPOLL_CTL_ADD, outer, &event) == -1 && errno == ELOOP);
    struct timespec wait = {.tv_nsec = 1000000000};
    uint64_t mask = 0;
    CHECK(syscall(SYS_epoll_pwait2, outer, &event, 1, &wait, NULL, 8) == -1 && errno == EINVAL);
    wait.tv_nsec = 0;
    CHECK(syscall(SYS_epoll_pwait2, outer, &event, 1, &wait, &mask, 4) == -1 && errno == EINVAL);
    CHECK(!syscall(SYS_epoll_pwait2, outer, &event, 1, &wait, &mask, 8));
    CHECK(!epoll_wait(outer, &event, 1, 0));
    pid_t child = fork();
    CHECK(child >= 0);
    uint64_t n = 1;
    if (!child) {
        usleep(20000);
        _exit(write(fd, &n, sizeof n) == sizeof n ? 0 : 1);
    }
    wait.tv_sec = 1;
    CHECK(syscall(SYS_epoll_pwait2, outer, &event, 1, &wait, &mask, 8) == 1 && event.data.fd == inner);
    CHECK(epoll_wait(outer, &event, 1, 1000) == 1 && event.data.fd == inner);
    CHECK(epoll_wait(inner, &event, 1, 0) == 1 && event.data.fd == fd);
    CHECK(read(fd, &n, sizeof n) == sizeof n && n == 1);
    CHECK(!epoll_wait(outer, &event, 1, 0));
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    CHECK(!close(inner) && !close(outer) && !close(fd));
}

static void descriptors(void)
{
    int fd = eventfd(2, EFD_NONBLOCK | EFD_SEMAPHORE | EFD_CLOEXEC);
    CHECK(fd >= 0);
    int duplicate = dup(fd);
    CHECK(duplicate >= 0 && !fcntl(duplicate, F_GETFD) && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    int set = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event e = {.events = EPOLLIN | EPOLLONESHOT, .data.u64 = 42}, got;
    CHECK(set >= 0 && !epoll_ctl(set, EPOLL_CTL_ADD, fd, &e));
    CHECK(epoll_wait(set, &got, 1, 100) == 1 && got.data.u64 == 42);
    CHECK(!epoll_wait(set, &got, 1, 0));
    CHECK(!epoll_ctl(set, EPOLL_CTL_MOD, fd, &e) && !close(fd));
    CHECK(epoll_wait(set, &got, 1, 100) == 1);
    uint64_t value;
    CHECK(read(duplicate, &value, 8) == 8 && value == 1);
    CHECK(read(duplicate, &value, 8) == 8 && value == 1);
    CHECK(read(duplicate, &value, 8) == -1 && errno == EAGAIN);
    CHECK(!close(duplicate));
    int timer = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    struct itimerspec arm = {.it_value.tv_nsec = 10000000};
    CHECK(timer >= 0 && !timerfd_settime(timer, 0, &arm, NULL));
    CHECK(!timerfd_gettime(timer, &arm));
    e.data.u64 = 73;
    CHECK(!epoll_ctl(set, EPOLL_CTL_ADD, timer, &e));
    CHECK(epoll_wait(set, &got, 1, 500) == 1 && got.data.u64 == 73);
    fd_set read_set;
    FD_ZERO(&read_set);
    FD_SET(timer, &read_set);
    struct timeval timeout = {0};
    CHECK(select(timer + 1, &read_set, NULL, NULL, &timeout) == 1 && FD_ISSET(timer, &read_set));
    CHECK(read(timer, &value, 8) == 8 && value == 1);
    CHECK(!close(timer) && !close(set));

    timer = timerfd_create(CLOCK_REALTIME, TFD_NONBLOCK | TFD_CLOEXEC);
    CHECK(timer >= 0);
    arm = (struct itimerspec){.it_value.tv_sec = INT64_MAX};
    int absolute = TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET;
    CHECK(!timerfd_settime(timer, absolute, &arm, NULL));
    CHECK(!timerfd_gettime(timer, &arm) && arm.it_value.tv_sec > 0);
    CHECK(read(timer, &value, 8) == -1 && errno == EAGAIN);
    CHECK(timerfd_settime(timer, 4, &arm, NULL) == -1 && errno == EINVAL);
    arm = (struct itimerspec){.it_value.tv_sec = 60};
    CHECK(!timerfd_settime(timer, TFD_TIMER_CANCEL_ON_SET, &arm, NULL));
    CHECK(!timerfd_gettime(timer, &arm) && arm.it_value.tv_sec > 0 && arm.it_value.tv_sec <= 60);
    CHECK(!close(timer));
}

/* カーネルの一括取得件数を超える登録と、fork 後に親が待っていない
 * 間に子が空から再び読み取り可能へ変えたケースを検査する。 */
static void edges(void)
{
    int fd[24], set = epoll_create1(0);
    CHECK(set >= 0);
    for (unsigned i = 0; i < 24; ++i) {
        fd[i] = eventfd(0, EFD_NONBLOCK);
        CHECK(fd[i] >= 0);
        struct epoll_event e = {.events = EPOLLIN | EPOLLET, .data.u64 = i};
        CHECK(!epoll_ctl(set, EPOLL_CTL_ADD, fd[i], &e));
    }
    struct epoll_event got;
    CHECK(!epoll_wait(set, &got, 1, 0));
    CHECK(!eventfd_write(fd[23], 1));
    CHECK(epoll_wait(set, &got, 1, 100) == 1 && got.data.u64 == 23);
    CHECK(!epoll_wait(set, &got, 1, 0));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        uint64_t value;
        CHECK(!eventfd_read(fd[23], &value) && value == 1);
        CHECK(!eventfd_write(fd[23], 2));
        CHECK(!fcntl(fd[0], F_SETFL, 0));
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && !status);
    CHECK(!(fcntl(fd[0], F_GETFL) & O_NONBLOCK));
    CHECK(epoll_wait(set, &got, 1, 100) == 1 && got.data.u64 == 23);
    CHECK(!close(set));
    for (unsigned i = 0; i < 24; ++i) CHECK(!close(fd[i]));
}

/* 切断と残っているデータは別々の条件。別名にはそれぞれのマスクと
 * データを返し、片方の登録を消しても他方の監視を維持する。 */
static void pipe_events(void)
{
    int pair[2];
    CHECK(!pipe(pair));
    int alias = dup(pair[0]);
    int set = epoll_create1(0);
    CHECK(alias >= 0 && set >= 0);
    struct epoll_event watch = {.events = EPOLLIN, .data.u64 = 11};
    CHECK(!epoll_ctl(set, EPOLL_CTL_ADD, pair[0], &watch));
    watch = (struct epoll_event){.events = EPOLLET, .data.u64 = 22};
    CHECK(!epoll_ctl(set, EPOLL_CTL_ADD, alias, &watch));
    CHECK(write(pair[1], "a", 1) == 1 && !close(pair[1]));
    struct epoll_event got[2];
    CHECK(epoll_wait(set, got, 2, 100) == 2);
    int first = got[0].data.u64 == 11 ? 0 : 1;
    CHECK(got[first].data.u64 == 11 && got[first].events == (EPOLLIN | EPOLLHUP));
    CHECK(got[1 - first].data.u64 == 22 && got[1 - first].events == EPOLLHUP);
    struct pollfd input = {alias, POLLIN, 0};
    CHECK(poll(&input, 1, 0) == 1 && input.revents == (POLLIN | POLLHUP));
    CHECK(!epoll_ctl(set, EPOLL_CTL_DEL, alias, NULL));
    char c;
    CHECK(read(alias, &c, 1) == 1 && c == 'a');
    CHECK(epoll_wait(set, got, 2, 0) == 1 && got[0].events == EPOLLHUP);
    CHECK(!close(alias) && !close(pair[0]));
    CHECK(!epoll_wait(set, got, 2, 0));

    CHECK(!pipe(pair));
    watch = (struct epoll_event){.events = EPOLLOUT, .data.u64 = 33};
    CHECK(!epoll_ctl(set, EPOLL_CTL_ADD, pair[1], &watch));
    CHECK(!close(pair[0]));
    CHECK(epoll_wait(set, got, 2, 100) == 1 && got[0].data.u64 == 33);
    CHECK(got[0].events == EPOLLERR);
    struct pollfd output = {pair[1], 0, 0};
    CHECK(poll(&output, 1, 100) == 1 && output.revents == POLLERR);
    CHECK(!close(set) && !close(pair[1]));
}

static void pipes(void)
{
    int pair[2];
    CHECK(!pipe2(pair, O_CLOEXEC));
    phase = 0;
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(pair[0]);
        usleep(10000);
        CHECK(!kill(getppid(), SIGUSR1));
        usleep(20000);
        CHECK(write(pair[1], "x", 1) == 1);
        _exit(0);
    }
    close(pair[1]);
    char c;
    CHECK(read(pair[0], &c, 1) == 1 && c == 'x' && phase == 3);
    struct pollfd end = {pair[0], POLLIN, 0};
    CHECK(poll(&end, 1, 500) == 1 && end.revents == POLLHUP);
    CHECK(!read(pair[0], &c, 1) && !close(pair[0]));
    int status;
    CHECK(waitpid(child, &status, 0) == child && !status);
    CHECK(!mkfifo("/channel", 0600));
    CHECK(open("/channel", O_WRONLY | O_NONBLOCK) == -1 && errno == ENXIO);
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        int fd = open("/channel", O_WRONLY);
        CHECK(fd >= 0 && write(fd, "y", 1) == 1);
        _exit(0);
    }
    int fd = open("/channel", O_RDONLY);
    CHECK(fd >= 0 && !unlink("/channel"));
    CHECK(read(fd, &c, 1) == 1 && c == 'y');
    CHECK(!read(fd, &c, 1) && !close(fd));
    CHECK(waitpid(child, &status, 0) == child && !status);
}

int main(int argc, char **argv)
{
    if (argc == 2) {
        CHECK(fcntl(atoi(argv[1]), F_GETFD) == -1 && errno == EBADF);
        return 21;
    }
    signals();
    child_status();
    parent_death();
    boot_clock();
    descriptors();
    nested_epoll();
    edges();
    pipe_events();
    pipes();
    int fd = eventfd(0, EFD_CLOEXEC);
    CHECK(fd >= 0);
    char arg[24];
    snprintf(arg, sizeof arg, "%d", fd);
    pid_t child = vfork();
    CHECK(child >= 0);
    if (!child) {
        execl("/bin/semantics", "semantics", arg, NULL);
        _exit(127);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WEXITSTATUS(status) == 21);
    CHECK(fcntl(fd, F_GETFD) == FD_CLOEXEC && !close(fd));
    puts("Linux process and descriptor semantics passed");
    return 0;
}
