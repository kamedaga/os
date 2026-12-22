#define _GNU_SOURCE
#include <errno.h>
#include <stdlib.h>
#include <dirent.h>
#include <fcntl.h>
#include <pacha/capsule.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            fprintf(stderr, "native: failed at line %d (errno %d): %s\n", __LINE__, errno, #expr); \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

static _Thread_local volatile int local = 7;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static int complete;

static void *writer(void *arg)
{
    CHECK(local == 7);
    local = 42;
    int fd = *(int *)arg;
    CHECK(pwrite(fd, "hello", 5, 0) == 5);
    CHECK(close(fd) == 0);

    CHECK(!pthread_mutex_lock(&lock));
    complete = 1;
    CHECK(!pthread_cond_signal(&ready));
    CHECK(!pthread_mutex_unlock(&lock));
    return arg;
}

static void write_in_thread(int fd)
{
    int copy = dup(fd);
    CHECK(copy >= 0);
    pthread_t thread;
    void *result;
    CHECK(!pthread_mutex_lock(&lock));
    CHECK(pthread_create(&thread, NULL, writer, &copy) == 0);
    while (!complete)
        CHECK(!pthread_cond_wait(&ready, &lock));
    CHECK(!pthread_mutex_unlock(&lock));
    CHECK(pthread_join(thread, &result) == 0 && result == &copy && local == 7);
}

static void check_directory(void)
{
    DIR *entries = opendir("/demo");
    CHECK(entries);
    struct dirent *entry;
    while ((entry = readdir(entries)) && strcmp(entry->d_name, "result")) {
    }
    CHECK(entry && closedir(entries) == 0);
}

int main(void)
{
    struct timespec start, end;
    unsigned token;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
    CHECK(getrandom(&token, sizeof token, 0) == sizeof token);
    CHECK(mkdir("/demo", 0700) == 0);
    int dir = open("/demo", O_RDONLY | O_DIRECTORY);
    CHECK(dir >= 0);
    int fd = openat(dir, "message", O_CREAT | O_RDWR, 0600);
    CHECK(fd >= 0 && ftruncate(fd, 4096) == 0);

    write_in_thread(fd);

    /* 元のFDを閉じた後でも写像から書き戻せる。 */
    char *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(page != MAP_FAILED && close(fd) == 0);
    CHECK(!memcmp(page, "hello", 5));
    page[0] = 'H';
    CHECK(msync(page, 4096, MS_SYNC) == 0);
    CHECK(mprotect(page, 4096, PROT_READ) == 0);
    CHECK(munmap(page, 4096) == 0);

    CHECK(rename("/demo/message", "/demo/result") == 0);
    check_directory();

    FILE *file = fopen("/demo/result", "r");
    char text[6] = {0};
    CHECK(file && fread(text, 1, 5, file) == 5 && !strcmp(text, "Hello"));
    CHECK(fclose(file) == 0);
    CHECK(unlinkat(dir, "result", 0) == 0 && close(dir) == 0);
    CHECK(rmdir("/demo") == 0);

    CHECK(nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL) == 0);
    CHECK(clock_gettime(CLOCK_MONOTONIC, &end) == 0);
    long ns = (end.tv_sec - start.tv_sec) * 1000000000L + end.tv_nsec - start.tv_nsec;
    CHECK(ns >= 1000000);
    printf("native: %s, token=%08x, elapsed=%ld us\n", text, token, ns / 1000);
    CHECK(fflush(stdout) == 0);
    CHECK(capsule_ready() == 0);
    pacha_sys_wait_sleep((struct pacha_value){PACHA_FOREVER});
    return 0;
}
