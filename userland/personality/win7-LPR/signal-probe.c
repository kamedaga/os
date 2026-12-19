#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

static unsigned char alternate[32768];
static volatile sig_atomic_t deliveries, bad_delivery, change_result;
static pid_t self, uid;

static void inspect(int sig, siginfo_t *info, void *opaque)
{
    char local;
    uintptr_t address = (uintptr_t)&local;
    sigset_t current;
    if (sig != SIGUSR1 || info->si_signo != sig || info->si_pid != self || info->si_uid != (uid_t)uid ||
        sigprocmask(SIG_SETMASK, NULL, &current) ||
        !sigismember(&current, SIGUSR1) || !sigismember(&current, SIGUSR2) ||
        address < (uintptr_t)alternate || address - (uintptr_t)alternate >= sizeof(alternate))
        bad_delivery = 1;
    if (change_result) ((ucontext_t *)opaque)->uc_mcontext.gregs[REG_RAX] = 123;
    ++deliveries;
}

static unsigned worker_ready, worker_signal;

static void worker_handler(int sig)
{
    if (sig == SIGUSR2) __atomic_store_n(&worker_signal, 1, __ATOMIC_RELEASE);
}

static void *worker(void *unused)
{
    (void)unused;
    struct timespec start, now;
    if (clock_gettime(CLOCK_MONOTONIC, &start)) return (void *)1;
    __atomic_store_n(&worker_ready, 1, __ATOMIC_RELEASE);
    do {
        if (__atomic_load_n(&worker_signal, __ATOMIC_ACQUIRE)) return NULL;
        if (clock_gettime(CLOCK_MONOTONIC, &now)) return (void *)1;
    } while ((now.tv_sec - start.tv_sec) * 1000000000LL + now.tv_nsec - start.tv_nsec < 2000000000LL);
    return (void *)1;
}

static int run(void)
{
    self = getpid();
    uid = getuid();
    stack_t stack = {.ss_sp = alternate, .ss_size = sizeof(alternate)};
    if (sigaltstack(&stack, NULL)) return 1;
    struct sigaction action = {.sa_sigaction = inspect, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART};
    sigemptyset(&action.sa_mask);
    sigaddset(&action.sa_mask, SIGUSR2);
    if (sigaction(SIGUSR1, &action, NULL)) return 2;
    sigset_t selected, pending;
    sigemptyset(&selected);
    sigaddset(&selected, SIGUSR1);
    sigaddset(&selected, SIGKILL);
    if (sigprocmask(SIG_BLOCK, &selected, NULL) ||
        sigprocmask(SIG_SETMASK, NULL, &pending) || sigismember(&pending, SIGKILL)) return 3;
    if (kill(self, SIGUSR1) || kill(self, SIGUSR1) || deliveries ||
        sigpending(&pending) || !sigismember(&pending, SIGUSR1)) return 4;
    if (sigprocmask(SIG_UNBLOCK, &selected, NULL) || deliveries != 1 || bad_delivery ||
        sigpending(&pending) || sigismember(&pending, SIGUSR1)) return 5;

    change_result = 1;
    if (syscall(SYS_tgkill, self, syscall(SYS_gettid), SIGUSR1) != 123 ||
        deliveries != 2 || bad_delivery) return 6;

    action = (struct sigaction){.sa_handler = worker_handler};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR2, &action, NULL)) return 7;
    pthread_t thread;
    if (pthread_create(&thread, NULL, worker, NULL)) return 8;
    while (!__atomic_load_n(&worker_ready, __ATOMIC_ACQUIRE)) {}
    void *failure;
    if (pthread_kill(thread, SIGUSR2) != 0 || pthread_join(thread, &failure) || failure) return 9;

    change_result = 0;
    sigset_t suspended;
    sigemptyset(&suspended);
    if (sigprocmask(SIG_BLOCK, &selected, NULL) || kill(self, SIGUSR1) || deliveries != 2) return 10;
    if (sigsuspend(&suspended) != -1 || errno != EINTR || deliveries != 3 || bad_delivery ||
        sigprocmask(SIG_SETMASK, NULL, &pending) || !sigismember(&pending, SIGUSR1)) return 11;
    if (sigprocmask(SIG_UNBLOCK, &selected, NULL)) return 12;

    action = (struct sigaction){.sa_handler = SIG_IGN};
    if (sigaction(SIGUSR1, &action, NULL) || kill(self, SIGUSR1) || deliveries != 3) return 13;
    if (sigaction(SIGKILL, &action, NULL) != -1 || errno != EINVAL) return 14;
    return 0;
}

int main(void)
{
    int rc = run();
    printf("signal delivery, mask, altstack, sigsuspend, sigreturn: %d\n", rc);
    return rc;
}
