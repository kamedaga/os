#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

static volatile pid_t child_pid;
static volatile unsigned child_completed;
static char child_id[16];
static volatile sig_atomic_t wait_gate, wait_expected, wait_handled, wait_notify_child;

static void catch_wait_signal(int sig, siginfo_t *info, void *context)
{
    (void)sig;
    if (sig == SIGCHLD && info->si_pid != wait_notify_child) return;
    ucontext_t *state = context;
    wait_handled = state->uc_mcontext.gregs[REG_RAX] == wait_expected &&
                   eventfd_write(wait_gate, 1) == 0 ? 1 : -1;
}

struct wait_sender {
    pthread_t target;
    int process_directed;
    int notify_fd;
};

static void *send_wait_signal(void *data)
{
    const struct wait_sender *sender = data;
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR1);
    if (pthread_sigmask(SIG_BLOCK, &blocked, NULL) || poll(NULL, 0, 100)) return (void *)1;
    int result;
    if (sender->notify_fd >= 0) result = eventfd_write(sender->notify_fd, 1);
    else if (sender->process_directed) result = kill(getpid(), SIGUSR1);
    else result = pthread_kill(sender->target, SIGUSR1);
    return (void *)(uintptr_t)(result != 0);
}

static pid_t child_waiting_for_event(int gate)
{
    char gate_text[16];
    snprintf(gate_text, sizeof(gate_text), "%d", gate);
    char *args[] = {"next", "wait-child", gate_text, NULL};
    pid_t child = vfork();
    if (!child) {
        execve("/next.elf", args, NULL);
        _exit(43);
    }
    return child;
}

static int wait_interrupted(int signal, int restart)
{
    int gate = eventfd(0, 0), notify_fd = -1;
    if (gate < 0) return 1;
    pid_t child = child_waiting_for_event(gate), other_child = 0;
    if (child < 0) return 2;
    if (signal == SIGCHLD) {
        notify_fd = eventfd(0, 0);
        if (notify_fd < 0) return 1;
        other_child = child_waiting_for_event(notify_fd);
        if (other_child < 0) return 2;
    }

    wait_gate = gate;
    wait_expected = restart ? SYS_wait4 : -EINTR;
    wait_handled = 0;
    wait_notify_child = other_child;
    struct sigaction action = {
        .sa_sigaction = catch_wait_signal, .sa_flags = SA_SIGINFO | (restart ? SA_RESTART : 0),
    };
    sigemptyset(&action.sa_mask);
    struct sigaction previous;
    if (sigaction(signal, &action, &previous)) return 3;
    struct wait_sender sender = {
        .target = pthread_self(), .process_directed = restart, .notify_fd = notify_fd,
    };
    pthread_t thread;
    if (pthread_create(&thread, NULL, send_wait_signal, &sender)) return 4;
    int status = -1;
    pid_t result = wait4(child, &status, 0, NULL);
    int wait_error = errno;
    void *failure;
    if (pthread_join(thread, &failure) || failure || wait_handled != 1) return 5;
    if (!restart) {
        if (result != -1 || wait_error != EINTR || status != -1) return 6;
        result = wait4(child, &status, 0, NULL);
    }
    close(gate);
    if (result != child || !WIFEXITED(status) || WEXITSTATUS(status) != 42) return 7;
    if (sigaction(signal, &previous, NULL)) return 8;
    if (other_child) {
        close(notify_fd);
        if (wait4(other_child, &status, 0, NULL) != other_child ||
            !WIFEXITED(status) || WEXITSTATUS(status) != 42) return 9;
    }
    return 0;
}

static pid_t signal_target;
static volatile sig_atomic_t expected_sender, remote_handled;
static volatile sig_atomic_t console_interrupted;

static void catch_console_interrupt(int sig)
{
    console_interrupted = sig == SIGINT;
}

static void catch_remote_signal(int sig, siginfo_t *info, void *opaque)
{
    ucontext_t *context = opaque;
    remote_handled = info->si_pid == expected_sender && info->si_uid == getuid() &&
                     info->si_code == SI_USER && (sig != SIGUSR2 ||
                         context->uc_mcontext.gregs[REG_RAX] == -EINTR) ? 1 : -1;
}

static void *signal_vfork_child(void *unused)
{
    (void)unused;
    for (unsigned i = 0; i < 100; ++i) {
        pid_t target = __atomic_load_n(&signal_target, __ATOMIC_ACQUIRE);
        if (target) return (void *)(uintptr_t)(setpgid(target, 0) || kill(target, 0) ||
                                               kill(target, SIGUSR1));
        if (poll(NULL, 0, 20)) break;
    }
    return (void *)1;
}

