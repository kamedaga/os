#define _GNU_SOURCE
#include <errno.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/eventfd.h>
#include <sys/auxv.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static void caught(int signal)
{
    (void)signal;
}

enum { DIRECTORY_FILES = 90 };

struct directory_record {
    uint64_t inode;
    int64_t next;
    uint16_t length;
    uint8_t type;
    char name[];
};

static int prepare_directory(void)
{
    if (mkdir("scan", 0700)) return -1;
    for (unsigned i = 0; i < DIRECTORY_FILES; ++i) {
        char name[32];
        snprintf(name, sizeof(name), "scan/entry-%03u", i);
        int file = open(name, O_CREAT | O_EXCL | O_WRONLY, 0600);
        if (file < 0 || close(file)) return -1;
    }
    int dir = open("scan", O_DIRECTORY | O_RDONLY);
    if (dir < 0) return -1;
    int alias = dup(dir);
    _Alignas(8) unsigned char first[24];
    if (alias < 0 || syscall(SYS_getdents64, dir, first, sizeof(first)) != sizeof(first) ||
        syscall(SYS_getdents64, dir, first, 1) != -1 || errno != EINVAL ||
        lseek(alias, 0, SEEK_CUR) != 1 || close(dir)) return -1;
    return alias;
}

static int check_directory(int fd)
{
    _Alignas(8) unsigned char continued[8192], all[8192];
    if (lseek(fd, 0, SEEK_CUR) != 2) return 1;
    long bytes = syscall(SYS_getdents64, fd, continued, sizeof(continued));
    if (bytes <= 0 || syscall(SYS_getdents64, fd, continued, sizeof(continued)) != 0 ||
        lseek(fd, 0, SEEK_CUR) != DIRECTORY_FILES + 2) return 2;
    int separate = open("scan", O_DIRECTORY | O_RDONLY);
    long total = syscall(SYS_getdents64, separate, all, sizeof(all));
    if (total != bytes + 48 || memcmp(all + 48, continued, bytes) || close(separate)) return 3;
    size_t offset = 0, index = 0;
    while (index < 55 && offset < (size_t)total) {
        const struct directory_record *entry = (const void *)(all + offset);
        if (entry->next != (int64_t)index + 1 || !entry->length ||
            entry->length > total - offset) return 4;
        offset += entry->length;
        ++index;
    }
    if (index != 55 || lseek(fd, index, SEEK_SET) != (off_t)index ||
        syscall(SYS_getdents64, fd, continued, sizeof(continued)) != total - offset ||
        memcmp(all + offset, continued, total - offset)) return 5;
    if (lseek(fd, 0, SEEK_SET) != 0 ||
        syscall(SYS_getdents64, fd, continued, sizeof(continued)) != total ||
        memcmp(all, continued, total) || close(fd)) return 6;
    return 0;
}

static int advance_directory_in_child(char *descriptor)
{
    int ends[2];
    if (pipe2(ends, O_CLOEXEC) || fcntl(ends[1], F_SETFD, 0)) return -1;
    char reader[16], writer[16];
    snprintf(reader, sizeof(reader), "%d", ends[0]);
    snprintf(writer, sizeof(writer), "%d", ends[1]);
    char *args[] = {"next", "directory-child", descriptor, reader, writer, NULL};
    pid_t child = vfork();
    if (!child) {
        execve("../next.elf", args, NULL);
        _exit(1);
    }
    close(ends[1]);
    int status;
    char payload[16];
    bool ok = child > 0 && waitpid(child, &status, 0) == child &&
              WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
              read(ends[0], payload, sizeof(payload)) == 8 && !memcmp(payload, "execpipe", 8) &&
              read(ends[0], payload, 1) == 0;
    close(ends[0]);
    return ok ? 0 : -1;
}

