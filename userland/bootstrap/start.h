#ifndef PACHA_START_H
#define PACHA_START_H
#include <pacha/invoke.h>

#define call pacha_invoke

#define IN(x) &(x), sizeof(x)
#define OUT(x) &(x), sizeof(x)
#define EMPTY 0, 0
enum { SELF = 0, BUS = 1, LOG = 2, POWER = 3, NONE = -1 };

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

int load_static_at(int self, int task, int factory, const char *name, const unsigned char *data,
                   uint64_t length, uint64_t bias, unsigned file_port, struct pacha_context *context,
                   int *readonly, unsigned capacity);
int load_readonly(int self, int task, int factory, uint64_t address, const void *data, uint64_t size);
int load_static(int self, int task, const char *name, const unsigned char *data, uint64_t length, struct pacha_context *context);

#endif