static int cross_process_signals(void)
{
    sigset_t blocked, previous;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR1);
    struct sigaction action = {.sa_sigaction = catch_remote_signal, .sa_flags = SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    if (sigprocmask(SIG_BLOCK, &blocked, &previous) || sigaction(SIGUSR2, &action, NULL)) return 1;
    pthread_t sender;
    if (pthread_create(&sender, NULL, signal_vfork_child, NULL)) return 2;
    char *args[] = {"next", "signal-child", NULL};
    pid_t child = vfork();
    if (!child) {
        __atomic_store_n(&signal_target, getpid(), __ATOMIC_RELEASE);
        for (unsigned i = 0; i < 100; ++i) {
            sigset_t pending;
            if (sigpending(&pending) || poll(NULL, 0, 20)) _exit(46);
            if (sigismember(&pending, SIGUSR1)) {
                execve("/next.elf", args, NULL);
                _exit(47);
            }
        }
        _exit(48);
    }
    void *failure;
    if (child < 0 || pthread_join(sender, &failure) || failure) return 3;
    if (getpgid(child) != child || setpgid(child, getpgrp()) != -1 || errno != EACCES) return 8;
    expected_sender = child;
    remote_handled = 0;
    int status = -1;
    if (wait4(child, &status, 0, NULL) != -1 || errno != EINTR || remote_handled != 1) {
        printf("remote wait status %#x, handler %d\n", status, remote_handled);
        return 4;
    }
    if (kill(-child, SIGTERM) || wait4(-child, &status, 0, NULL) != child ||
        !WIFSIGNALED(status) || WTERMSIG(status) != SIGTERM) return 5;
    if (kill(child, 0) != -1 || errno != ESRCH) return 6;
    if (sigprocmask(SIG_SETMASK, &previous, NULL) || signal(SIGUSR2, SIG_DFL) == SIG_ERR) return 7;
    return 0;
}

static pid_t start_group_member(pid_t group)
{
    char group_text[16];
    snprintf(group_text, sizeof(group_text), "%d", group);
    char *args[] = {"next", "group-child", group_text, NULL};
    pid_t child = vfork();
    if (!child) {
        if (setpgid(0, group)) _exit(53);
        execve("/next.elf", args, NULL);
        _exit(54);
    }
    return child;
}

static int process_groups(void)
{
    pid_t pid = getpid(), group = getpgrp(), session = getsid(0);
    if (group != pid || session != pid || setsid() != -1 || errno != EPERM ||
        kill(0, 0) || kill(-1, 0) != -1 || errno != ESRCH) return 1;
    pid_t leader = start_group_member(0);
    if (leader < 0 || getpgid(leader) != leader || getsid(leader) != session) return 2;
    pid_t member = start_group_member(leader);
    if (member < 0 || getpgid(member) != leader || getsid(member) != session) return 3;
    int status;
    int tty = isatty(STDIN_FILENO) ? open("/dev/tty", O_RDWR | O_CLOEXEC) : -1;
    if (isatty(STDIN_FILENO) && (tty < 0 || tcgetpgrp(tty) != group ||
        signal(SIGTTOU, SIG_IGN) == SIG_ERR || tcsetpgrp(tty, leader) || tcgetpgrp(tty) != leader ||
        tcsetpgrp(tty, group) || signal(SIGTTOU, SIG_DFL) == SIG_ERR || close(tty))) return 9;
    if (wait4(0, &status, WNOHANG, NULL) != -1 || errno != ECHILD ||
        kill(-1, 0) || kill(-leader, SIGSTOP)) return 4;
    pid_t stopped = wait4(-leader, &status, WUNTRACED, NULL);
    if ((stopped != leader && stopped != member) || !WIFSTOPPED(status) ||
        WSTOPSIG(status) != SIGSTOP) return 10;
    pid_t other = stopped == leader ? member : leader;
    if (wait4(-leader, &status, WUNTRACED, NULL) != other || !WIFSTOPPED(status) ||
        WSTOPSIG(status) != SIGSTOP || wait4(-leader, &status, WNOHANG | WUNTRACED, NULL) != 0) return 11;
    if (kill(-leader, SIGCONT)) return 12;
    pid_t continued = wait4(-leader, &status, WCONTINUED, NULL);
    if ((continued != leader && continued != member) || !WIFCONTINUED(status) ||
        wait4(-leader, &status, WCONTINUED, NULL) != (continued == leader ? member : leader) ||
        !WIFCONTINUED(status) || kill(-leader, SIGTERM)) return 13;
    pid_t first = wait4(-leader, &status, 0, NULL);
    if ((first != leader && first != member) || !WIFSIGNALED(status) ||
        WTERMSIG(status) != SIGTERM) return 5;
    pid_t second = wait4(-leader, &status, 0, NULL);
    if (second != (first == leader ? member : leader) || !WIFSIGNALED(status) ||
        WTERMSIG(status) != SIGTERM) return 6;
    if (kill(-leader, 0) != -1 || errno != ESRCH) return 7;

    pid_t child = vfork();
    if (!child) {
        pid_t self = getpid();
        if (setsid() != self || getpgrp() != self || getsid(0) != self ||
            setpgid(0, group) != -1 || errno != EPERM) _exit(55);
        _exit(56);
    }
    if (child < 0 || getsid(child) != child || wait4(-child, &status, 0, NULL) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 56) return 8;
    return 0;
}

static int wait_for_async_state(pid_t pid, int *status, int options)
{
    for (unsigned i = 0; i < 200; ++i) {
        pid_t result = wait4(pid, status, options | WNOHANG, NULL);
        if (result == pid) return 0;
        if (result < 0 || poll(NULL, 0, 20)) return 1;
    }
    return 1;
}