static int replacement(int argc, char **argv, char **env)
{
    if (argc != 11 || strcmp(argv[0], "chosen argv zero") || strcmp(argv[5], "space \\ \" quote"))
        return 31;
    if (!env[0] || strcmp(env[0], "PROBE=byte exact") || env[1]) return 32;
    if (getpid() != atoi(argv[1]) || getppid() != atoi(argv[2]) || syscall(SYS_gettid) != getpid())
        return 33;
    char cwd[16];
    if (!getcwd(cwd, sizeof(cwd)) || strcmp(cwd, "/work") ||
        strcmp((const char *)getauxval(AT_EXECFN), "../next.elf")) return 34;
    if (umask(0022) != 0077) return 35;
    if (fcntl(atoi(argv[4]), F_GETFD) != -1 || errno != EBADF) return 36;
    int fd = atoi(argv[3]);
    char ch;
    if (read(fd, &ch, 1) != 1 || ch != 'b') return 37;
    int other = fd + 1;
    if (read(other, &ch, 1) != 1 || ch != 'c' || lseek(fd, 0, SEEK_CUR) != 3) return 38;
    if (pread(fd, &ch, 1, 1) != 1 || ch != 'b' || pwrite(other, "A", 1, 0) != 1 ||
        pread(other, &ch, 1, 0) != 1 || ch != 'A' || lseek(fd, 0, SEEK_CUR) != 3) return 45;
    struct sigaction old;
    sigset_t set;
    if (sigprocmask(SIG_SETMASK, NULL, &set) || !sigismember(&set, SIGUSR1) ||
        sigpending(&set) || !sigismember(&set, SIGUSR1) ||
        sigaction(SIGPIPE, NULL, &old) || old.sa_handler != SIG_IGN ||
        sigaction(SIGUSR2, NULL, &old) || old.sa_handler != SIG_DFL) return 39;
    int socket_fd = atoi(argv[6]), socket_alias = atoi(argv[7]), closed_socket = atoi(argv[8]);
    if (fcntl(closed_socket, F_GETFD) != -1 || errno != EBADF) return 40;
    struct sockaddr_in endpoint;
    socklen_t length = sizeof(endpoint);
    if (getsockname(socket_fd, (void *)&endpoint, &length) ||
        ntohs(endpoint.sin_port) != atoi(argv[9])) return 41;
    length = sizeof(endpoint);
    if (getpeername(socket_alias, (void *)&endpoint, &length) ||
        ntohs(endpoint.sin_port) != 6000) return 42;
    if (!(fcntl(socket_fd, F_GETFL) & O_NONBLOCK) ||
        fcntl(socket_alias, F_SETFL, 0) || (fcntl(socket_fd, F_GETFL) & O_NONBLOCK) ||
        close(socket_alias)) return 43;
    unsigned char response;
    if (read(socket_fd, &response, 1) != 1 || response != 1 || close(socket_fd)) return 44;
    int scanned = check_directory(atoi(argv[10]));
    printf("directory cursor and restart across exec: %d\n", scanned);
    if (scanned) return 50 + scanned;
    return 0;
}

static int create_script(const char *path, const char *text, mode_t mode)
{
    int file = open(path, O_CREAT | O_EXCL | O_WRONLY, mode);
    if (file < 0) return -1;
    size_t bytes = strlen(text);
    ssize_t written = write(file, text, bytes);
    return close(file) || written != (ssize_t)bytes ? -1 : 0;
}

static volatile sig_atomic_t vfork_reached_retry;

static int script_probe(void)
{
    if (create_script("../outer", "#!/nested outer option\n", 0700) ||
        create_script("../nested", "#!  /next.elf   script interpreter \t\n", 0700) ||
        create_script("../missing-script", "#!/missing-interpreter\n", 0700) ||
        create_script("../loop", "#! /loop\n", 0700) ||
        create_script("../denied-script", "#!/next.elf\n", 0600)) return 1;
    char *args[] = {"discarded", "payload", NULL};
    char *env[] = {"SCRIPT_ENV=preserved", NULL};
    if (execve("../missing-script", args, env) != -1 || errno != ENOENT ||
        execve("../denied-script", args, env) != -1 || errno != EACCES ||
        execve("../loop", args, env) != -1 || errno != ELOOP) return 2;
    pid_t child = vfork();
    if (!child) {
        if (execve("../bad.elf", args, env) != -1 || errno != ENOEXEC) _exit(6);
        vfork_reached_retry = 1;
        execve("../outer", args, env);
        _exit(3);
    }
    int status;
    if (child < 0 || !vfork_reached_retry || waitpid(child, &status, 0) != child || !WIFEXITED(status))
        return 4;
    return WEXITSTATUS(status) == 43 ? 0 : WEXITSTATUS(status);
}

