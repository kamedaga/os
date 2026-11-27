/* SPDX-License-Identifier: MIT */
/* Guest RWX memory under the isolated LPR (ISOLATION.md "RWX memory"):
 * what a JIT does with it, as on Linux. Prints one line per check and
 * exits 0 only when all pass. */
#define _GNU_SOURCE
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, ...) do { \
    if (cond) printf("ok   " __VA_ARGS__); \
    else { printf("FAIL " __VA_ARGS__); ++failures; } \
    printf("\n"); fflush(stdout); \
} while (0)

typedef int (*fn_t)(void);

/* mov eax, imm32; ret */
static void emit_return(uint8_t *at, uint32_t value)
{
    at[0] = 0xb8;
    memcpy(at + 1, &value, 4);
    at[5] = 0xc3;
}

static sigjmp_buf fault_jump;
static volatile sig_atomic_t fault_signal;
static void on_fault(int sig)
{
    fault_signal = sig;
    siglongjmp(fault_jump, 1);
}

static int maps_shows_rwx(void *address)
{
    FILE *maps = fopen("/proc/self/maps", "r");
    if (!maps) return 0;
    char line[256];
    int found = 0;
    while (fgets(line, sizeof(line), maps)) {
        unsigned long start, end;
        char perms[5];
        if (sscanf(line, "%lx-%lx %4s", &start, &end, perms) != 3) continue;
        if ((uintptr_t)address >= start && (uintptr_t)address < end)
            found = strcmp(perms, "rwxp") == 0;
    }
    fclose(maps);
    return found;
}

struct race { uint8_t *page; volatile int stop; volatile long calls; long writes; };

static void *race_caller(void *raw)
{
    struct race *race = raw;
    while (!race->stop) {
        const int value = ((fn_t)race->page)();
        if (value != 7) { race->calls = -1; return 0; }
        ++race->calls;
    }
    return 0;
}

static void *race_writer(void *raw)
{
    struct race *race = raw;
    for (long i = 0; i < 2000; ++i) {
        /* Another stub on the same page, as a JIT patches beside live code;
         * each write waits for a call, so the two really alternate. */
        const long seen = race->calls;
        emit_return(race->page + 2048, (uint32_t)i);
        ++race->writes;
        while (race->calls == seen && race->calls >= 0) {}
    }
    race->stop = 1;
    return 0;
}

static double seconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