static int signal_native_cpu_loop(void)
{
    int ready = eventfd(0, 0);
    if (ready < 0) return 1;
    char number[16];
    snprintf(number, sizeof(number), "%d", ready);
    char *args[] = {"next", "spin-signals", number, NULL};
    pid_t child = vfork();
    if (!child) {
        execve("/next.elf", args, NULL);
        _exit(1);
    }
    struct pollfd marker = {.fd = ready, .events = POLLIN};
    int status, result = 0;
    if (child < 0 || poll(&marker, 1, 5000) != 1 || !(marker.revents & POLLIN) ||
        poll(NULL, 0, 100)) result = 2;
    else if (kill(child, SIGSTOP) || wait_for_async_state(child, &status, WUNTRACED) ||
             !WIFSTOPPED(status) || WSTOPSIG(status) != SIGSTOP) result = 3;
    else if (kill(child, SIGCONT) || wait_for_async_state(child, &status, WCONTINUED) ||
             !WIFCONTINUED(status)) result = 4;
    else if (kill(child, SIGUSR1) || wait_for_async_state(child, &status, 0) ||
             !WIFEXITED(status) || WEXITSTATUS(status) != 62) result = 5;
    if (child > 0 && result) {
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
    }
    close(ready);
    return result;
}

static int wait_on_shared_word(uint32_t *word, uint32_t bitset)
{
    struct timespec end;
    if (clock_gettime(CLOCK_MONOTONIC, &end)) return 1;
    end.tv_sec += 4;
    return syscall(SYS_futex, word, FUTEX_WAIT_BITSET, 0, &end, NULL, bitset) != 0;
}

static int shared_futex_probe(void)
{
    uint32_t *anonymous = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    int file = open("/futex-shared", O_RDWR | O_CREAT | O_EXCL, 0600);
    int ready = eventfd(0, EFD_SEMAPHORE);
    if (anonymous == MAP_FAILED || file < 0 || ready < 0 || ftruncate(file, 4096)) return 1;
    uint32_t *mapped = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
    if (mapped == MAP_FAILED) return 2;
    pid_t child = fork();
    if (!child) {
        uint32_t *alias = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
        if (alias == MAP_FAILED || alias == mapped || munmap(mapped, 4096)) _exit(70);
        if (eventfd_write(ready, 1) || wait_on_shared_word(anonymous, 4)) _exit(71);
        if (eventfd_write(ready, 1) || wait_on_shared_word(alias, 8)) _exit(72);
        _exit(73);
    }
    int result = 0;
    int status;
    struct pollfd marker = {.fd = ready, .events = POLLIN};
    eventfd_t value;
    if (child < 0 || poll(&marker, 1, 3000) != 1 || eventfd_read(ready, &value)) result = 3;
    if (!result && syscall(SYS_futex, anonymous, FUTEX_WAKE_PRIVATE, 1) != 0) result = 4;
    for (unsigned i = 0; !result; ++i) {
        long woke = syscall(SYS_futex, anonymous, FUTEX_WAKE_BITSET, 1, 0, NULL, 4);
        if (woke == 1) break;
        if (woke < 0 || i == 100 || poll(NULL, 0, 10)) result = 5;
    }
    if (!result && (poll(&marker, 1, 3000) != 1 || eventfd_read(ready, &value))) result = 6;
    for (unsigned i = 0; !result; ++i) {
        long moved = syscall(SYS_futex, mapped, FUTEX_CMP_REQUEUE, 0, 1, mapped + 1, 0);
        if (moved == 1) break;
        if (moved < 0 || i == 100 || poll(NULL, 0, 10)) result = 7;
    }
    if (!result && (syscall(SYS_futex, mapped + 1, FUTEX_WAKE_BITSET, 1, 0, NULL, 4) != 0 ||
                    syscall(SYS_futex, mapped + 1, FUTEX_WAKE_BITSET, 1, 0, NULL, 8) != 1)) result = 8;
    if (!result && (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 73))
        result = 9;
    if (result && child > 0 && !kill(child, SIGKILL)) waitpid(child, NULL, 0);
    close(ready);
    close(file);
    munmap(mapped, 4096);
    munmap(anonymous, 4096);
    return result;
}

static int clone_tid_probe(void)
{
    int gate = eventfd(0, 0);
    uint32_t parent_tid = 0, child_tid = 0;
    if (gate < 0) return 1;
    unsigned long flags = SIGCHLD | CLONE_PARENT_SETTID | CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID;
    pid_t child = syscall(SYS_clone, flags, 0, &parent_tid, &child_tid, 0);
    if (!child) {
        eventfd_t value;
        _exit(child_tid == getpid() && eventfd_read(gate, &value) == 0 ? 65 : 66);
    }
    int status;
    if (child < 0 || parent_tid != (uint32_t)child || child_tid != 0 ||
        eventfd_write(gate, 1) || waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 65) return 2;
    close(gate);

    long result = SYS_clone;
    register uintptr_t fourth __asm__("r10") = 0;
    register uintptr_t fifth __asm__("r8") = 0;
    __asm__ volatile ("syscall" : "+a"(result)
                       : "D"((long)(SIGCHLD | CLONE_VM | CLONE_VFORK)), "S"(0ul),
                         "d"(0ul), "r"(fourth), "r"(fifth)
                       : "rcx", "r11", "memory");
    if (!result) {
        __asm__ volatile ("syscall" : : "a"((long)SYS_exit), "D"(67ul) : "rcx", "r11", "memory");
        __builtin_unreachable();
    }
    return result > 0 && waitpid((pid_t)result, &status, 0) == result &&
           WIFEXITED(status) && WEXITSTATUS(status) == 67 ? 0 : 3;
}

struct child_owner {
    int created, owner_gate, child_gate;
    pid_t child;
};

