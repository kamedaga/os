/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "../userland/personality/linux/runtime/lpr_vfs/proc.c"

int lpr_memcmp(const void *a,const void *b,size_t n) { return memcmp(a,b,n); }
int lpr_strcmp(const char *a, const char *b) { return strcmp(a, b); }
void *lpr_memset(void *p, int c, size_t n) { return memset(p, c, n); }
void *lpr_memcpy(void *p, const void *q, size_t n) { return memcpy(p, q, n); }
size_t lpr_strnlen(const char *p, size_t n) { return strnlen(p, n); }
int64_t lpr_linux_getpid(void) { return 42; }
static uint64_t tty_test_device,tty_test_group;
static char stat_capture[2048];
static size_t stat_size;
int64_t lpr_tty_session_info(uint64_t sid,uint64_t *device,uint64_t *group,uint64_t *ready)
{
    assert(sid==11); *device=tty_test_device; *group=tty_test_group; *ready=1; return 0;
}
int64_t lpr_linux_write(uint64_t fd,uint64_t buffer,uint64_t size,unsigned *wait)
{
    (void)wait; assert(fd==37 && stat_size+size<sizeof(stat_capture));
    memcpy(stat_capture+stat_size,(void*)(uintptr_t)buffer,size);
    stat_size+=size; stat_capture[stat_size]=0; return size;
}
static uint64_t clock_mono=10000000000ull,clock_busy[2]={2000000000ull,3000000000ull};
int64_t lpr_pacha_clock_gettime(uint64_t id,struct pachaos_timespec *out)
{
    uint64_t ns;
    if(id==PACHAOS_CLOCK_MONOTONIC) ns=clock_mono;
    else if(id==PACHAOS_CLOCK_REALTIME) ns=clock_mono+1000000000000ull;
    else if(id>=PACHAOS_CLOCK_CPU_EXECUTION_BASE && id<PACHAOS_CLOCK_CPU_EXECUTION_BASE+2) ns=clock_busy[id-PACHAOS_CLOCK_CPU_EXECUTION_BASE];
    else return -LPR_LINUX_EINVAL;
    out->tv_sec=ns/1000000000ull;out->tv_nsec=ns%1000000000ull;return 0;
}
static void measured_resources_test(void)
{
    unsigned wait=0;stat_size=0;
    assert(!lpr_proc_write_stat_for_cpus(37,2,&wait));
    assert(strstr(stat_capture,"cpu 500 0 0 1500 0 0 0 0 0 0\n"));
    assert(strstr(stat_capture,"cpu0 200 0 0 800"));assert(strstr(stat_capture,"cpu1 300 0 0 700"));
    assert(strstr(stat_capture,"btime 1000\n"));assert(!strstr(stat_capture,"procs_running 1"));
    clock_mono+=2000000000ull;clock_busy[0]+=1000000000ull;clock_busy[1]+=1000000000ull;stat_size=0;
    assert(!lpr_proc_write_stat_for_cpus(37,2,&wait));assert(strstr(stat_capture,"cpu 700 0 0 1700"));
    assert(lpr_proc_write_stat_for_cpus(37,3,&wait)==-LPR_LINUX_EINVAL);
    lprs_process_query_t info={.ppid=7,.pgrp=12,.sid=11,.resource_valid=15,.execution_ns=1230000000ull,
        .thread_count=3,.started_monotonic_ns=10000000000ull,.virtual_bytes=16777216,.resident_ram_bytes=2097152};
    tty_test_device=0;stat_size=0;assert(!lpr_proc_write_pid_stat(37,42,&info,&wait));
    char *tail=strrchr(stat_capture,')');assert(tail);char state;unsigned long long fields[49];
    assert(sscanf(tail+2,"%c",&state)==1);char *cursor=tail+4;
    for(unsigned i=0;i<49;i++){char *next;fields[i]=strtoull(cursor,&next,10);assert(next!=cursor);cursor=next;}
    assert(fields[10]==123);assert(fields[16]==3);assert(fields[18]==1000);assert(fields[19]==16777216);assert(fields[20]==512);
    stat_size=0;assert(!lpr_proc_write_pid_statm(37,&info,&wait));assert(!strcmp(stat_capture,"4096 512 0 0 0 0 0\n"));
    info.resource_valid=0;assert(lpr_proc_write_pid_stat(37,42,&info,&wait)==-LPR_LINUX_EAGAIN);
    assert(lpr_proc_write_pid_statm(37,&info,&wait)==-LPR_LINUX_EAGAIN);
}
static void controlling_terminal_test(void)
{
    lprs_process_query_t info={.ppid=7,.pgrp=12,.sid=11,.resource_valid=PACHAOS_TASK_USAGE_CPU_VALID|PACHAOS_TASK_USAGE_THREADS_VALID,.thread_count=1};
    strcpy(info.comm,"console-test");
    tty_test_device=0x401; tty_test_group=12; stat_size=0;
    unsigned wait=0;
    assert(!lpr_proc_write_pid_stat(37,42,&info,&wait));
    assert(strstr(stat_capture," R 7 12 11 1025 12 0 0 0 0 0 "));
    tty_test_device=0; stat_size=0;
    assert(!lpr_proc_write_pid_stat(37,42,&info,&wait));
    assert(strstr(stat_capture," R 7 12 11 0 -1 0 0 0 0 0 "));
}
static void task_comm_limit_test(void)
{
    lprs_process_query_t info={.ppid=7,.pgrp=12,.sid=11,.resource_valid=PACHAOS_TASK_USAGE_CPU_VALID|PACHAOS_TASK_USAGE_THREADS_VALID,.thread_count=1};
    strcpy(info.comm,"startplasma-wayland");
    strcpy(info.cmdline,"/usr/bin/startplasma-wayland");
    unsigned wait=0;
    stat_size=0;
    assert(!lpr_proc_write_pid_stat(37,42,&info,&wait));
    assert(strstr(stat_capture,"42 (startplasma-way) R 7 12 11 "));
    /* Konsole searches for the closing parenthesis within 16 characters
     * from the start of comm. A longer name leaves its parser at -1 and
     * repeats the same field forever. Check that consumer's actual bound. */
    const char *name=strchr(stat_capture,'(')+1;
    const char *end=memchr(name,')',16);
    assert(end && end-name==15);
    stat_size=0;
    assert(!lpr_proc_write_pid_comm(37,&info,&wait));
    assert(!strcmp(stat_capture,"startplasma-way\n"));
    stat_size=0;
    assert(!lpr_proc_write_pid_status(37,42,&info,&wait));
    assert(strstr(stat_capture,"Name:\tstartplasma-way\n"));
    stat_size=0;
    assert(!lpr_proc_write_pid_cmdline(37,&info,&wait));
    assert(stat_size==strlen(info.cmdline)+1 && !strcmp(stat_capture,info.cmdline));
    /* The supervisor's internal diagnostic name is preserved. */
    assert(!strcmp(info.comm,"startplasma-wayland"));
    info.comm[0]=0; stat_size=0;
    assert(!lpr_proc_write_pid_comm(37,&info,&wait));
    assert(!strcmp(stat_capture,"unknown\n"));
}
int lpr_supervisor_read_environ(uint64_t pid, uint64_t offset, uint64_t *generation,
    void *buffer, uint64_t capacity, uint64_t *length)
{
    (void)offset;(void)buffer;(void)capacity;*generation=1;*length=0;
    return pid==42 || pid==43 ? 0 : pid==77 || pid==44 ? -LPR_LINUX_EACCES : -LPR_LINUX_ESRCH;
}
int lpr_supervisor_query_process(uint64_t pid, lprs_process_query_t *out)
{
    if (pid != 42 && pid != 43 && pid != 44 && pid != 77) return -LPR_LINUX_ESRCH;
    out->pid = pid;
    if (pid == 77) out->run_state = LPRS_PROCESS_RUN_STATE_ZOMBIE;
    return 0;
}
int lpr_supervisor_query_process_resources(uint64_t pid, lprs_process_query_t *out)
{
    return lpr_supervisor_query_process(pid,out);
}
int64_t lpr_linux_memfd_create(uint64_t name, uint64_t flags)
{
    assert(!strcmp((const char *)(uintptr_t)name, "probe"));
    assert(flags == LPR_LINUX_MFD_ALLOW_SEALING);
    return 37;
}
lpr_state_t lpr_state;
static uint64_t directory_offset;
static unsigned char live_fds[16];
uint64_t lpr_filed_control_offset(uint64_t fd) { (void)fd;return directory_offset; }
void lpr_filed_control_set_offset(uint64_t fd,uint64_t value) { (void)fd;directory_offset=value; }
int lpr_control_fd_active(uint64_t fd) { return fd<sizeof(live_fds) && live_fds[fd]; }
uint16_t lpr_dirent_reclen(uint64_t n) { return (uint16_t)((19+n+1+7)&~7ull); }
uint8_t lpr_dtype_from_mode(uint64_t mode) { return (uint8_t)((mode>>12)&15); }
size_t lpr_strlen(const char *s) { return strlen(s); }
static void proc_fd_listing_test(void)
{
    unsigned char bytes[128];lpr_fd_table_capacity=16;live_fds[0]=live_fds[3]=live_fds[15]=1;
    assert(lpr_proc_fd_getdents(4,0,16)==-LPR_LINUX_EFAULT);
    assert(lpr_proc_fd_getdents(4,(uintptr_t)bytes,23)==-LPR_LINUX_EINVAL && !directory_offset);
    assert(lpr_proc_fd_getdents(4,(uintptr_t)bytes,48)==48 && directory_offset==2);
    assert(!strcmp((char *)bytes+19,".") && !strcmp((char *)bytes+24+19,".."));
    assert(lpr_proc_fd_getdents(4,(uintptr_t)bytes,24)==24 && !strcmp((char *)bytes+19,"0"));
    live_fds[0]=0; /* Removal before the cookie cannot shift or skip FD 3. */
    assert(lpr_proc_fd_getdents(4,(uintptr_t)bytes,24)==24 && !strcmp((char *)bytes+19,"3"));
    assert(bytes[18]==10 && directory_offset==17);
    assert(lpr_proc_fd_getdents(4,(uintptr_t)bytes,sizeof(bytes))==24 && !strcmp((char *)bytes+19,"15"));
    assert(!lpr_proc_fd_getdents(4,(uintptr_t)bytes,sizeof(bytes)));
    directory_offset=0;assert(lpr_proc_fd_getdents(4,(uintptr_t)bytes,24)==24 && !strcmp((char *)bytes+19,"."));
}
static const char *relative_base = "/proc";
int64_t lpr_dir_handle_for(uint64_t fd,const char *path,uint64_t *out)
{ (void)path; if(fd!=9 && fd!=(uint64_t)-100) return -LPR_LINUX_EBADF; *out=77;return 0; }
int64_t lpr_filed_handle_path(uint64_t handle,char *out,uint64_t capacity,int cwd)
{ assert(handle==77 && !cwd); size_t n=strlen(relative_base); if(n>capacity)return -LPR_LINUX_ERANGE;memcpy(out,relative_base,n);return n; }
static void relative_proc_test(void)
{
 char out[256];
 assert(!lpr_proc_relative_path((uint64_t)-100,"stat",out) && !strcmp(out,"/proc/stat"));
 assert(!lpr_proc_relative_path(9,"./42/stat",out) && !strcmp(out,"/proc/42/stat"));
 relative_base="/proc/42";
 assert(!lpr_proc_relative_path(9,"../stat",out) && !strcmp(out,"/proc/stat"));
 assert(!lpr_proc_relative_path(9,"../../etc/passwd",out) && !strcmp(out,"/etc/passwd"));
 relative_base="/process";assert(lpr_proc_relative_path(9,"stat",out));
 relative_base="/tmp";assert(lpr_proc_relative_path(9,"stat",out));
 relative_base="/proc";assert(lpr_proc_relative_path(8,"stat",out));
 char longpath[300];memset(longpath,'a',299);longpath[299]=0;
 assert(lpr_proc_relative_path(9,longpath,out));
}
int main(void)
{
    relative_proc_test();
    measured_resources_test();
    controlling_terminal_test();
    task_comm_limit_test();
    proc_fd_listing_test();
    const char *paths[] = {"/proc/cpuinfo", "/proc/meminfo", "/proc/stat",
        "/proc/mounts", "/proc/version"};
    for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i) {
        int64_t status = 999;
        assert(lpr_linux_proc_snapshot_access(paths[i], 0, 0, &status) && !status);
        assert(lpr_linux_proc_snapshot_access(paths[i], 4, 0x200, &status) && !status);
        assert(lpr_linux_proc_snapshot_access(paths[i], 4, 0x1100, &status) && !status);
        assert(lpr_linux_proc_snapshot_access(paths[i], 2, 0, &status) && status == -LPR_LINUX_EACCES);
        assert(lpr_linux_proc_snapshot_access(paths[i], 1, 0, &status) && status == -LPR_LINUX_EACCES);
        assert(lpr_linux_proc_snapshot_access(paths[i], 8, 0, &status) && status == -LPR_LINUX_EINVAL);
        assert(lpr_linux_proc_snapshot_access(paths[i], 4, 0x80000000, &status) && status == -LPR_LINUX_EINVAL);
    }
    int64_t status = 999;
    assert(!lpr_linux_proc_snapshot_access("/proc/absent", 4, 0, &status) && status == 999);
    assert(!lpr_linux_proc_snapshot_access("/proc/cpuinfo/child", 4, 0, &status));
    assert(!lpr_linux_proc_snapshot_access("/file", 4, 0, &status));
    assert(lpr_proc_snapshot_create("probe", LPR_LINUX_O_RDONLY | LPR_LINUX_O_NOCTTY) == 37);
    assert(lpr_proc_snapshot_create("probe", LPR_LINUX_O_WRONLY) == -LPR_LINUX_EACCES);
    assert(lpr_proc_snapshot_create("probe", LPR_LINUX_O_DIRECTORY) == -LPR_LINUX_EINVAL);
    uint64_t pid = 0;
    assert(lpr_linux_proc_pid_directory("/proc/self", &pid, &status) && pid == 42 && !status);
    assert(lpr_linux_proc_pid_directory("/proc/42/", &pid, &status) && pid == 42 && !status);
    assert(lpr_linux_proc_pid_directory("/proc/77", &pid, &status) && pid == 77 && !status);
    assert(lpr_linux_proc_pid_directory("/proc/99", &pid, &status) && status == -LPR_LINUX_ENOENT);
    assert(!lpr_linux_proc_pid_directory("/proc/42/stat", &pid, &status));
    assert(!lpr_linux_proc_pid_directory("/proc/self/fd/3", &pid, &status));
    assert(!lpr_linux_proc_pid_directory("/proc/42suffix", &pid, &status));
    assert(lpr_linux_proc_snapshot_access("/proc/42/environ",4,0,&status) && !status);
    assert(lpr_linux_proc_snapshot_access("/proc/77/environ",4,0,&status) && status==-LPR_LINUX_EACCES);
    assert(lpr_linux_proc_snapshot_access("/proc/99/environ",4,0,&status) && status==-LPR_LINUX_ENOENT);
    char target[8] = {0};
    assert(lpr_linux_proc_readlink("/proc/self", target, sizeof(target), &status));
    assert(status == 2 && !memcmp(target, "42", 2));
    assert(lpr_linux_proc_readlink("/proc/self", target, 1, &status) && status == 1 && target[0] == '4');
    assert(lpr_linux_proc_root_path("/proc/self/root", &status) && !status);
    assert(lpr_linux_proc_root_path("/proc/43/root", &status) && !status);
    assert(lpr_linux_proc_root_path("/proc/44/root", &status) && status == -LPR_LINUX_EACCES);
    assert(lpr_linux_proc_root_path("/proc/77/root", &status) && status == -LPR_LINUX_ENOENT);
    assert(lpr_linux_proc_root_path("/proc/999/root", &status) && status == -LPR_LINUX_ENOENT);
    assert(!lpr_linux_proc_root_path("/proc/43suffix/root", &status));
    assert(!lpr_linux_proc_root_path("/proc/43/root-other", &status));
    assert(lpr_linux_proc_readlink("/proc/43/root", target, sizeof(target), &status) && status == 1 && target[0] == '/');
    puts("proc snapshots: metadata-open flags, existence/read access, denied writes/exec and filesystem fallthrough PASS");
}
