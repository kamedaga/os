#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <stddef.h>
#include <sys/un.h>
#include <sys/xattr.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static const char writer[] = "system_u:system_r:workload_t";
static const char reader[] = "system_u:system_r:reader_t";
static const char private[] = "system_u:object_r:private_t";

static void check(int ok, int line)
{
    if (!ok) {
        fprintf(stderr, "Domain test failed at %d errno=%d\n", line, errno);
        exit(92);
    }
}
#define CHECK(expr) check((expr), __LINE__)

static void expect(const char *path, const char *label)
{
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    char value[256] = {0};
    ssize_t count = read(fd, value, sizeof value);
    if (count < 0 || strcmp(value, label)) {
        fprintf(stderr, "%s returned %s expected %s\n", path, value, label);
        exit(93);
    }
    CHECK(!close(fd));
}

static int set(const char *attr, const char *label)
{
    char path[128];
    snprintf(path, sizeof path, "/proc/self/attr/%s", attr);
    int fd = open(path, O_WRONLY);
    CHECK(fd >= 0);
    ssize_t result = write(fd, label, strlen(label) + 1);
    int error = errno;
    CHECK(!close(fd));
    return result < 0 ? -error : 0;
}

static void wait_child(pid_t pid)
{
    int status;
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void spawn(const char *path, const char *expected, int restrict_exec)
{
    pid_t pid = fork();
    if (!pid) {
        if (restrict_exec) {
            CHECK(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
        }
        execl(path, path, expected, NULL);
        CHECK(0);
    }
    wait_child(pid);
}

static void check_peer(void)
{
    CHECK(!set("sockcreate", reader));
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    CHECK(!set("sockcreate", ""));
    char label[256] = {0};
    socklen_t length = 1;
    CHECK(getsockopt(pair[0], SOL_SOCKET, SO_PEERSEC, label, &length) < 0);
    CHECK(errno == ERANGE && length == strlen(reader));
    CHECK(!getsockopt(pair[0], SOL_SOCKET, SO_PEERSEC, label, &length));
    CHECK(!strcmp(label, reader));
    close(pair[0]);
    close(pair[1]);
}

static void *thread_labels(void *unused)
{
    expect("/proc/self/attr/exec", reader);
    int fd = open("/proc/thread-self/attr/exec", O_WRONLY);
    CHECK(fd >= 0);
    CHECK(write(fd, NULL, 0) == 0);
    CHECK(!close(fd));
    expect("/proc/thread-self/attr/exec", "");
    CHECK(!set("exec", reader));
    CHECK(!set("exec", ""));
    expect("/proc/thread-self/attr/exec", "");
    CHECK(set("current", reader) == -EPERM);
    return unused;
}

static void check_socket_access(int type)
{
    struct sockaddr_un name = {.sun_family = AF_UNIX};
    memcpy(name.sun_path + 1, "labels", 6);
    name.sun_path[7] = type;
    socklen_t size = offsetof(struct sockaddr_un, sun_path) + 8;
    CHECK(!set("sockcreate", reader));
    int server = socket(AF_UNIX, type, 0);
    CHECK(server >= 0);
    CHECK(!set("sockcreate", ""));
    CHECK(!bind(server, (void *)&name, size));
    int client = socket(AF_UNIX, type, 0);
    CHECK(client >= 0);
    int result;
    if (type == SOCK_STREAM) {
        CHECK(!listen(server, 1));
        result = connect(client, (void *)&name, size);
    } else {
        result = sendto(client, "x", 1, 0, (void *)&name, size);
    }
    int error = errno;
    if (access("/permissive-test", F_OK)) {
        CHECK(result < 0 && error == EACCES);
    } else {
        CHECK(result >= 0);
    }
    close(client);
    close(server);
}

/* 子で開いた pipe と親から継承した pipe を同じメッセージに載せる。
 * 送信者が同じでも fd:use はそれぞれの open 時の主体で判定する。 */
static void check_received_rights(void)
{
    int inherited[2];
    CHECK(!pipe(inherited));
    pid_t pid = fork();
    if (pid) {
        wait_child(pid);
        close(inherited[0]);
        close(inherited[1]);
        return;
    }

    CHECK(!set("current", reader));
    int local[2], pair[2];
    CHECK(!pipe(local));
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));

    int descriptors[] = {local[0], inherited[0], local[1]};
    _Alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof descriptors)] = {0};
    char byte = 'x';
    struct iovec payload = {&byte, 1};
    struct msghdr message = {
        .msg_iov = &payload,
        .msg_iovlen = 1,
        .msg_control = control,
        .msg_controllen = sizeof control,
    };
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_len = CMSG_LEN(sizeof descriptors);
    memcpy(CMSG_DATA(header), descriptors, sizeof descriptors);
    CHECK(sendmsg(pair[0], &message, 0) == 1);
    for (int i = 0; i < 3; ++i) {
        close(descriptors[i]);
    }

    int enforcing = access("/permissive-test", F_OK) != 0;
    for (int peek = 1; peek >= 0; --peek) {
        memset(control, 0, sizeof control);
        message.msg_controllen = sizeof control;
        CHECK(recvmsg(pair[1], &message, peek ? MSG_PEEK : 0) == 1);
        CHECK(!!(message.msg_flags & MSG_CTRUNC) == enforcing);
        header = CMSG_FIRSTHDR(&message);
        int count = enforcing ? 1 : 3;
        CHECK(header && header->cmsg_len == CMSG_LEN(count * sizeof(int)));
        memcpy(descriptors, CMSG_DATA(header), count * sizeof(int));
        for (int i = 0; i < count; ++i) {
            CHECK(!close(descriptors[i]));
        }
    }
    _exit(0);
}