static void *create_owned_child(void *opaque)
{
    struct child_owner *owner = opaque;
    pid_t child = fork();
    if (!child) {
        eventfd_t value;
        _exit(eventfd_read(owner->child_gate, &value) == 0 ? 68 : 69);
    }
    __atomic_store_n(&owner->child, child, __ATOMIC_RELEASE);
    eventfd_t value;
    return (void *)(uintptr_t)(eventfd_write(owner->created, 1) || eventfd_read(owner->owner_gate, &value));
}

static int wait_owner_probe(void)
{
    enum { WNOTHREAD = 0x20000000, WALL = 0x40000000 };
    struct child_owner owner = {
        .created = eventfd(0, 0), .owner_gate = eventfd(0, 0), .child_gate = eventfd(0, 0),
    };
    if (owner.created < 0 || owner.owner_gate < 0 || owner.child_gate < 0) return 1;
    pthread_t thread;
    if (pthread_create(&thread, NULL, create_owned_child, &owner)) return 2;
    eventfd_t value;
    if (eventfd_read(owner.created, &value)) return 3;
    pid_t child = __atomic_load_n(&owner.child, __ATOMIC_ACQUIRE);
    int status;
    bool visible = child > 0 && wait4(child, &status, WNOHANG | WNOTHREAD, NULL) == -1 &&
                   errno == ECHILD && wait4(child, &status, WNOHANG | WALL, NULL) == 0;
    void *error;
    if (eventfd_write(owner.owner_gate, 1) || pthread_join(thread, &error) || error) return 4;
    bool reparented = child > 0 && wait4(child, &status, WNOHANG | WNOTHREAD, NULL) == 0;
    if (eventfd_write(owner.child_gate, 1)) return 5;
    bool reaped = child > 0 && wait4(child, &status, WNOTHREAD, NULL) == child &&
                  WIFEXITED(status) && WEXITSTATUS(status) == 68;
    close(owner.created);
    close(owner.owner_gate);
    close(owner.child_gate);
    return visible && reparented && reaped ? 0 : 6;
}

static int futex_stop_deadline(void)
{
    int ready = eventfd(0, 0);
    if (ready < 0) return 1;
    char number[16];
    snprintf(number, sizeof(number), "%d", ready);
    char *args[] = {"next", "futex-stop", number, NULL};
    pid_t child = vfork();
    if (!child) {
        execve("/next.elf", args, NULL);
        _exit(1);
    }
    struct pollfd marker = {.fd = ready, .events = POLLIN};
    int status, result = 0;
    if (child < 0 || poll(&marker, 1, 5000) != 1 || poll(NULL, 0, 150)) result = 2;
    else if (kill(child, SIGSTOP) || wait_for_async_state(child, &status, WUNTRACED) ||
             !WIFSTOPPED(status) || poll(NULL, 0, 850)) result = 3;
    else {
        struct timespec start, end;
        if (clock_gettime(CLOCK_MONOTONIC, &start) || kill(child, SIGCONT) ||
            wait_for_async_state(child, &status, 0) || !WIFEXITED(status) || WEXITSTATUS(status) != 64 ||
            clock_gettime(CLOCK_MONOTONIC, &end) ||
            (end.tv_sec - start.tv_sec) * 1000 + (end.tv_nsec - start.tv_nsec) / 1000000 >= 400)
            result = 4;
    }
    if (child > 0 && result && kill(child, SIGKILL) == 0) waitpid(child, NULL, 0);
    close(ready);
    return result;
}

static int kill_native_cpu_loop(void)
{
    int ready = eventfd(0, 0);
    if (ready < 0) return 1;
    char number[16];
    snprintf(number, sizeof(number), "%d", ready);
    char *args[] = {"next", "spin", number, NULL};
    pid_t child = vfork();
    if (!child) {
        execve("/next.elf", args, NULL);
        _exit(1);
    }
    struct pollfd marker = {.fd = ready, .events = POLLIN};
    if (child < 0 || poll(&marker, 1, 5000) != 1 || !(marker.revents & POLLIN) ||
        close(ready) || poll(NULL, 0, 150)) return 2;
    struct timespec start, end;
    int status;
    if (clock_gettime(CLOCK_MONOTONIC, &start) || kill(child, SIGKILL) ||
        wait4(child, &status, 0, NULL) != child || !WIFSIGNALED(status) ||
        WTERMSIG(status) != SIGKILL || clock_gettime(CLOCK_MONOTONIC, &end)) return 3;
    int64_t elapsed = (end.tv_sec - start.tv_sec) * INT64_C(1000000000) + end.tv_nsec - start.tv_nsec;
    return elapsed > INT64_C(2000000000) ? 4 : 0;
}

static uint64_t read_tsc(void)
{
    unsigned low, high;
    __asm__ volatile("rdtsc" : "=a"(low), "=d"(high));
    return (uint64_t)high << 32 | low;
}

static _Noreturn void exec_child(pid_t parent, char *parent_text, char *gate, char *reply,
                                 char *socket, char *file)
{
    pid_t id = getpid();
    if (id == parent || getppid() != parent || setpgid(0, 0)) _exit(23);
    unsigned number = id;
    unsigned count = 0;
    do {
        child_id[count++] = '0' + number % 10;
        number /= 10;
    } while (number);
    for (unsigned i = 0; i < count / 2; ++i) {
        char tmp = child_id[i];
        child_id[i] = child_id[count - 1 - i];
        child_id[count - 1 - i] = tmp;
    }
    child_id[count] = 0;
    char *argv[] = {"next", "first", child_id, parent_text, gate, reply, socket, file, NULL};
    execve("/next.elf", argv, NULL);
    _exit(24);
}

