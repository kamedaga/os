#ifndef PACHA_BOOT_TEST_H
#define PACHA_BOOT_TEST_H
#include <pacha/syscall.h>

#define SELF 0
#define NONE PACHA_NO_FD
#define INPUT(x) &(x), sizeof(x)
#define OUTPUT(x) &(x), sizeof(x)
#define EMPTY 0, 0
#define REQUIRE(test) do { if (!(test)) finish(__LINE__); } while (0)

int64_t invoke(uint64_t group, uint64_t op, int64_t fd, const void *, uint64_t, void *, uint64_t);
_Noreturn void finish(int result);
void tls(uint64_t *values);
void verify(uint64_t first, uint64_t second);
int spawn_on(int task, uintptr_t entry, uintptr_t top, int arg, uint64_t mask);
void join(int thread, int expected);
unsigned cpu_count(void);
_Noreturn void test_exec(void);
void test_runtime(void);
void test_pager(void);
void test_smp(void);
void test_devices(void);
#endif