int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "script")) {
        CHECK(!strcmp(argv[2], "/bin/domain-script"));
        expect("/proc/self/attr/current", reader);
        expect("/proc/self/attr/prev", writer);
        return 0;
    }
    if (argc == 2) {
        CHECK(getauxval(AT_SECURE) == !strcmp(argv[1], reader));
        expect("/proc/self/attr/current", argv[1]);
        expect("/proc/self/attr/prev", writer);
        expect("/proc/self/attr/exec", "");
        expect("/proc/self/attr/fscreate", "");
        expect("/proc/self/attr/keycreate", "");
        expect("/proc/self/attr/sockcreate", "");
        if (!strcmp(argv[1], reader) && access("/permissive-test", F_OK)) {
            CHECK(open("/labelled", O_RDONLY) < 0 && errno == EACCES);
            unsigned header[2] = {0x20080522, 0};
            unsigned data[6] = {0};
            CHECK(syscall(SYS_capget, header, data) < 0 && errno == EACCES);
            CHECK(syscall(SYS_capset, header, data) < 0 && errno == EACCES);
            CHECK(kill(getppid(), 0) < 0 && errno == EACCES);
            char path[128];
            snprintf(path, sizeof path, "/proc/%d/attr/current", getppid());
            CHECK(open(path, O_RDONLY) < 0 && errno == EACCES);
        }
        return 0;
    }

    expect("/proc/thread-self/attr/current", writer);
    CHECK(set("prev", reader) == -EACCES);
    CHECK(set("exec", "not_a_context") == -EINVAL);
    check_peer();
    check_received_rights();
    check_socket_access(SOCK_STREAM);
    check_socket_access(SOCK_DGRAM);
    if (access("/permissive-test", F_OK)) {
        CHECK(!set("exec", "system_u:system_r:inspector_t"));
        CHECK(execl("/bin/domains", "domains", reader, NULL) < 0 && errno == EACCES);
        expect("/proc/self/attr/current", writer);
        expect("/proc/self/attr/exec", "system_u:system_r:inspector_t");
        CHECK(!set("exec", ""));
    }
    spawn("/bin/domain-script", reader, 0);
    spawn("/bin/entry", reader, 0);
    spawn("/bin/entry", writer, 1);

    if (access("/permissive-test", F_OK)) {
        CHECK(!set("exec", reader));
        CHECK(execl("/bin/denied-entry", "denied-entry", reader, NULL) < 0 && errno == EACCES);
        expect("/proc/self/attr/exec", reader);
        CHECK(!set("exec", ""));
    }

    CHECK(!set("fscreate", private));
    int file = open("/scratch/domain-file", O_CREAT | O_RDWR, 0600);
    CHECK(file >= 0);
    char context[256] = {0};
    CHECK(fgetxattr(file, "security.selinux", context, sizeof context) > 0);
    CHECK(!strcmp(context, private));
    close(file);
    CHECK(!set("keycreate", writer));
    CHECK(!set("exec", reader));
    pthread_t worker;
    CHECK(!pthread_create(&worker, NULL, thread_labels, NULL));
    CHECK(!pthread_join(worker, NULL));
    CHECK(execl("/absent", "absent", NULL) < 0);
    expect("/proc/self/attr/exec", reader);
    spawn("/bin/domains", reader, 0);
    expect("/proc/self/attr/exec", reader);
    expect("/proc/self/attr/fscreate", private);
    pid_t child = fork();
    if (!child) {
        CHECK(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
        CHECK(execl("/bin/domains", "domains", reader, NULL) < 0 && errno == EPERM);
        expect("/proc/self/attr/exec", reader);
        _exit(0);
    }
    wait_child(child);
    CHECK(!set("exec", ""));
    CHECK(!set("fscreate", ""));
    CHECK(!set("keycreate", ""));
    CHECK(!set("current", reader));
    expect("/proc/self/attr/current", reader);
    expect("/proc/self/attr/prev", writer);
    puts("SELinux domain transitions passed");
    return 0;
}