static _Noreturn void child_body(pid_t parent, int fd, int alias, int status)
{
    child_pid = getpid();
    if (child_pid == parent || getppid() != parent || syscall(SYS_gettid) != child_pid) _exit(20);
    if (signal(SIGUSR2, SIG_IGN) == SIG_ERR || close(fd) || fcntl(alias, F_SETFL, O_NONBLOCK))
        _exit(21);
    uint64_t counter = 1;
    if (write(alias, &counter, sizeof(counter)) != sizeof(counter)) _exit(22);
    ++child_completed;
    _exit(status);
}

static int resident_ready, resident_gate;
static pid_t resident_pid;

static void *start_resident(void *unused)
{
    (void)unused;
    pid_t child = vfork();
    if (!child) {
        struct pollfd gate = {.fd = resident_gate, .events = POLLIN};
        __atomic_store_n(&resident_pid, getpid(), __ATOMIC_RELEASE);
        if (eventfd_write(resident_ready, 1) || poll(&gate, 1, 12000) != 1) _exit(74);
        _exit(75);
    }
    return (void *)(uintptr_t)(child < 0);
}

static void *replace_from_thread(void *args)
{
    execve("/next.elf", args, NULL);
    return (void *)(uintptr_t)errno;
}

static int run(void)
{
    int fd = eventfd(0, 0), alias = dup(fd);
    if (fd < 0 || alias < 0) return 1;
    pid_t parent = getpid();
    pid_t first = vfork();
    if (!first) child_body(parent, fd, alias, 37);
    if (first < 0 || first != child_pid || child_completed != 1 || getpid() != parent) return 2;
    pid_t second = vfork();
    if (!second) child_body(parent, fd, alias, 38);
    if (second < 0 || second == first || second != child_pid || child_completed != 2) return 3;
    uint64_t count;
    struct sigaction action;
    if (!(fcntl(fd, F_GETFL) & O_NONBLOCK) || read(fd, &count, sizeof(count)) != sizeof(count) ||
        count != 2 || sigaction(SIGUSR2, NULL, &action) || action.sa_handler != SIG_DFL) return 4;
    int status;
    struct rusage usage;
    if (wait4(first, &status, 0, &usage) != first || !WIFEXITED(status) || WEXITSTATUS(status) != 37)
        return 5;
    if (wait4(-1, &status, WNOHANG, NULL) != second || !WIFEXITED(status) || WEXITSTATUS(status) != 38)
        return 6;
    if (wait4(first, &status, 0, NULL) != -1 || errno != ECHILD ||
        wait4(-1, NULL, WNOHANG, NULL) != -1 || errno != ECHILD) return 7;
    int *bad_status = (void *)1;
    if (syscall(SYS_wait4, -1, bad_status, WNOHANG, NULL) != -1 || errno != ECHILD) return 22;
    pid_t bad_copy = vfork();
    if (!bad_copy) _exit(45);
    if (bad_copy < 0 || kill(bad_copy, 0) ||
        syscall(SYS_wait4, bad_copy, bad_status, 0, NULL) != -1 || errno != EFAULT ||
        wait4(bad_copy, &status, 0, NULL) != -1 || errno != ECHILD) return 23;
    close(fd);
    close(alias);

    if (chmod("/next.elf", 0700)) return 8;
    int remote = cross_process_signals();
    printf("cross-process kill and wait4: %d\n", remote);
    if (remote) return 25;
    int groups = process_groups();
    printf("process groups and sessions: %d\n", groups);
    if (groups) return 26;
    int killed = kill_native_cpu_loop();
    printf("SIGKILL during native guest CPU loop: %d\n", killed);
    if (killed) return 45;
    int async = signal_native_cpu_loop();
    printf("SIGSTOP, SIGCONT and SIGUSR1 during a guest CPU loop: %d\n", async);
    if (async) return 46;
    int futex = futex_stop_deadline();
    printf("timed futex keeps its deadline across SIGSTOP and SIGCONT: %d\n", futex);
    if (futex) return 47;
    int shared_futex = shared_futex_probe();
    printf("shared futex at different addresses, wake bitset and requeue: %d\n", shared_futex);
    if (shared_futex) return 48;
    int clone_tids = clone_tid_probe(), ownership = wait_owner_probe();
    printf("clone fork/vfork TIDs: %d, wait4 thread ownership: %d\n", clone_tids, ownership);
    if (clone_tids || ownership) return 49;
    int interrupted = wait_interrupted(SIGUSR1, 0), restarted = wait_interrupted(SIGUSR1, 1);
    int sigchld = wait_interrupted(SIGCHLD, 0);
    printf("wait4 EINTR: %d, SA_RESTART: %d, SIGCHLD: %d\n", interrupted, restarted, sigchld);
    if (interrupted || restarted || sigchld) return 21;
    int gate = eventfd(0, 0), reply = eventfd(0, EFD_SEMAPHORE);
    int socket_fd = socket(AF_INET, SOCK_STREAM, 0);
    int file = open("/shared", O_CREAT | O_EXCL | O_RDWR, 0600);
    if (file < 0 || write(file, "abc", 3) != 3) return 28;
    int close_on_exec = fcntl(reply, F_DUPFD_CLOEXEC, 20);
    if (gate < 0 || reply < 0 || socket_fd < 0 || close_on_exec < 0) return 9;
    char parent_text[16], gate_text[16], reply_text[16], closed_text[16], socket_text[16], file_text[16];
    snprintf(file_text, sizeof(file_text), "%d", file);
    snprintf(socket_text, sizeof(socket_text), "%d", socket_fd);
    snprintf(parent_text, sizeof(parent_text), "%ld", (long)parent);
    snprintf(gate_text, sizeof(gate_text), "%d", gate);
    snprintf(reply_text, sizeof(reply_text), "%d", reply);
    snprintf(closed_text, sizeof(closed_text), "%d", close_on_exec);
    pid_t promoted = vfork();
    if (!promoted) exec_child(parent, parent_text, gate_text, reply_text, socket_text, file_text);
    if (promoted < 0 || promoted != atoi(child_id)) return 10;
    pid_t got = syscall(SYS_wait4, promoted, bad_status, WNOHANG, NULL);
    if (got != 0) {
        printf("premature wait: %ld status: %d\n", (long)got, status);
        return 11;
    }
    pid_t zombie = vfork();
    if (!zombie) _exit(41);
    if (zombie < 0) return 12;
    char promoted_text[16], zombie_text[16];
    snprintf(promoted_text, sizeof(promoted_text), "%ld", (long)promoted);
    snprintf(zombie_text, sizeof(zombie_text), "%ld", (long)zombie);
    resident_ready = eventfd(0, 0);
    resident_gate = eventfd(0, 0);
    pthread_t resident_thread;
    struct pollfd ready = {.fd = resident_ready, .events = POLLIN};
    if (resident_ready < 0 || resident_gate < 0 || pthread_create(&resident_thread, NULL, start_resident, NULL) ||
        poll(&ready, 1, 4000) != 1) return 50;
    char resident_text[16], resident_gate_text[16];
    snprintf(resident_text, sizeof(resident_text), "%ld",
             (long)__atomic_load_n(&resident_pid, __ATOMIC_ACQUIRE));
    snprintf(resident_gate_text, sizeof(resident_gate_text), "%d", resident_gate);
    char *args[] = {"next", "parent", parent_text, promoted_text, zombie_text, gate_text,
                    reply_text, closed_text, socket_text, file_text, resident_text, resident_gate_text, NULL};
    if (fflush(stdout)) return 27;
    pthread_t executor;
    void *error;
    if (pthread_create(&executor, NULL, replace_from_thread, args) ||
        pthread_join(executor, &error)) return 13;
    eventfd_write(resident_gate, 1);
    pthread_join(resident_thread, NULL);
    printf("parent replacement errno: %d\n", (int)(uintptr_t)error);
    return 13;
}

