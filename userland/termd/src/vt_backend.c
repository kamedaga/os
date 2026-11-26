/* SPDX-License-Identifier: MIT */
#include "vt_backend.h"
#include "filed_client/module_image.h"
#include "filed_client/client.h"
#include "../../gpud/launch_native.h"
#include "../../../kobox2/linux-sandbox/kobox/boot/vt_service.h"
#include <pacha/ipc.h>
#include <pacha/launch.h>
#include <pacha/syscall.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>

enum { VT_FILES = 64, VT_LEASES = 128, VT_SESSIONS = 128 };
static struct gpud_native_launch worker;
static pacha_fd_t channel = -1, page_fd = -1;
static struct kobox_vt_request *page;
static uint64_t sequence, correlation;
static int worker_error;
static struct { uint64_t token; unsigned terminal, refs; } files[VT_FILES];
static struct { uint64_t token; pacha_fd_t fd; unsigned pending; } leases[VT_LEASES];
static struct { uint64_t sid, pgrp; unsigned terminal; pacha_fd_t owner; } sessions[VT_SESSIONS];
static struct { uint64_t process; pacha_fd_t owner; } controllers[64];
static struct { uint64_t process, mask; } pending_signals[64];

static int signal_packet(const struct pacha_ipc_msg *message)
{
    if(message->word0 || !message->word2 || message->word2>UINT32_MAX ||
        !message->word3 || message->word3>64) return -EPROTO;
    for(unsigned i=0;i<64;i++) if(!pending_signals[i].process ||
        pending_signals[i].process==message->word2) {
        pending_signals[i].process=message->word2;
        pending_signals[i].mask|=UINT64_C(1)<<(message->word3-1);
        return 0;
    }
    return -ENOBUFS;
}
int termd_vt_signal_peek(uint64_t *process,uint32_t *signal)
{
    for(unsigned i=0;i<64;i++) if(pending_signals[i].process && pending_signals[i].mask) {
        *process=pending_signals[i].process;
        *signal=__builtin_ctzll(pending_signals[i].mask)+1;
        return 1;
    }
    return 0;
}
void termd_vt_signal_ack(uint64_t process,uint32_t signal)
{
    for(unsigned i=0;i<64;i++) if(pending_signals[i].process==process) {
        pending_signals[i].mask&=~(UINT64_C(1)<<(signal-1));
        if(!pending_signals[i].mask) pending_signals[i].process=0;
        return;
    }
}
static int observer_valid(pacha_fd_t fd)
{
    struct pacha_fd_info info;
    uint64_t required=PACHA_FD_RIGHT_WAIT|PACHA_FD_RIGHT_INSPECT|PACHA_FD_RIGHT_POLL|PACHA_FD_RIGHT_CLOSE;
    return fd>=16 && !pacha_fd_get_info(fd,&info) &&
        info.kind==PACHA_FD_KIND_CHANNEL && info.rights==required;
}
static int observer_exited(pacha_fd_t fd)
{
    if(fd<16) return 0;
    struct pacha_pollfd state={.fd=fd,.events=PACHA_FD_EVENT_HANGUP};
    return pacha_fd_poll(&state,1)>0 && (state.revents&PACHA_FD_EVENT_HANGUP);
}

