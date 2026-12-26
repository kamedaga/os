// SPDX-License-Identifier: MIT
/* A forked child must never submit on, or disconnect, a parent's FileD queue. */
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

static int file;
static atomic_int ready, stop;

static void check_block(int index)
{
    unsigned char bytes[4096];
    assert(pread(file, bytes, sizeof bytes, index * sizeof bytes) == sizeof bytes);
    for (size_t i = 0; i < sizeof bytes; ++i)
        assert(bytes[i] == (unsigned char)(index + i));
}

static void *reader(void *arg)
{
    (void)arg;
    check_block(1);
    atomic_store(&ready, 1);
    while (!atomic_load(&stop))
        check_block(1);
    return NULL;
}

int main(void)
{
    file = open("fork-io.data", O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(file >= 0);
    for (int block = 0; block < 3; ++block) {
        unsigned char bytes[4096];
        for (size_t i = 0; i < sizeof bytes; ++i)
            bytes[i] = (unsigned char)(block + i);
        assert(write(file, bytes, sizeof bytes) == sizeof bytes);
    }

    pthread_t thread;
    assert(!pthread_create(&thread, NULL, reader, NULL));
    while (!atomic_load(&ready))
        sched_yield();
    for (int round = 0; round < 8; ++round) {
        pid_t child = fork();
        assert(child >= 0);
        if (!child) {
            for (int i = 0; i < 16; ++i)
                check_block(2);
            assert(!close(file));
            _exit(0);
        }
        for (int i = 0; i < 16; ++i)
            check_block(0);
        int status;
        assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    }
    atomic_store(&stop, 1);
    assert(!pthread_join(thread, NULL));
    check_block(0);
    assert(!close(file) && !unlink("fork-io.data"));
    puts("fork io passed");
}
