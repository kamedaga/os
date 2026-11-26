#define _GNU_SOURCE
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/inotify.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <poll.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"CGROUP_FAIL line=%d expr=%s errno=%d %s\n",__LINE__,#x,errno,strerror(errno)); exit(1); } } while (0)
static void text(int fd, char *out, size_t capacity)
{
    CHECK(lseek(fd,0,SEEK_SET)==0);
    ssize_t n=read(fd,out,capacity-1);CHECK(n>=0);out[n]=0;
}
static void membership(const char *expected)
{
    int fd=open("/proc/self/cgroup",O_RDONLY);CHECK(fd>=0);
    char b[1024];ssize_t n=read(fd,b,sizeof(b)-1);CHECK(n>0);b[n]=0;
    char wanted[1024];snprintf(wanted,sizeof(wanted),"0::%s\n",expected);
    CHECK(!strcmp(b,wanted));CHECK(!close(fd));
}
int main(int argc,char **argv)
{
    setbuf(stdout,NULL);setbuf(stderr,NULL);
    if (argc==4 && !strcmp(argv[1],"--exec")) {
        int fd=atoi(argv[2]);struct statfs fs;CHECK(!fstatfs(fd,&fs) && fs.f_type==0x63677270);
        membership(argv[3]);puts("CGROUP_EXEC_PASS");return 0;
    }
    puts("CGROUP_START");
    struct statfs fs;CHECK(!statfs("/sys/fs/cgroup/",&fs) && fs.f_type==0x63677270);
    int root=open("/sys/fs/cgroup",O_RDONLY|O_DIRECTORY);CHECK(root>=0);
    char name[64],path[256],relative[256];snprintf(name,sizeof(name),"test-%ld",(long)getpid());
    snprintf(path,sizeof(path),"/sys/fs/cgroup/%s",name);snprintf(relative,sizeof(relative),"/%s/work",name);
    CHECK(!mkdirat(root,name,0755));CHECK(mkdirat(root,name,0755)<0 && errno==EEXIST);
    int parent=openat(root,name,O_RDONLY|O_DIRECTORY);CHECK(parent>=0);
    CHECK(!mkdirat(parent,"work",0755));
    int group=openat(parent,"work",O_RDONLY|O_DIRECTORY);CHECK(group>=0);
    int procs=openat(group,"cgroup.procs",O_RDWR);CHECK(procs>=0);
    int events=openat(group,"cgroup.events",O_RDONLY);CHECK(events>=0);
    int controllers=openat(group,"cgroup.controllers",O_RDONLY);CHECK(controllers>=0);
    char b[2048];CHECK(read(controllers,b,sizeof(b))==0);CHECK(!close(controllers));
    int control=openat(group,"cgroup.subtree_control",O_RDWR);CHECK(control>=0);
    CHECK(write(control,"+memory",7)<0 && errno==ENOENT);CHECK(!close(control));
    CHECK(unlinkat(parent,"work",AT_REMOVEDIR)==0);
    struct stat old;CHECK(!fstat(group,&old) && old.st_nlink==0);
    CHECK(!mkdirat(parent,"work",0755));
    CHECK(openat(group,"cgroup.procs",O_RDONLY)<0 && errno==ENODEV);
    CHECK(read(procs,b,sizeof(b))<0 && errno==ENODEV);
    CHECK(!close(group));CHECK(!close(procs));CHECK(!close(events));
    group=openat(parent,"work",O_RDONLY|O_DIRECTORY);CHECK(group>=0);
    struct stat current;CHECK(!fstat(group,&current) && current.st_ino!=old.st_ino);
    procs=openat(group,"cgroup.procs",O_RDWR);events=openat(group,"cgroup.events",O_RDONLY);CHECK(procs>=0 && events>=0);
    text(events,b,sizeof(b));CHECK(strstr(b,"populated 0\n"));
    int notify=inotify_init1(IN_NONBLOCK|IN_CLOEXEC);CHECK(notify>=0);
    char event_path[512];snprintf(event_path,sizeof(event_path),"%s/work/cgroup.events",path);
    CHECK(inotify_add_watch(notify,event_path,IN_MODIFY)>=0);
    char pid[32];int length=snprintf(pid,sizeof(pid),"%ld",(long)getpid());
    struct iovec pieces[2]={{pid,1},{pid+1,(size_t)length-1}};
    CHECK(writev(procs,pieces,2)==length);membership(relative);
    CHECK(unlinkat(parent,"work",AT_REMOVEDIR)<0 && errno==EBUSY);
    struct pollfd poller={.fd=events,.events=POLLPRI};CHECK(poll(&poller,1,1000)==1 && (poller.revents&POLLPRI));
    int ep=epoll_create1(EPOLL_CLOEXEC);CHECK(ep>=0);
    struct epoll_event watch={.events=EPOLLPRI,.data.u64=123};CHECK(!epoll_ctl(ep,EPOLL_CTL_ADD,events,&watch));
    struct epoll_event ready;CHECK(epoll_wait(ep,&ready,1,1000)==1 && ready.data.u64==123);
    text(events,b,sizeof(b));CHECK(strstr(b,"populated 1\n"));poller.revents=0;
    CHECK(!poll(&poller,1,0));
    poller=(struct pollfd){.fd=notify,.events=POLLIN};CHECK(poll(&poller,1,1500)==1);
    CHECK(read(notify,b,sizeof(b))>=16);
    /* Exec receives the actual cgroup description, including its native VMO. */
    pid_t child=fork();CHECK(child>=0);
    if (!child) {
        char fd[24];snprintf(fd,sizeof(fd),"%d",group);
        execl(argv[0],argv[0],"--exec",fd,relative,(char *)NULL);perror("exec");_exit(90);
    }
    int status;CHECK(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
    int gates[2];CHECK(!pipe(gates));child=fork();CHECK(child>=0);
    if (!child) { close(gates[1]);CHECK(read(gates[0],b,1)==1);_exit(0); }
    CHECK(!close(gates[0]));
    int root_procs=openat(root,"cgroup.procs",O_WRONLY);CHECK(root_procs>=0);
    CHECK(write(root_procs,"0",1)==1);membership("/");
    text(events,b,sizeof(b));CHECK(strstr(b,"populated 1\n"));
    CHECK(write(gates[1],"x",1)==1);CHECK(!close(gates[1]));
    poller=(struct pollfd){.fd=events,.events=POLLPRI};CHECK(poll(&poller,1,1500)==1 && (poller.revents&POLLPRI));
    text(events,b,sizeof(b));CHECK(strstr(b,"populated 0\n"));
    CHECK(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
    /* A directory listing and its dup share a position; seek rewinds it. */
    int alias=dup(group);CHECK(alias>=0);char entries[1024];
    CHECK(syscall(SYS_getdents64,group,entries,sizeof(entries))>0);
    CHECK(syscall(SYS_getdents64,alias,entries,sizeof(entries))==0);
    CHECK(lseek(alias,0,SEEK_SET)==0 && syscall(SYS_getdents64,group,entries,sizeof(entries))>0);
    CHECK(!close(alias));
    CHECK(!unlinkat(parent,"work",AT_REMOVEDIR));CHECK(!unlinkat(root,name,AT_REMOVEDIR));
    CHECK(!close(group));CHECK(!close(parent));CHECK(!close(root));CHECK(!close(procs));
    CHECK(!close(events));CHECK(!close(root_procs));CHECK(!close(ep));CHECK(!close(notify));
    puts("CGROUP_PASS hierarchy dirfd stale-fd membership fork exec poll epoll inotify cleanup");
    return 0;
}