static int start(void)
{
    if (worker_error) return worker_error;
    if (channel >= 16) return 0;
    struct filed_client_module_image image = {0}, core = {0};
    int error = filed_client_load_optional_module_image_limited(240,
        "/usr/lib/kobox/termd-vt.elf", "termd-vt", 64u << 20, &image);
    if (error) return error;
    error = filed_client_load_module_image_limited(240,
        "/usr/lib/kobox/termd-vt.so", "termd-vt-core", 64u << 20, &core);
    struct pacha_ipc_channel_pair pair = {.a=-1,.b=-1};
    if (!error) error = pacha_ipc_channel_create(&pair,
        PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_CLOSE | PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_SEND |
        PACHA_FD_RIGHT_RECV | PACHA_FD_RIGHT_WAIT | PACHA_FD_RIGHT_POLL, 0);
    if (!error) {
        page_fd = pacha_vmo_create(4096, PACHA_FD_RIGHT_TRANSFER | PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_CLOSE |
            PACHA_FD_RIGHT_MAP_READ | PACHA_FD_RIGHT_MAP_WRITE, 0);
        if (page_fd < 16) error = -ENOMEM;
    }
    if (!error) {
        page = pacha_mmap(page_fd, 4096, PACHA_PROT_READ | PACHA_PROT_WRITE,
            PACHA_MMAP_SHARED, 0);
        if (!page) error = -ENOMEM;
    }
    const struct kobox_vt_boot boot = {.size=sizeof(boot),
        .core_address=KOBOX_VT_CORE_ADDRESS,.core_size=core.size};
    const struct gpud_launch_blob blobs[] = {
        {&boot,sizeof(boot),KOBOX_VT_BOOT_ADDRESS},
        {core.data,core.size,KOBOX_VT_CORE_ADDRESS},
    };
    const struct pacha_process_fd_grant grants[] = {
        PACHA_LAUNCH_GRANT(pair.b,KOBOX_VT_CHANNEL_FD,PACHA_LAUNCH_SERVER | PACHA_FD_RIGHT_SEND),
        PACHA_LAUNCH_GRANT(page_fd,KOBOX_VT_PAGE_FD,
            PACHA_FD_RIGHT_MAP_READ | PACHA_FD_RIGHT_MAP_WRITE | PACHA_FD_RIGHT_INSPECT | PACHA_FD_RIGHT_CLOSE),
    };
    const struct gpud_launch_request launch = {.generation=1,
        .load_bias=0x40000000,.stack_address=0x45000000,.stack_size=1u<<20,
        .image=image.data,.image_size=image.size,.blobs=blobs,.blob_count=2,
        .grants=grants,.grant_count=2};
    if (!error) error = gpud_native_launch_prepare(&worker, &launch);
    if (!error) error = gpud_native_launch_start(&worker, 1);
    filed_client_release_module_image(&core);
    filed_client_release_module_image(&image);
    if (pair.b >= 16) pacha_fd_close(pair.b);
    if (!error) {
        struct pacha_ipc_msg ready = {0};
        error = pacha_ipc_recv_wait(pair.a, &ready, UINT64_C(5000000000));
        if (!error && ready.word0 != sizeof(*page)) error = -EPROTO;
    }
    if (error) {
        if (pair.a >= 16) pacha_fd_close(pair.a);
        if (page) { pacha_munmap(page,4096); page=NULL; }
        if (page_fd >= 16) { pacha_fd_close(page_fd); page_fd=-1; }
        if (worker.process.fd) (void)gpud_native_launch_abort(&worker,1);
        worker_error=error;
        return error;
    }
    channel = pair.a;
    return 0;
}

static void active_notify(void)
{
    for (unsigned i=0; i<VT_LEASES; i++)
        if ((leases[i].token & TERMD_VT_ACTIVE_HANDLE_BIT) && !leases[i].pending) {
            const struct pacha_ipc_msg message={.word0=0x5454594556454e54ull};
            if (!pacha_ipc_send(leases[i].fd, &message)) leases[i].pending=1;
        }
}
static void active_drain(void)
{
    if (channel>=16 && !pacha_syscall3(PACHA_IPC_SYSCALL_NOTIFY_WAIT,channel,0,0))
        active_notify();
}

static int rpc(struct kobox_vt_request *request)
{
    int error = start();
    if (error) { worker_error=error; return error; }
    memcpy(page,request,sizeof(*page));
    struct pacha_ipc_msg msg = {.word0=++correlation}, reply = {0};
    error = pacha_ipc_send(channel,&msg);
    while (!error) {
        active_drain();
        error = pacha_ipc_recv_wait(channel,&reply,UINT64_C(5000000000));
        if (error==PACHA_ERR_NOT_READY) { error=0; continue; }
        if (error || reply.word0==correlation) break;
        error=signal_packet(&reply);
    }
    if (error) { worker_error=error; return error; }
    memcpy(request,page,sizeof(*request));
    return (int)(int64_t)reply.word1;
}

