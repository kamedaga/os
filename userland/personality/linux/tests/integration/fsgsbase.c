#define _GNU_SOURCE
#include <assert.h>
#include <cpuid.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

enum { ARCH_GET_FS = 0x1003 };

int main(void)
{
    unsigned a, b, c, d;
    uintptr_t tls;
    assert(!syscall(SYS_arch_prctl, ARCH_GET_FS, &tls) && tls);
    if (!__get_cpuid_count(7, 0, &a, &b, &c, &d) || !(b & bit_FSGSBASE)) {
        assert(getpid() > 0 && syscall(SYS_getuid) == getuid());
        puts("TLS fallback passed");
        return 0;
    }

    /* FSを一時的に変更中はlibcを呼ばない。ARCH_GET_FSが実値を読み、
     * 復帰後のFSにも同じ値が残ることを確認する。 */
    uintptr_t temporary = (uintptr_t)&tls, reported, restored;
    long result = SYS_arch_prctl;
    __asm__ volatile("wrfsbase %[temporary]; syscall; rdfsbase %[restored]; wrfsbase %[tls]"
                     : "+a"(result), [restored]"=&r"(restored)
                     : "D"(ARCH_GET_FS), "S"(&reported), [temporary]"r"(temporary), [tls]"r"(tls)
                     : "rcx", "r11", "cc", "memory");
    assert(!result && reported == temporary && restored == temporary);

    /* 予約したGSを壊した子では、次の入口で処理を中止する。 */
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        __asm__ volatile("wrgsbase %0" : : "r"((uintptr_t)0) : "memory");
        syscall(SYS_gettid);
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 126);
    puts("FSGSBASE passed");
}
