/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../userland/termd/src/vt_backend.c"
static unsigned char shared[4096], image_bytes[16];
static unsigned peer_gone[512],process_gone[512],closed[512];
static unsigned opens,closes,releases;
static uint64_t sent_correlation;
static int initial_ready=1,next_error,active_notice;
static unsigned active_offset,active_closed,notices;
static struct pacha_ipc_msg async_packet;

int filed_client_load_optional_module_image_limited(pacha_fd_t fd,const char *path,const char *name,size_t limit,struct filed_client_module_image *out)
{ (void)path;(void)name;(void)limit;assert(fd==240);*out=(struct filed_client_module_image){.data=image_bytes,.size=sizeof(image_bytes)};return 0; }
int filed_client_load_module_image_limited(pacha_fd_t fd,const char *path,const char *name,size_t limit,struct filed_client_module_image *out)
{ return filed_client_load_optional_module_image_limited(fd,path,name,limit,out); }
void filed_client_release_module_image(struct filed_client_module_image *image) { *image=(struct filed_client_module_image){0}; }
int pacha_ipc_channel_create(struct pacha_ipc_channel_pair *pair,uint64_t rights,uint32_t flags)
{ (void)rights;(void)flags;*pair=(struct pacha_ipc_channel_pair){.a=60,.b=61};return 0; }
pacha_fd_t pacha_vmo_create(uint64_t size,uint64_t rights,uint32_t flags)
{ (void)rights;(void)flags;assert(size==4096);return 62; }
void *pacha_mmap(pacha_fd_t fd,uint64_t size,uint64_t prot,uint64_t flags,uint64_t offset)
{ (void)prot;(void)flags;(void)offset;assert(fd==62 && size==4096);return shared; }
int pacha_munmap(void *p,uint64_t size) { assert(p==shared && size==4096);return 0; }
int pacha_fd_close(pacha_fd_t fd) { assert(fd>=16 && fd<512);closed[fd]++;return 0; }
int gpud_native_launch_prepare(struct gpud_native_launch *launch,const struct gpud_launch_request *request)
{ assert(request->blob_count==2 && request->grant_count==2 && request->load_bias==0x40000000);launch->process.fd=63;return 0; }
int gpud_native_launch_start(struct gpud_native_launch *launch,uint64_t generation)
{ assert(launch->process.fd==63 && generation==1);return 0; }
int gpud_native_launch_abort(struct gpud_native_launch *launch,uint64_t generation)
{ (void)launch;(void)generation;assert(0);return 0; }
int pacha_ipc_send(pacha_fd_t fd,const struct pacha_ipc_msg *message)
{ if(fd!=60) { assert(fd==111 || fd==112); notices++; return 0; } sent_correlation=message->word0;return 0; }
int pacha_ipc_recv_wait(pacha_fd_t fd,struct pacha_ipc_msg *message,uint64_t timeout)
{
    assert(fd==60 && timeout==UINT64_C(5000000000));
    if(initial_ready) { initial_ready=0;message->word0=sizeof(struct kobox_vt_request);return 0; }
    if(async_packet.word2) { *message=async_packet; async_packet=(struct pacha_ipc_msg){0}; return 0; }
    struct kobox_vt_request *r=(void*)shared;
    *message=(struct pacha_ipc_msg){.word0=sent_correlation,.word1=(uint64_t)(int64_t)next_error};
    if(next_error) { next_error=0;return 0; }
    if(r->operation==KOBOX_VT_OPEN_ACTIVE) { r->terminal=0; active_offset=0; }
    else if(r->operation==KOBOX_VT_CLOSE_ACTIVE) active_closed++;
    else if(r->operation==KOBOX_VT_SEEK_ACTIVE) { assert(r->command==0); active_offset=r->argument; }
    else if(r->operation==KOBOX_VT_READ_ACTIVE) {
        const char text[]="tty2\n";
        unsigned n=r->argument<5-active_offset?r->argument:5-active_offset;
        memcpy(r->data,text+active_offset,n); active_offset+=n; r->argument=n;
    }
    else if(r->operation==KOBOX_VT_POLL_ACTIVE) r->argument=0xa;
    else if(r->operation==KOBOX_VT_OPEN) { if(!r->terminal) r->terminal=1;opens++; }
    else if(r->operation==KOBOX_VT_CLOSE) closes++;
    else if(r->operation==KOBOX_VT_RELEASE) { assert(r->process);releases++; }
    else {
        assert(r->operation==KOBOX_VT_IOCTL && r->process);
        if(r->command==0x5413) { uint16_t size[4]={25,80,0,0};memcpy(r->data,size,sizeof(size)); }
        if(r->command==0x5414) { uint16_t size[4];memcpy(size,r->data,sizeof(size));assert(size[0]==40 && size[1]==120); }
    }
    return 0;
}
int pacha_ipc_recv(pacha_fd_t fd,struct pacha_ipc_msg *message)
{
    assert(fd==60);
    if(!async_packet.word2) return PACHA_ERR_EMPTY;
    *message=async_packet;async_packet=(struct pacha_ipc_msg){0};return 0;
}
long pacha_fd_poll(struct pacha_pollfd *fds,uint64_t count)
{ assert(count==1);fds[0].revents=(peer_gone[fds[0].fd]||process_gone[fds[0].fd])?PACHA_FD_EVENT_HANGUP:0;return fds[0].revents?1:0; }
int pacha_fd_get_info(pacha_fd_t fd,struct pacha_fd_info *info)
{
    *info=(struct pacha_fd_info){.kind=fd>=200?PACHA_FD_KIND_CHANNEL:PACHA_FD_KIND_PROCESS,
        .rights=PACHA_FD_RIGHT_INSPECT|PACHA_FD_RIGHT_WAIT|PACHA_FD_RIGHT_POLL|PACHA_FD_RIGHT_CLOSE};
    return 0;
}
long pacha_syscall2(uint64_t number,uint64_t fd,uint64_t result)
{
    assert(number==PACHA_PROCESS_SYSCALL_WAIT && fd>=200 && fd<512);
    if(!process_gone[fd]) return PACHA_SYSCALL_ERR_NOT_READY;
    *(struct gpud_process_exit*)(uintptr_t)result=(struct gpud_process_exit){.state=GPUD_PROCESS_EXITED};return 0;
}
int pacha_service_wait_add(struct pacha_service_wait_set *set,pacha_fd_t fd,uint32_t events)
{ (void)set;assert(fd>=16 && events);return 0; }
int filedfs_call(pacha_fd_t endpoint,kb2_fs_request_t *request,const char *path,const char *second,const void *data,size_t length,void *output,size_t cap,kb2_fs_response_t *response,const pacha_fd_t *source,size_t sources,pacha_fd_t *reply,size_t *replies)
{
    (void)second;(void)data;(void)length;(void)output;(void)cap;(void)source;(void)sources;(void)reply;(void)replies;
    assert(endpoint==240 && !strcmp(path,"/dev/tty1") && request->opcode==KB2_FILESYSTEM_OP_MKNODAT && request->length==0x401);
    *response=(kb2_fs_response_t){0};return 0;
}
long pacha_syscall3(uint64_t number,uint64_t fd,uint64_t a,uint64_t b)
{
    assert(number==PACHA_IPC_SYSCALL_NOTIFY_WAIT && fd==60 && !a && !b);
    if(!active_notice) return PACHA_ERR_NOT_READY;
    active_notice=0; return 0;
}
static void active_test(void)
{
    termd_open_request_t open={0};
    uint64_t handle,result;
    assert(!termd_vt_dispatch(TERMD_OP_OPEN_VT_ACTIVE,&open,111,&handle));
    assert(handle&TERMD_VT_ACTIVE_HANDLE_BIT);
    termd_handle_request_t h={.handle=handle};
    assert(!termd_vt_dispatch(TERMD_OP_HANDLE_DUP,&h,112,&result) && result==handle);
    async_packet=(struct pacha_ipc_msg){.word2=85,.word3=12};
    termd_io_request_t io={.handle=handle,.length=2};
    assert(!termd_vt_dispatch(TERMD_OP_HANDLE_READ,&io,-1,&result) && result==2 && !memcmp(io.data,"tt",2));
    uint64_t signal_pid; uint32_t signal;
    assert(termd_vt_signal_peek(&signal_pid,&signal) && signal_pid==85 && signal==12);
    termd_vt_signal_ack(signal_pid,signal);
    io.length=8;
    assert(!termd_vt_dispatch(TERMD_OP_HANDLE_READ,&io,-1,&result) && result==3 && !memcmp(io.data,"y2\n",3));
    assert(!termd_vt_dispatch(TERMD_OP_HANDLE_READ,&io,-1,&result) && !result);
    assert(!termd_vt_dispatch(TERMD_OP_HANDLE_SEEK,&h,-1,&result) && !result);
    assert(!termd_vt_dispatch(TERMD_OP_HANDLE_READ,&io,-1,&result) && result==5);
    assert(termd_vt_dispatch(TERMD_OP_HANDLE_IOCTL,&h,-1,&result)==-ENOTTY);
    active_notice=1;termd_vt_reap();assert(notices==2);
    active_notice=1;termd_vt_reap();assert(notices==2); /* coalesce pending wakeups */
    termd_poll_request_t poll={.handle=handle,.events=2};
    assert(!termd_vt_dispatch(TERMD_OP_HANDLE_POLL,&poll,-1,&result) && poll.revents==0xa);
    active_notice=1;termd_vt_reap();assert(notices==4);
    peer_gone[111]=1;termd_vt_reap();assert(!active_closed);
    peer_gone[112]=1;termd_vt_reap();assert(active_closed==1 && index_of(handle)<0);
    open.flags=1;
    assert(termd_vt_dispatch(TERMD_OP_OPEN_VT_ACTIVE,&open,111,&handle)==-EACCES);
}
int main(void)
{
    uint64_t handle=0,result=0;
    termd_open_request_t open={.tty={.process_id=10,.session_id=10,.pgrp_id=10},.pts_index=1};
    assert(!termd_vt_dispatch(TERMD_OP_OPEN_VT,&open,100,&handle) && handle && opens==1);
    termd_ioctl_request_t io={.tty=open.tty,.handle=handle,.request=0x540e};
    assert(termd_vt_dispatch(TERMD_OP_HANDLE_IOCTL,&io,101,&result)==-EPERM); /* channel is not an observer */
    assert(!termd_vt_dispatch(TERMD_OP_HANDLE_IOCTL,&io,200,&result));
    io.request=0x5413;
    assert(!termd_vt_dispatch(TERMD_OP_HANDLE_IOCTL,&io,-1,&result) && io.result0==25 && io.result1==80);
    io.request=0x5414;io.arg0=40;io.arg1=120;
    assert(!termd_vt_dispatch(TERMD_OP_HANDLE_IOCTL,&io,-1,&result));
    io.request=0x540e;
    termd_handle_request_t query={.tty={.session_id=10}};
    assert(!termd_vt_dispatch(TERMD_OP_SESSION_QUERY,&query,-1,&result) && result==0x401 && query.arg1==10);
    io.tty=(termd_tty_context_t){.process_id=11,.session_id=11,.pgrp_id=11};
    assert(termd_vt_dispatch(TERMD_OP_HANDLE_IOCTL,&io,201,&result)==-EPERM && session(11,0)==VT_SESSIONS);
    io.tty.process_id=50;io.request=0x4b3a;io.arg0=1;
    assert(!termd_vt_dispatch(TERMD_OP_HANDLE_IOCTL,&io,202,&result));
    assert(controllers[1].process==50);
    process_gone[202]=1;termd_vt_reap();
    assert(releases==1 && closed[202]==1 && !controllers[1].process);
    assert(!termd_vt_dispatch(TERMD_OP_SESSION_QUERY,&query,-1,&result) && result==0x401);
    io.tty.process_id=51;
    assert(!termd_vt_dispatch(TERMD_OP_HANDLE_IOCTL,&io,203,&result));
    process_gone[200]=1;termd_vt_reap();
    assert(releases==2 && closed[203]==1 && closed[200]==1);
    assert(!termd_vt_dispatch(TERMD_OP_SESSION_QUERY,&query,-1,&result) && !result);
    async_packet=(struct pacha_ipc_msg){.word2=51,.word3=10};termd_vt_reap();
    uint64_t pid;uint32_t signal;
    assert(termd_vt_signal_peek(&pid,&signal) && pid==51 && signal==10);
    termd_vt_signal_ack(pid,signal);assert(!termd_vt_signal_peek(&pid,&signal));
    peer_gone[100]=1;termd_vt_reap();assert(closes==1 && index_of(handle)<0);
    active_test();
    unsigned before=opens;next_error=-EIO;
    assert(termd_vt_dispatch(TERMD_OP_OPEN_VT,&open,110,&result)==-EIO && opens==before);
    puts("VT backend: observer validation, ctty exclusion, controller/session exit, signals during RPC, leases, failed open, VT active read/seek and notifications PASS");
}