enum { APPEND_COUNT = 256 };

static int replacement(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "futex-stop")) {
        uint32_t futex = 0;
        struct timespec timeout = {.tv_nsec = 700000000};
        if (eventfd_write(atoi(argv[2]), 1)) _exit(60);
        long result = syscall(SYS_futex, &futex, FUTEX_WAIT_PRIVATE, 0, &timeout);
        _exit(result == -1 && errno == ETIMEDOUT ? 64 : 65);
    }
    if (argc == 3 && !strcmp(argv[1], "spin-signals")) {
        struct sigaction action = {.sa_sigaction = catch_remote_signal, .sa_flags = SA_SIGINFO};
        expected_sender = getppid();
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGUSR1, &action, NULL) || eventfd_write(atoi(argv[2]), 1)) _exit(60);
        uint64_t start = read_tsc();
        while (!remote_handled && read_tsc() - start < UINT64_C(20000000000)) __asm__ volatile("pause");
        _exit(remote_handled == 1 ? 62 : 63);
    }
    if (argc == 3 && !strcmp(argv[1], "spin")) {
        if (eventfd_write(atoi(argv[2]), 1)) _exit(60);
        uint64_t start = read_tsc();
        while (read_tsc() - start < UINT64_C(20000000000)) __asm__ volatile("pause");
        _exit(61);
    }
    if (argc == 3 && !strcmp(argv[1], "group-child")) {
        pid_t expected = atoi(argv[2]);
        if (getpgrp() != (expected ? expected : getpid())) _exit(57);
        for (unsigned i = 0; i < 150; ++i)
            if (poll(NULL, 0, 20)) _exit(58);
        _exit(59);
    }
    if (argc == 2 && !strcmp(argv[1], "signal-child")) {
        sigset_t selected, pending;
        sigemptyset(&selected);
        sigaddset(&selected, SIGUSR1);
        struct sigaction action = {.sa_sigaction = catch_remote_signal, .sa_flags = SA_SIGINFO};
        sigemptyset(&action.sa_mask);
        expected_sender = getppid();
        if (getpgrp() != getpid() || sigpending(&pending) || !sigismember(&pending, SIGUSR1) ||
            sigaction(SIGUSR1, &action, NULL) || sigprocmask(SIG_UNBLOCK, &selected, NULL) ||
            remote_handled != 1) _exit(49);
        if (poll(NULL, 0, 200) || kill(expected_sender, SIGUSR2)) _exit(50);
        for (unsigned i = 0; i < 100; ++i)
            if (poll(NULL, 0, 20)) _exit(51);
        _exit(52);
    }
    if (argc == 3 && !strcmp(argv[1], "wait-child")) {
        int gate = atoi(argv[2]);
        eventfd_t value;
        struct pollfd pfd = {.fd = gate, .events = POLLIN};
        _exit(poll(&pfd, 1, 6000) == 1 && (pfd.revents & POLLIN) &&
              !eventfd_read(gate, &value) && value == 1 ? 42 : 44);
    }
    if (argc == 12 && !strcmp(argv[1], "parent")) {
        int status = 0;
        struct rusage usage;
        pid_t child = atoi(argv[3]), zombie = atoi(argv[4]);
        enum { WNOTHREAD = 0x20000000 };
        if (getpid() != atoi(argv[2]) || syscall(SYS_gettid) != getpid() || getpgrp() != getpid() ||
            getpgid(child) != child || getsid(child) != getsid(0) ||
            wait4(zombie, &status, WNOTHREAD, &usage) != zombie ||
            !WIFEXITED(status) || WEXITSTATUS(status) != 41) return 14;
        if (wait4(child, &status, WNOHANG | WNOTHREAD, NULL) != 0) return 15;
        pid_t resident = atoi(argv[10]);
        int resident_gate = atoi(argv[11]);
        if (wait4(resident, &status, WNOHANG | WNOTHREAD, NULL) != 0 ||
            eventfd_write(resident_gate, 1) ||
            wait4(resident, &status, WNOTHREAD, NULL) != resident ||
            !WIFEXITED(status) || WEXITSTATUS(status) != 75) return 51;
        puts("sibling exec keeps the resident vfork child and wait4 reaps it: 0");
        int gate = atoi(argv[5]), reply = atoi(argv[6]), closed = atoi(argv[7]);
        if (fcntl(closed, F_GETFD) != -1 || errno != EBADF) return 16;
        if (eventfd_write(gate, 1)) return 18;
        struct pollfd pfd = {.fd = reply, .events = POLLIN};
        if (poll(&pfd, 1, 5000) != 1 || !(pfd.revents & POLLIN)) return 19;
        eventfd_t value;
        if (!(fcntl(reply, F_GETFL) & O_NONBLOCK) ||
            eventfd_read(reply, &value) || value != 1 ||
            eventfd_read(reply, &value) || value != 1 ||
            eventfd_read(reply, &value) != -1 || errno != EAGAIN) return 20;
        int socket_fd = atoi(argv[8]), keepalive = 0;
        socklen_t option_size = sizeof(keepalive);
        if (!(fcntl(socket_fd, F_GETFL) & O_NONBLOCK) ||
            getsockopt(socket_fd, SOL_SOCKET, SO_KEEPALIVE, &keepalive, &option_size) ||
            !keepalive || close(socket_fd)) return 24;
        int file = atoi(argv[9]), other = open("/shared", O_RDWR);
        char data[5] = {0};
        int relevant_flags = O_ACCMODE | O_APPEND | O_NONBLOCK;
        if (other < 0 || (fcntl(other, F_GETFL) & relevant_flags) != O_RDWR ||
            (fcntl(file, F_GETFL) & relevant_flags) != (O_RDWR | O_APPEND | O_NONBLOCK) ||
            lseek(file, 0, SEEK_CUR) != 4 || ftruncate(file, 5) ||
            lseek(file, 0, SEEK_CUR) != 4 || read(other, data, sizeof(data)) != sizeof(data) ||
            memcmp(data, "abcd", sizeof(data))) return 29;
        if (fcntl(other, F_SETFL, O_APPEND) || lseek(file, 0, SEEK_SET) ||
            eventfd_write(gate, 1)) return 40;
        for (unsigned i = 0; i < APPEND_COUNT; ++i) {
            char byte;
            if (read(file, &byte, 1) != 1 ||
                (i < sizeof(data) ? byte != data[i] : byte != 'p' && byte != 'c') ||
                write(other, "p", 1) != 1) return 40;
        }
        if (wait4(-child, &status, 0, &usage) != child || !WIFEXITED(status) ||
            WEXITSTATUS(status) != 39) return 17;
        char appended[2 * APPEND_COUNT];
        if (lseek(other, 0, SEEK_END) != sizeof(data) + sizeof(appended) ||
            lseek(other, sizeof(data), SEEK_SET) != sizeof(data) ||
            read(other, appended, sizeof(appended)) != sizeof(appended)) return 41;
        unsigned parents = 0, children = 0;
        for (unsigned i = 0; i < sizeof(appended); ++i) {
            parents += appended[i] == 'p';
            children += appended[i] == 'c';
        }
        if (parents != APPEND_COUNT || children != APPEND_COUNT || close(other) ||
            lseek(file, 0, SEEK_CUR) != APPEND_COUNT) return 42;
        char byte;
        if (fcntl(file, F_SETFL, 0) || pwrite(file, "A", 1, 0) != 1 ||
            pread(file, &byte, 1, 0) != 1 || byte != 'A' ||
            lseek(file, 0, SEEK_CUR) != APPEND_COUNT) return 44;
        puts("regular file flags, truncate, concurrent append and positioned I/O: 0");
        return 0;
    }
    if (argc != 8 || atoi(argv[2]) != getpid() || atoi(argv[3]) != getppid() ||
        getpgrp() != getpid()) return 31;
    if (!strcmp(argv[1], "first")) {
        argv[1] = "last";
        execve("/next.elf", argv, NULL);
        return 32;
    }
    int gate = atoi(argv[4]), reply = atoi(argv[5]);
    struct pollfd pfd = {.fd = gate, .events = POLLIN};
    eventfd_t value;
    if (poll(&pfd, 1, 10000) != 1 || !(pfd.revents & POLLIN) ||
        eventfd_read(gate, &value) || value != 1) return 33;
    int socket_fd = atoi(argv[6]), keepalive = 1;
    if (fcntl(socket_fd, F_SETFL, O_NONBLOCK) ||
        setsockopt(socket_fd, SOL_SOCKET, SO_KEEPALIVE, &keepalive, sizeof(keepalive)) ||
        close(socket_fd)) return 35;
    int file = atoi(argv[7]);
    if (lseek(file, 0, SEEK_SET) || fcntl(file, F_SETFL, O_APPEND | O_NONBLOCK) ||
        write(file, "d", 1) != 1 || lseek(file, 0, SEEK_CUR) != 4) return 36;
    if (fcntl(reply, F_SETFL, O_NONBLOCK) || eventfd_write(reply, 2)) return 34;
    if (poll(&pfd, 1, 5000) != 1 || !(pfd.revents & POLLIN) || eventfd_read(gate, &value) ||
        value != 1) return 43;
    for (unsigned i = 0; i < APPEND_COUNT; ++i) {
        char byte;
        if (pread(file, &byte, 1, 1) != 1 || byte != 'b' || pwrite(file, "c", 1, 0) != 1) return 43;
    }
    return 39;
}

