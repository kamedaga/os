#include <unistd.h>

static _Thread_local int value = 42;

int shared_value(void)
{
    long pid = 39;
    void *thread_pointer;
    __asm__ volatile("syscall" : "+a"(pid) : : "rcx", "r11", "memory");
    __asm__ volatile("mov %%fs:0, %0" : "=r"(thread_pointer) : : "memory");
    if (!thread_pointer || pid != getpid()) return -1;
    return value++;
}
