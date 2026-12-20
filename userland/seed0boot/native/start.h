#ifndef PACHA_START_H
#define PACHA_START_H
#include <pacha/syscall.h>

#define IN(x) &(x), sizeof(x)
#define OUT(x) &(x), sizeof(x)
#define EMPTY 0, 0
enum { SELF = 0, BUS = 1, LOG = 2, POWER = 3, NONE = -1 };

static inline int64_t call(uint64_t group, uint64_t op, int64_t fd, const void *input,
                           uint64_t size, void *output, uint64_t capacity)
{
    register uint64_t bytes __asm__("r10") = size;
    register void *out __asm__("r8") = output;
    register uint64_t room __asm__("r9") = capacity;
    __asm__ volatile("syscall" : "+a"(group)
                     : "D"(op), "S"(fd), "d"(input), "r"(bytes), "r"(out), "r"(room)
                     : "rcx", "r11", "cc", "memory");
    return group;
}

static inline int64_t log_bytes(const void *data, uint64_t length)
{
    struct pacha_range text = {(uintptr_t)data, length};
    return call(PACHA_SYS_SYSTEM, PACHA_SYSTEM_LOG_WRITE, LOG, IN(text), EMPTY);
}
#define LOG_TEXT(text) log_bytes(text, sizeof(text) - 1)

static inline void close_fd(int fd)
{
    call(PACHA_SYS_FD, PACHA_FD_CLOSE, fd, EMPTY, EMPTY);
}

static inline _Noreturn void stop(int code)
{
    _Alignas(8) struct pacha_reason reason = {code, 0};
    call(PACHA_SYS_THREAD, PACHA_THREAD_EXIT, NONE, IN(reason), EMPTY);
    __builtin_trap();
}

int load_elf(const unsigned char *data, uint64_t length, struct pacha_replace *image);
#endif
