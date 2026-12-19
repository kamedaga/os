#include <pthread.h>
#include <stdint.h>
#include <unistd.h>

static _Thread_local int value = 17;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static int phase;

static void *worker(void *unused)
{
    (void)unused;
    if (value != 17 || pthread_mutex_lock(&lock)) return (void *)1;
    value = 42;
    while (!phase)
        if (pthread_cond_wait(&changed, &lock)) return (void *)2;
    phase = value;
    if (pthread_cond_signal(&changed) || pthread_mutex_unlock(&lock)) return (void *)3;
    return NULL;
}

int main(void)
{
    pthread_t thread;
    void *result;
    if (pthread_mutex_lock(&lock) || pthread_create(&thread, NULL, worker, NULL)) return 1;
    value = 23;
    phase = 1;
    if (pthread_cond_signal(&changed)) return 2;
    while (phase == 1)
        if (pthread_cond_wait(&changed, &lock)) return 3;
    if (phase != 42 || pthread_mutex_unlock(&lock) || pthread_join(thread, &result)) return 4;
    if (result || value != 23) return 5;
    static const char text[] = "pthread creation, TLS, futex and join passed\n";
    return write(1, text, sizeof(text) - 1) == sizeof(text) - 1 ? 0 : 6;
}