int main(void)
{
    const size_t page = 4096;
    struct sigaction action = { .sa_handler = on_fault };
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_NODEFER;
    sigaction(SIGSEGV, &action, 0);

    /* HotSpot's check_pax(): RW, then mprotect to RWX. */
    uint8_t *probe = mmap(0, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(probe != MAP_FAILED && mprotect(probe, page, PROT_READ | PROT_WRITE | PROT_EXEC) == 0,
        "mprotect RW -> RWX");

    /* HotSpot's executable commit: MAP_FIXED RWX over a reservation. */
    uint8_t *code = mmap(0, 4 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    uint8_t *fixed = mmap(code, 4 * page, PROT_READ | PROT_WRITE | PROT_EXEC,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    CHECK(code != MAP_FAILED && fixed == code, "mmap MAP_FIXED RWX");
    CHECK(maps_shows_rwx(code), "/proc/self/maps shows rwxp");

    emit_return(code, 1);
    CHECK(((fn_t)code)() == 1, "write then execute");
    emit_return(code, 2);
    CHECK(((fn_t)code)() == 2, "write after execute, execute again");
    CHECK(maps_shows_rwx(code), "/proc/self/maps still rwxp after execution");

    /* An instruction across two RWX pages. */
    uint8_t *edge = code + page - 3;
    edge[0] = 0xb8;
    const uint32_t across = 0x01020304u;
    memcpy(edge + 1, &across, 4);
    edge[5] = 0xc3;
    CHECK(((fn_t)edge)() == (int)across, "instruction across a page boundary");

    /* The kernel writes it (pipe read) after the page ran. */
    int pipefd[2];
    uint8_t stub[6];
    emit_return(stub, 3);
    CHECK(pipe(pipefd) == 0 && write(pipefd[1], stub, sizeof(stub)) == sizeof(stub) &&
        read(pipefd[0], code, sizeof(stub)) == sizeof(stub) && ((fn_t)code)() == 3,
        "read(2) into executed RWX memory, then execute");

    /* A fork child runs and patches its copy. */
    pid_t child = fork();
    if (child == 0) {
        emit_return(code, 4);
        _exit(((fn_t)code)() == 4 ? 0 : 1);
    }
    int status = 0;
    CHECK(child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) &&
        WEXITSTATUS(status) == 0 && ((fn_t)code)() == 3, "fork child executes and patches its copy");

    /* Two threads: one runs a stub, the other patches the same page. */
    struct race race = { .page = code + page };
    emit_return(race.page, 7);
    pthread_t caller, writer;
    double begin = seconds();
    pthread_create(&caller, 0, race_caller, &race);
    pthread_create(&writer, 0, race_writer, &race);
    pthread_join(writer, 0);
    pthread_join(caller, 0);
    const double race_time = seconds() - begin;
    CHECK(race.calls > 0 && race.writes == 2000 && ((fn_t)(race.page + 2048))() == 1999,
        "concurrent execute and patch on one page (%ld calls, %.3f s)", race.calls, race_time);

    /* Single-thread write/execute alternation cost. */
    begin = seconds();
    for (int i = 0; i < 1000; ++i) {
        emit_return(code + 2 * page, (uint32_t)i);
        if (((fn_t)(code + 2 * page))() != i) { failures++; break; }
    }
    printf("info 1000 write/execute alternations: %.3f s\n", seconds() - begin);

    /* mremap moves RWX memory and keeps it RWX. */
    uint8_t *moved = mremap(code, 4 * page, 8 * page, MREMAP_MAYMOVE);
    CHECK(moved != MAP_FAILED && ((fn_t)moved)() == 3 && maps_shows_rwx(moved + 6 * page),
        "mremap of executed RWX memory");
    if (moved != MAP_FAILED) code = moved;

    /* mprotect RX ends RWX: execution stays, writing faults. */
    emit_return(code + 3 * page, 5);
    CHECK(mprotect(code + 3 * page, page, PROT_READ | PROT_EXEC) == 0 &&
        ((fn_t)(code + 3 * page))() == 5, "mprotect RWX -> RX executes");
    fault_signal = 0;
    if (!sigsetjmp(fault_jump, 1)) code[3 * page] = 0x90;
    CHECK(fault_signal == SIGSEGV, "a write to it after RX is SIGSEGV");

    /* WRPKRU written into RWX memory never executes. */
    uint8_t *gate = code + 2 * page;
    /* Built at run time: the image itself must not hold the encoding,
     * or filed refuses to exec it. */
    static volatile uint8_t last = 0xee;
    gate[0] = 0x0f; gate[1] = 0x01; gate[2] = (uint8_t)(last + 1u); gate[3] = 0xc3;
    fault_signal = 0;
    if (!sigsetjmp(fault_jump, 1)) ((fn_t)gate)();
    CHECK(fault_signal == SIGSEGV, "WRPKRU in RWX memory is SIGSEGV on execution");
    /* ... and the page is still usable after the guest removes it. */
    emit_return(gate, 6);
    CHECK(((fn_t)gate)() == 6, "the page executes again once WRPKRU is gone");

    /* Shared RWX stays refused. */
    void *shared = mmap(0, page, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(shared == MAP_FAILED, "MAP_SHARED RWX is refused");

    printf("%s\n", failures ? "lpr rwx probe FAIL" : "lpr rwx probe PASS");
    return failures != 0;
}