static volatile int fork_global = 10;
static _Thread_local volatile int fork_tls = 20;

static int test_fork(void)
{
    int gate[2], result[2];
    volatile int stack_value = 30;
    volatile int *private = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    volatile int *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                               MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED) { perror("shared anonymous mmap"); return 1; }
    if (private == MAP_FAILED) { perror("private mmap"); return 1; }
    int file = open("/mapped", O_RDWR | O_CREAT | O_EXCL, 0600);
    if (file < 0 || ftruncate(file, 8192)) { perror("shared file setup"); return 1; }
    volatile int *mapped = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
    if (mapped == MAP_FAILED) { perror("shared file mmap"); return 1; }
    if (close(file) || mprotect((char *)mapped + 4096, 4096, PROT_READ)) {
        perror("shared file protection");
        return 1;
    }
    if (pipe2(gate, O_CLOEXEC) || pipe(result)) { perror("pipe setup"); return 1; }
    *private = 40;
    *shared = 50;
    *mapped = 60;
    sigset_t blocked, pending;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR1);
    if (sigprocmask(SIG_BLOCK, &blocked, NULL) || raise(SIGUSR1)) return 2;
    pid_t parent = getpid();
    pid_t child = fork();
    if (child < 0) {
        perror("fork");
        return 3;
    }
    if (!child) {
        const char *env = getenv("FORK_TEST");
        if (!env || strcmp(env, "provided") || getppid() != parent || getpid() == parent ||
            getpid() != syscall(SYS_gettid) ||
            fcntl(gate[0], F_GETFD) != FD_CLOEXEC ||
            sigpending(&pending) || sigismember(&pending, SIGUSR1) ||
            fork_global != 10 || fork_tls != 20 || stack_value != 30 ||
            *private != 40 || *shared != 50 || *mapped != 60) _exit(4);
        fork_global = 11;
        fork_tls = 21;
        stack_value = 31;
        *private = 41;
        *shared = 51;
        *mapped = 61;
        if (msync((void *)mapped, 4096, MS_SYNC)) _exit(5);
        char byte;
        if (close(gate[1]) || close(result[0]) || read(gate[0], &byte, 1) != 1 || byte != 'g' ||
            write(result[1], "r", 1) != 1) _exit(5);
        _exit(42);
    }
    int status = 0;
    char byte;
    if (close(gate[0]) || close(result[1]) || waitpid(child, &status, WNOHANG) != 0 ||
        write(gate[1], "g", 1) != 1 || read(result[0], &byte, 1) != 1 || byte != 'r') return 6;
    if (wait4(child, &status, 0, NULL) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 42)
        return 7;
    if (fork_global != 10 || fork_tls != 20 || stack_value != 30 || *private != 40 ||
        *shared != 51 || *mapped != 61 || sigpending(&pending) ||
        !sigismember(&pending, SIGUSR1)) return 8;
    if (munmap((void *)shared, 4096) || munmap((void *)mapped, 8192)) return 9;
    return 0;
}

