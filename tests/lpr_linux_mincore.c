#define _GNU_SOURCE
#include <sys/mman.h>
#include <errno.h>
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
int main(int argc, char **argv)
{
    assert(argc==2);
    unsigned char v[4]={9,9,9,9};
    char *p=mmap(0,12288,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(p!=MAP_FAILED);
    assert(mincore(p+1,0,v)==-1 && errno==EINVAL);
    assert(!mincore(p,0,0));
    assert(!mincore(0,0,0));
    assert(mincore(0,4096,v)==-1 && errno==ENOMEM && v[0]==9);
    assert(mincore((void*)4096,4096,v)==-1 && errno==ENOMEM);
    assert(mincore((void*)0xff000,8192,v)==-1 && errno==ENOMEM);
    assert(!mincore(p,4097,v) && v[0]==1 && v[1]==1 && v[2]==9);
    assert(mincore(p,SIZE_MAX,v)==-1 && errno==ENOMEM);
    assert(!mprotect(p+4096,4096,PROT_NONE));
    assert(!mincore(p,8192,v));
    assert(mincore(p,4096,(void*)0)==-1 && errno==EFAULT);
    assert(mincore(p,4096,(void*)(p+4096))==-1 && errno==EFAULT);
    assert(!munmap(p+8192,4096));
    assert(mincore(p,12288,v)==-1 && errno==ENOMEM);
    assert(mincore(p+8192,4096,v)==-1 && errno==ENOMEM);
    assert(mincore(p,4096,(void*)(p+8192))==-1 && errno==EFAULT);
    assert(!munmap(p,8192));
    assert(mincore(p,4096,v)==-1 && errno==ENOMEM);
    int fd=open(argv[1],O_RDWR|O_CREAT|O_TRUNC,0600);
    assert(fd>=0 && !ftruncate(fd,8192));
    p=mmap(0,8192,PROT_READ,MAP_SHARED,fd,0);
    assert(p!=MAP_FAILED && !mincore(p,8192,v));
    assert(!munmap(p,8192) && !close(fd) && !unlink(argv[1]));
    puts("実機 mincore: 内部低位VMA除外/境界/切上げ/overflow/PROT_NONE/部分マップ/munmap/file/vec EFAULT PASS");
}