static int index_of(uint64_t token)
{
    for (unsigned i=0;i<VT_FILES;i++) if (files[i].token==token && token) return i;
    return -1;
}
static int release(uint64_t token)
{
    int i=index_of(token);
    if (i<0) return -EBADF;
    if (--files[i].refs) return 0;
    struct kobox_vt_request r={.operation=(token & TERMD_VT_ACTIVE_HANDLE_BIT) ?
        KOBOX_VT_CLOSE_ACTIVE : KOBOX_VT_CLOSE,.terminal=files[i].terminal};
    int error=rpc(&r);
    if (!error) memset(&files[i],0,sizeof(files[i]));
    else files[i].refs=1;
    return error;
}
static int attach(uint64_t token,pacha_fd_t fd)
{
    for(unsigned i=0;i<VT_LEASES;i++) if(!leases[i].token) {
        leases[i].token=token; leases[i].fd=fd; return 0;
    }
    return -EMFILE;
}
static int release_controller(unsigned terminal)
{
    if(!controllers[terminal].process) return 0;
    struct kobox_vt_request r={.operation=KOBOX_VT_RELEASE,.terminal=terminal,
        .process=controllers[terminal].process};
    int error=rpc(&r);
    if(error) return error;
    pacha_fd_close(controllers[terminal].owner);
    memset(&controllers[terminal],0,sizeof(controllers[terminal]));
    return 0;
}
void termd_vt_reap(void)
{
    active_drain();
    if(channel>=16 && !worker_error) for(;;) {
        struct pacha_ipc_msg message={0};
        int status=pacha_ipc_recv(channel,&message);
        if(status==PACHA_ERR_EMPTY || status==PACHA_ERR_NOT_READY) break;
        if(status || signal_packet(&message)) { worker_error=-EIO; break; }
    }
    for(unsigned i=1;i<64;i++)
        if(controllers[i].process && observer_exited(controllers[i].owner))
            (void)release_controller(i);
    for(unsigned i=0;i<VT_SESSIONS;i++) if(sessions[i].sid && observer_exited(sessions[i].owner)) {
        if(release_controller(sessions[i].terminal)) continue;
        pacha_fd_close(sessions[i].owner);
        memset(&sessions[i],0,sizeof(sessions[i]));
    }
    for(unsigned i=0;i<VT_LEASES;i++) if(leases[i].token && leases[i].fd>=16) {
        struct pacha_pollfd p={.fd=leases[i].fd,.events=PACHA_FD_EVENT_HANGUP};
        if(pacha_fd_poll(&p,1)>0 && (p.revents&PACHA_FD_EVENT_HANGUP)) {
            (void)release(leases[i].token); pacha_fd_close(leases[i].fd);
            memset(&leases[i],0,sizeof(leases[i]));
        }
    }
}
size_t termd_vt_wait_fds(pacha_fd_t *fds,size_t capacity)
{
    size_t count=0;
    for(unsigned i=0;i<VT_LEASES && count<capacity;i++)
        if(leases[i].token && leases[i].fd>=16) fds[count++]=leases[i].fd;
    return count;
}
int termd_vt_add_wait_sources(struct pacha_service_wait_set *set)
{
    int error=0;
    if(channel>=16 && !worker_error)
        error=pacha_service_wait_add(set,channel,PACHA_FD_EVENT_READABLE|PACHA_FD_EVENT_HANGUP);
    for(unsigned i=0;!error && i<VT_SESSIONS;i++) if(sessions[i].owner>=16)
        error=pacha_service_wait_add(set,sessions[i].owner,PACHA_FD_EVENT_HANGUP);
    for(unsigned i=1;!error && i<64;i++) if(controllers[i].owner>=16)
        error=pacha_service_wait_add(set,controllers[i].owner,PACHA_FD_EVENT_HANGUP);
    return error;
}

static unsigned session(uint64_t sid,int create)
{
    for(unsigned i=0;i<VT_SESSIONS;i++) if(sessions[i].sid==sid && sid) return i;
    if(create && sid) for(unsigned i=0;i<VT_SESSIONS;i++) if(!sessions[i].sid) {
        sessions[i].sid=sid; return i;
    }
    return VT_SESSIONS;
}

