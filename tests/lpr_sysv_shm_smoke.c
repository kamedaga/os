// SPDX-License-Identifier: MIT
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) return failed(__LINE__, #test); } while (0)

static int failed(int line, const char *test)
{
    fprintf(stderr, "SYSV_SHM FAIL line=%d %s errno=%d\n", line, test, errno);
    return line % 125 + 1;
}

static int run_tests(const char *self)
{
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    int id = shmget(IPC_PRIVATE, 3 * page, IPC_CREAT | 0600);
    CHECK(id >= 0);
    unsigned char *first = shmat(id, NULL, 0);
    CHECK(first != (void *)-1);
    CHECK(first[0] == 0 && first[page * 2] == 0);
    first[0] = 42;

    struct shmid_ds status;
    CHECK(shmctl(id, IPC_STAT, &status) == 0);
    CHECK(status.shm_segsz == 3 * page && status.shm_nattch == 1);
    CHECK(status.shm_cpid == getpid() && (status.shm_perm.mode & 0777) == 0600);
    status.shm_perm.mode = 0640;
    CHECK(shmctl(id, IPC_SET, &status) == 0);
    CHECK(shmctl(id, IPC_STAT, &status) == 0 && (status.shm_perm.mode & 0777) == 0640);

    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        char arg[32];
        snprintf(arg, sizeof(arg), "%d", id);
        execl(self, self, "--child", arg, (char *)NULL);
        _exit(125);
    }
    int code;
    CHECK(waitpid(child, &code, 0) == child && WIFEXITED(code) && WEXITSTATUS(code) == 0);
    CHECK(first[0] == 43);
    CHECK(shmctl(id, IPC_STAT, &status) == 0 && status.shm_nattch == 1);

    unsigned char *second = shmat(id, NULL, SHM_RDONLY);
    CHECK(second != (void *)-1 && second[0] == 43);
    CHECK(shmctl(id, IPC_RMID, NULL) == 0);
    CHECK(shmctl(id, IPC_STAT, &status) == 0 && status.shm_nattch == 2);
    CHECK(munmap(first + page, page) == 0);
    unsigned char *replacement = mmap(first + page, page, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    CHECK(replacement == first + page);
    replacement[0] = 79;
    CHECK(shmdt(first) == 0 && replacement[0] == 79);
    CHECK(munmap(replacement, page) == 0);
    CHECK(shmctl(id, IPC_STAT, &status) == 0 && status.shm_nattch == 1);
    CHECK(shmdt(second) == 0);
    errno = 0;
    CHECK(shmctl(id, IPC_STAT, &status) == -1 && errno == EINVAL);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && argv[1][0] == '-' && argv[1][1] == '-') {
        const int id = atoi(argv[2]);
        struct shmid_ds status;
        CHECK(shmctl(id, IPC_STAT, &status) == 0 && status.shm_nattch == 1);
        unsigned char *mem = shmat(id, NULL, 0);
        CHECK(mem != (void *)-1 && mem[0] == 42);
        mem[0]++;
        return 0; /* Exit also detaches. */
    }

    const int result = run_tests(argv[0]);
    if (getpid() == 1) {
        FILE *log = fopen("/sysv-shm-result", "w");
        if (log) {
            fprintf(log, "SYSV_SHM %s status=%d\n", result ? "FAIL" : "PASS", result);
            fflush(log);
            fsync(fileno(log));
            fclose(log);
            sync();
        }
        for (;;) pause();
    }
    if (!result) puts("SYSV_SHM PASS");
    return result;
}
