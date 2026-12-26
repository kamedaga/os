// The same static executable runs on both guests. Only fork + exec + wait is timed.
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static long long now(void)
{
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC, &t));
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static void run(char *name, int pass, char **args, const char *answer)
{
    int output = open("stdout", O_CREAT | O_TRUNC | O_RDWR, 0600);
    assert(output >= 0);
    long long start = now();
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        assert(dup2(output, 1) == 1);
        close(output);
        execv(args[0], args);
        perror(args[0]);
        _exit(127);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    long long elapsed = now() - start;
    char out[1024] = {0};
    ssize_t n = pread(output, out, sizeof out - 1, 0);
    close(output);
    if (status || n < 0 || !strstr(out, answer)) {
        fprintf(stderr, "FAIL %s %d %s\n", name, status, out);
        exit(1);
    }
    printf("RESULT %s %d %lld\n", name, pass, elapsed);
}

static void probes(void)
{
    char buf[65536];
    struct stat st;
    for (int pass = 0; pass < 3; pass++) {
#define MEASURE(label, count, body) do { \
    long long start = now(); \
    for (int i = 0; i < (count); i++) { body; } \
    printf("PROBE %s %d %lld\n", label, pass, now() - start); \
} while (0)
        MEASURE("stat1000", 1000, assert(!stat("/bin/sh", &st)));
        MEASURE("open500", 500, {
            int f = open("/bin/sh", O_RDONLY);
            assert(f >= 0 && !close(f));
        });
        int fd = open("/usr/bin/node", O_RDONLY);
        assert(fd >= 0);
        MEASURE("read4k", 4096, assert(pread(fd, buf, 4096, i * 4096) == 4096));
        int calls = 0;
        MEASURE("read64k", 256, {
            for (int pos = 0; pos < 65536;) {
                ssize_t n = pread(fd, buf + pos, 65536 - pos, i * 65536 + pos);
                assert(n > 0);
                pos += n;
                calls++;
            }
        });
        printf("READ_CALLS %d\n", calls);
        close(fd);
        MEASURE("fork20", 20, {
            pid_t child = fork();
            if (!child) _exit(0);
            int status;
            assert(child > 0 && waitpid(child, &status, 0) == child && status == 0);
        });
        volatile unsigned long x = 1;
        MEASURE("cpu", 20000000, x = x * 1664525 + 1013904223);
    }
}

int main(void)
{
    assert(getuid() == 1000);
    clearenv();
    setenv("HOME", "/home/guest", 1);
    setenv("PATH", "/bin:/usr/bin:/sbin:/usr/sbin", 1);
    setenv("LANG", "C", 1);
    setenv("OPENBLAS_NUM_THREADS", "1", 1);
    umask(022);
    setvbuf(stdout, NULL, _IONBF, 0);
    assert(!mkdir("first", 0755) && !mkdir("repeat", 0755));
    FILE *list = fopen("/workloads", "r");
    assert(list);
    char line[4096];
    while (fgets(line, sizeof line, list)) {
        line[strcspn(line, "\n")] = 0;
        char *rest = line;
        char *name = strsep(&rest, "\t");
        char *answer = strsep(&rest, "\t");
        char *args[64];
        int n = 0;
        while (rest && n < 63) args[n++] = strsep(&rest, "\t");
        args[n] = NULL;
        assert(answer && n && !rest);
        for (int pass = 0; pass < 2; pass++) {
            assert(!chdir(pass ? "repeat" : "first"));
            run(name, pass, args, answer);
            assert(!chdir(".."));
        }
    }
    fclose(list);
    probes();
    puts("BENCH_DONE");
    return 0;
}