static void *test_fork_from_thread(void *unused)
{
    (void)unused;
    return (void *)(uintptr_t)test_fork();
}

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "fork")) {
        int rc;
        if (argc == 3 && !strcmp(argv[2], "thread")) {
            pthread_t caller;
            void *result;
            rc = pthread_create(&caller, NULL, test_fork_from_thread, NULL);
            if (!rc) rc = pthread_join(caller, &result);
            if (!rc) rc = (int)(uintptr_t)result;
        } else rc = test_fork();
        printf("fork private/shared memory, TLS, signals, pipe, wait4: %d\n", rc);
        return rc;
    }
    if (argc == 2 && !strcmp(argv[1], "job")) {
        puts("job probe stopping");
        if (fflush(stdout) || raise(SIGSTOP)) return 1;
        puts("job probe resumed");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "int")) {
        if (signal(SIGINT, catch_console_interrupt) == SIG_ERR) return 1;
        puts("foreground job waiting for Ctrl-C");
        fflush(stdout);
        for (unsigned i = 0; i < 200 && !console_interrupted; ++i) poll(NULL, 0, 50);
        puts(console_interrupted ? "foreground job received SIGINT" : "foreground job timed out");
        return !console_interrupted;
    }
    int rc = argc > 1 ? replacement(argc, argv) : run();
    if (argc == 8 && rc == 39) return rc;
    printf("vfork identity, shared memory, descriptors and wait4: %d\n", rc);
    return rc;
}