int termd_vt_dispatch(uint64_t op,void *payload,pacha_fd_t attachment,uint64_t *result)
{
    termd_tty_context_t *caller=payload;
    if(op==TERMD_OP_SESSION_QUERY) {
        unsigned s=session(caller->session_id,0);
        *result=s<VT_SESSIONS ? (4u<<8)|sessions[s].terminal : 0;
        ((termd_handle_request_t*)payload)->arg0=channel>=16;
        ((termd_handle_request_t*)payload)->arg1=s<VT_SESSIONS?sessions[s].pgrp:0;
        return 0;
    }
    if(op==TERMD_OP_OPEN_CTTY) {
        unsigned s=session(caller->session_id,0);
        if(s==VT_SESSIONS) return -ENXIO;
        ((termd_open_request_t*)payload)->pts_index=sessions[s].terminal;
        op=TERMD_OP_OPEN_VT;
    }
    if (op==TERMD_OP_OPEN_VT_ACTIVE) {
        termd_open_request_t *open=payload;
        if (attachment<16) return -EINVAL;
        if ((open->flags&3) || (open->flags&01000)) return -EACCES;
        if (open->flags&0200000) return -ENOTDIR;
        if ((open->flags&0300)==0300) return -EEXIST;
        unsigned i;
        for(i=0;i<VT_FILES;i++) if(!files[i].token) break;
        if(i==VT_FILES) return -EMFILE;
        struct kobox_vt_request r={.operation=KOBOX_VT_OPEN_ACTIVE};
        int error=rpc(&r);
        if(error) return error;
        files[i].token=TERMD_VT_HANDLE_BIT|TERMD_VT_ACTIVE_HANDLE_BIT|++sequence;
        files[i].terminal=r.terminal; files[i].refs=1;
        error=attach(files[i].token,attachment);
        if(error) { (void)release(files[i].token); return error; }
        *result=files[i].token;
        return 0;
    }
    if(op==TERMD_OP_OPEN_VT) {
        termd_open_request_t *open=payload;
        if(attachment<16 || open->pts_index>63) return -EINVAL;
        unsigned i;
        for(i=0;i<VT_FILES;i++) if(!files[i].token) break;
        if(i==VT_FILES) return -EMFILE;
        struct kobox_vt_request r={.operation=KOBOX_VT_OPEN,.terminal=open->pts_index};
        int error=rpc(&r);
        if(error) return error;
        char path[32];
        snprintf(path,sizeof(path),"/dev/tty%u",(unsigned)open->pts_index);
        kb2_fs_request_t node={.opcode=KB2_FILESYSTEM_OP_MKNODAT,
            .mode=0020600,.length=(4u<<8)|open->pts_index};
        kb2_fs_response_t response;
        error=filedfs_call(240,&node,path,NULL,NULL,0,NULL,0,&response,NULL,0,NULL,NULL);
        if(!error && response.result<0 && response.result!=-EEXIST) error=response.result;
        if(error) {
            struct kobox_vt_request close={.operation=KOBOX_VT_CLOSE,.terminal=r.terminal};
            (void)rpc(&close); return error;
        }
        files[i].token=TERMD_VT_HANDLE_BIT|++sequence;
        files[i].terminal=r.terminal; files[i].refs=1;
        error=attach(files[i].token,attachment);
        if(error) { (void)release(files[i].token); return error; }
        *result=files[i].token;
        return 0;
    }
    termd_handle_request_t *h=payload;
    int i=index_of(h->handle);
    if(i<0) return -EBADF;
    if(op==TERMD_OP_HANDLE_CLOSE) return release(h->handle);
    if(op==TERMD_OP_HANDLE_DUP) {
        if(attachment>=16) {
            int error=attach(h->handle,attachment);
            if(error) return error;
        }
        files[i].refs++; *result=h->handle; return 0;
    }
    if (h->handle & TERMD_VT_ACTIVE_HANDLE_BIT) {
        struct kobox_vt_request r={.terminal=files[i].terminal};
        if (op==TERMD_OP_HANDLE_READ) {
            termd_io_request_t *io=payload;
            r.operation=KOBOX_VT_READ_ACTIVE;
            r.argument=io->length<sizeof(r.data)?io->length:sizeof(r.data);
            int error=rpc(&r);
            if(error) return error;
            if(r.argument>sizeof(r.data)) return -EPROTO;
            memcpy(io->data,r.data,r.argument); *result=r.argument;
            return 0;
        }
        if (op==TERMD_OP_HANDLE_SEEK) {
            r.operation=KOBOX_VT_SEEK_ACTIVE; r.argument=h->arg0; r.command=h->arg1;
            int error=rpc(&r);
            if(!error) *result=r.argument;
            return error;
        }
        if (op==TERMD_OP_HANDLE_POLL) {
            for(unsigned j=0;j<VT_LEASES;j++)
                if(leases[j].token==h->handle) leases[j].pending=0;
            r.operation=KOBOX_VT_POLL_ACTIVE;
            int error=rpc(&r);
            if(!error) ((termd_poll_request_t*)payload)->revents=r.argument &
                (((termd_poll_request_t*)payload)->events | TERMD_POLLERR | TERMD_POLLHUP);
            return error;
        }
        return op==TERMD_OP_HANDLE_WRITE ? -EBADF : -ENOTTY;
    }
    if(op==TERMD_OP_HANDLE_POLL) {
        ((termd_poll_request_t*)payload)->revents=TERMD_POLLOUT;
        return 0;
    }
    if(op!=TERMD_OP_HANDLE_IOCTL) return -EOPNOTSUPP;
    termd_ioctl_request_t *io=payload;
    unsigned s=session(caller->session_id,0);
    if(io->request==0x540e) { /* TIOCSCTTY: termd owns native Linux sessions. */
        if(caller->process_id!=caller->session_id || !observer_valid(attachment)) return -EPERM;
        if(s<VT_SESSIONS && sessions[s].terminal && sessions[s].terminal!=files[i].terminal) return -EPERM;
        for(unsigned j=0;j<VT_SESSIONS;j++)
            if(sessions[j].sid && sessions[j].sid!=caller->session_id &&
                sessions[j].terminal==files[i].terminal) return -EPERM;
        s=session(caller->session_id,1);
        if(s==VT_SESSIONS) return -ENOMEM;
        sessions[s].terminal=files[i].terminal; sessions[s].pgrp=caller->pgrp_id;
        if(sessions[s].owner>=16) pacha_fd_close(sessions[s].owner);
        sessions[s].owner=attachment;
        return 0;
    }
    if(io->request==0x540f) { io->result0=s<VT_SESSIONS?sessions[s].pgrp:0; return 0; }
    int changes_control=io->request==0x5602 || io->request==0x4b3a ||
        io->request==0x4b45 || io->request==0x4b51;
    if(changes_control && !observer_valid(attachment)) return -EPERM;
    struct kobox_vt_request r={.operation=KOBOX_VT_IOCTL,.terminal=files[i].terminal,
        .command=io->request,.argument=io->arg0,.process=caller->process_id};
    memcpy(r.data,io->data,sizeof(r.data));
    if(io->request==0x5414) {
        uint16_t winsize[4]={(uint16_t)io->arg0,(uint16_t)io->arg1,0,0};
        memcpy(r.data,winsize,sizeof(winsize));
    }
    int error=rpc(&r);
    if(!error) {
        memcpy(io->data,r.data,sizeof(r.data));
        if(io->request==0x5413) {
            uint16_t winsize[4];
            memcpy(winsize,r.data,sizeof(winsize));
            io->result0=winsize[0]; io->result1=winsize[1];
        }
        if(changes_control) {
            unsigned n=files[i].terminal;
            if(controllers[n].owner>=16) pacha_fd_close(controllers[n].owner);
            controllers[n].process=caller->process_id;
            controllers[n].owner=attachment;
            if(io->request==0x5602 && io->data[0]==0) {
                pacha_fd_close(controllers[n].owner);
                memset(&controllers[n],0,sizeof(controllers[n]));
            }
        }
    }
    return error;
}
