#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#ifndef MINCORE_SOURCE
#define MINCORE_SOURCE "../userland/personality/linux/runtime/lpr_mincore.c"
#endif
#include MINCORE_SOURCE

static unsigned queries;
int64_t lpr_pacha_syscall3(uint64_t nr, uint64_t address, uint64_t out, uint64_t size)
{
    assert(nr == PACHAOS_SYSCALL_VM_QUERY && size == sizeof(pacha_vm_mapping_info_t));
    assert(!(address & 4095));
    ++queries;
    pacha_vm_mapping_info_t *vm = (void *)(uintptr_t)out;
    /* Native has both the NOP sled and PROT_NONE guard. Linux must hide both,
     * independently of what the native coverage authority says. */
    if (address < LPR_LOW_USER_MIN_VA) {
        *vm = (pacha_vm_mapping_info_t){.start=0,.size=LPR_LOW_USER_MIN_VA};
        return 0;
    }
    FILE *maps = fopen("/proc/self/maps", "r"); assert(maps);
    char line[512]; unsigned long first,last; int result=PACHA_SYSCALL_ERR_MAP;
    while (fgets(line,sizeof(line),maps)) {
        if (sscanf(line,"%lx-%lx",&first,&last)!=2 || last<=address) continue;
        *vm = (pacha_vm_mapping_info_t){.start=first,.size=last-first};
        result=0;break;
    }
    assert(!fclose(maps));return result;
}
static void fault(int sig, siginfo_t *info, void *raw)
{
    (void)sig; (void)info;
    ucontext_t *context = raw;
    uintptr_t target = lpr_mincore_fault_target(14,
        context->uc_mcontext.gregs[REG_ERR], context->uc_mcontext.gregs[REG_RIP]);
    assert(target);
    context->uc_mcontext.gregs[REG_RIP] = target;
}
static int64_t call(void *address, uint64_t length, void *vec)
{
    return lpr_linux_mincore((uintptr_t)address, length, (uintptr_t)vec);
}
int main(void)
{
    struct sigaction action = {.sa_sigaction = fault, .sa_flags = SA_SIGINFO};
    assert(!sigaction(SIGSEGV, &action, NULL));
    unsigned char vec[5] = {9,9,9,9,9};
    char *p = mmap(NULL, 4*4096, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    assert(p != MAP_FAILED);
    assert(call(p+1, 0, vec) == -LPR_LINUX_EINVAL);
    assert(!call(p, 0, NULL));
    unsigned low_queries=queries;
    assert(call(NULL,4096,vec)==-LPR_LINUX_ENOMEM && vec[0]==9);
    assert(call((void *)4096,4096,vec)==-LPR_LINUX_ENOMEM);
    assert(call((void *)(LPR_LOW_USER_MIN_VA-4096),8192,vec)==-LPR_LINUX_ENOMEM);
    assert(queries==low_queries && !call(NULL,0,NULL));
    assert(call(p, UINT64_MAX, vec) == -LPR_LINUX_ENOMEM);
    assert(lpr_linux_mincore(0xfffffffffffff000ull, 4096, (uintptr_t)vec) == -LPR_LINUX_ENOMEM);
    assert(call(p, 1, vec) == 0 && vec[0] == 1 && vec[1] == 9);
    assert(!call(p, 4097, vec) && vec[0] == 1 && vec[1] == 1 && vec[2] == 9);
    assert(!mprotect(p+4096, 4096, PROT_NONE));
    assert(!call(p, 4*4096, vec));
    for (unsigned i=0;i<4;++i) assert(vec[i] == 1);
    assert(vec[4] == 9);
    assert(!munmap(p+8192, 4096));
    assert(call(p, 4*4096, vec) == -LPR_LINUX_ENOMEM);
    assert(call(p+8192, 4096, vec) == -LPR_LINUX_ENOMEM);
    assert(call(p, 4096, NULL) == -LPR_LINUX_EFAULT);
    assert(call(p, 4096, p+4096) == -LPR_LINUX_EFAULT);
    assert(call(p, 4096, p+8192) == -LPR_LINUX_EFAULT);
    assert(call(p, 8192, (void *)UINT64_MAX) == -LPR_LINUX_EFAULT);
    assert(call(p, 8192, (void *)0x7fffffffffff) == -LPR_LINUX_EFAULT);
    char *out = mmap(NULL,8192,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(out != MAP_FAILED && !mprotect(out+4096,4096,PROT_READ));
    assert(call(p,8192,out+4095) == -LPR_LINUX_EFAULT && out[4095] == 1);
    assert(!munmap(out,8192));
    assert(!munmap(p,8192) && !munmap(p+12288,4096));
    assert(call(p,4096,vec) == -LPR_LINUX_ENOMEM);
    const char *tmp = getenv("MINCORE_FILE");
    assert(tmp);
    int fd = open(tmp,O_RDWR|O_CREAT|O_TRUNC,0600);
    assert(fd >= 0 && !ftruncate(fd,8192));
    p = mmap(NULL,8192,PROT_READ,MAP_SHARED,fd,0);
    assert(p != MAP_FAILED && !call(p,8192,vec));
    assert(!munmap(p,8192) && !close(fd) && !unlink(tmp));
    p = mmap(NULL,4097ull*4096,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(p != MAP_FAILED);
    unsigned char large[4098]; large[4097]=9;
    unsigned before=queries;
    assert(!call(p,4097ull*4096,large) && queries == before+2);
    for (unsigned i=0;i<4097;++i) assert(large[i] == 1);
    assert(large[4097] == 9 && !munmap(p,4097ull*4096));
    assert(!lpr_mincore_fault_target(13,2,(uintptr_t)lpr_mincore_store_byte));
    assert(!lpr_mincore_fault_target(14,0,(uintptr_t)lpr_mincore_store_byte));
    assert(!lpr_mincore_fault_target(14,18,(uintptr_t)lpr_mincore_store_byte));
    assert(!lpr_mincore_fault_target(14,2,(uintptr_t)main));
    puts("mincore: 境界・未マップ・部分マップ・munmap・PROT_NONE・file・EFAULT・fault限定・分割 PASS");
}