static int run(void)
{
    if (mkdir("/work", 0700) || chdir("/work")) return 10;
    umask(0077);
    int fd = open("inherited", O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0 || write(fd, "abc", 3) != 3 || lseek(fd, 1, SEEK_SET) != 1) return 11;
    int alias = dup(fd);
    int closed = fcntl(fd, F_DUPFD_CLOEXEC, 20);
    if (alias != fd + 1 || closed != 20) return 12;
    int bad = open("../bad.elf", O_CREAT | O_EXCL | O_WRONLY, 0700);
    if (bad < 0 || write(bad, "bad", 3) != 3 || close(bad)) return 13;
    int connection = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in endpoint = {
        .sin_family = AF_INET, .sin_port = htons(6000), .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    if (connection < 0 || connect(connection, (void *)&endpoint, sizeof(endpoint))) return 22;
    int shared = dup(connection), extra = dup(connection);
    if (shared < 0 || extra < 0 || fcntl(shared, F_SETFL, O_NONBLOCK)) return 23;
    socklen_t length = sizeof(endpoint);
    if (getsockname(connection, (void *)&endpoint, &length)) return 24;
    int scan = prepare_directory();
    if (scan < 0) return 27;

    char id[32], parent[32], descriptor[32], close_on_exec[32];
    char socket_text[16], alias_text[16], closed_socket[16], port_text[16], scan_text[16];
    snprintf(scan_text, sizeof(scan_text), "%d", scan);
    if (chmod("../next.elf", 0700)) return 17;
    int script = script_probe();
    printf("exec shebang, optional arguments and failure rollback: %d\n", script);
    if (script) return 80 + script;
    if (advance_directory_in_child(scan_text) || lseek(scan, 0, SEEK_CUR) != 2) return 28;
    snprintf(socket_text, sizeof(socket_text), "%d", shared);
    snprintf(alias_text, sizeof(alias_text), "%d", extra);
    snprintf(closed_socket, sizeof(closed_socket), "%d", connection);
    snprintf(port_text, sizeof(port_text), "%d", ntohs(endpoint.sin_port));
    snprintf(id, sizeof(id), "%ld", (long)getpid());
    snprintf(parent, sizeof(parent), "%ld", (long)getppid());
    snprintf(descriptor, sizeof(descriptor), "%d", fd);
    snprintf(close_on_exec, sizeof(close_on_exec), "%d", closed);
    char *argv[] = {"chosen argv zero", id, parent, descriptor, close_on_exec, "space \\ \" quote",
                    socket_text, alias_text, closed_socket, port_text, scan_text, NULL};
    char *env[] = {"PROBE=byte exact", NULL};
    int event = eventfd(4, EFD_NONBLOCK);
    if (event < 0) return 20;
    if (execve("../missing.elf", argv, env) != -1 || errno != ENOENT) return 14;
    if (execve("../bad.elf", argv, env) != -1 || errno != ENOEXEC) {
        printf("malformed ELF errno: %d\n", errno);
        return 15;
    }
    if (getpid() != atoi(id) || lseek(fd, 0, SEEK_CUR) != 1) return 16;
    if (unlink("inherited")) return 29;
    eventfd_t value;
    if (eventfd_read(event, &value) || value != 4 || close(event)) return 21;
    static const unsigned char setup[12] = {'l', 0, 11};
    if (write(shared, setup, sizeof(setup)) != sizeof(setup)) return 25;
    struct pollfd read_ready = {.fd = extra, .events = POLLIN};
    if (poll(&read_ready, 1, 4000) != 1 || !(read_ready.revents & POLLIN)) return 26;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    struct sigaction action = {.sa_handler = caught};
    sigemptyset(&action.sa_mask);
    if (sigprocmask(SIG_BLOCK, &set, NULL) ||
        sigaction(SIGUSR2, &action, NULL) || signal(SIGPIPE, SIG_IGN) == SIG_ERR ||
        kill(getpid(), SIGUSR1)) return 18;
    execve("../next.elf", argv, env);
    printf("replacement errno: %d\n", errno);
    return 19;
}

int main(int argc, char **argv, char **env)
{
    if (argc == 5 && !strcmp(argv[1], "directory-child")) {
        int fd = atoi(argv[2]);
        _Alignas(8) unsigned char second[24];
        int reader = atoi(argv[3]), writer = atoi(argv[4]);
        return fcntl(reader, F_GETFD) != -1 || errno != EBADF ||
               write(writer, "execpipe", 8) != 8 || close(writer) ||
               lseek(fd, 0, SEEK_CUR) != 1 ||
               syscall(SYS_getdents64, fd, second, sizeof(second)) != sizeof(second) ||
               strcmp(((const struct directory_record *)second)->name, "..") ||
               lseek(fd, 0, SEEK_CUR) != 2;
    }
    if (argc == 6 && !strcmp(argv[1], "script interpreter")) {
        const char *name = (const void *)getauxval(AT_EXECFN);
        const char *variable = getenv("SCRIPT_ENV");
        return !strcmp(argv[0], "/next.elf") && !strcmp(argv[2], "/nested") &&
               !strcmp(argv[3], "outer option") && !strcmp(argv[4], "../outer") &&
               !strcmp(argv[5], "payload") && name && !strcmp(name, "../outer") &&
               variable && !strcmp(variable, "preserved") ? 43 : 5;
    }
    int rc = argc > 1 ? replacement(argc, argv, env) : run();
    printf("exec image, identity, files, signals and TCP socket: %d\n", rc);
    return rc;
}
