/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../userland/personality/linux/runtime/lpr_tty/runtime.c"
static unsigned held,attempts,sleeps,interrupt;
static unsigned char page_bytes[TERMD_PAGE_BYTES];
static lpr_tty_backend_t tty_record={.active=1,.handle=7};
int lpr_linux_tty_fd_active(uint64_t fd) { return fd==3; }
lpr_tty_backend_t *lpr_tty_backend(uint64_t fd) { assert(fd==3);return &tty_record; }
pacha_fd_t lpr_create_tty_wire_page(void **out) { assert(!held);held=1;*out=page_bytes;return 70; }
void lpr_destroy_tty_wire_page(pacha_fd_t fd,void *page) { assert(fd==70 && page==page_bytes && held);held=0; }
void *lpr_termd_payload(void *page) { return (char*)page+PACHA_SERVICE_HEADER_BYTES; }
void *lpr_memset(void *p,int c,size_t n) { return memset(p,c,n); }
void *lpr_memcpy(void *p,const void *q,size_t n) { return memcpy(p,q,n); }
void lpr_fill_termd_caller(uint64_t *s,uint64_t *p,uint64_t *g) { *s=*p=*g=1; }
void lpr_fill_termd_signal_state(uint64_t *s,uint64_t *i) { *s=*i=0; }
int64_t lpr_tty_open_peer(uint64_t fd,uint64_t flags) { (void)fd;(void)flags;return -1; }
int64_t lpr_termd_call_with_fd(uint32_t op,pacha_fd_t fd,void *page,uint32_t bytes,pacha_fd_t attachment,uint64_t *result)
{
    assert(held && op==TERMD_OP_HANDLE_IOCTL && fd==70 && bytes==sizeof(termd_ioctl_request_t) && attachment==-1);
    termd_ioctl_request_t *r=lpr_termd_payload(page);*result=0;
    if(r->request==0x4b3b) { int mode=0;memcpy(r->data,&mode,4);return 0; }
    assert(r->request==0x5607);
    if(r->arg0>63) return -LPR_LINUX_ENXIO;
    return ++attempts<3 ? -LPR_LINUX_EAGAIN : 0;
}
int64_t lpr_pacha_nanosleep(const struct pachaos_timespec *req)
{
    assert(!held && !req->tv_sec && req->tv_nsec==100000000);
    /* Reproduce a second thread opening/querying a console while another
     * thread is in VT_WAITACTIVE, using the same shared RPC page. */
    int mode=-1;assert(!lpr_tty_ioctl(3,0x4b3b,(uintptr_t)&mode) && mode==0);
    sleeps++;return interrupt ? -LPR_LINUX_EINTR : 0;
}
lpr_state_t lpr_state;
int64_t lpr_termd_call(uint32_t op,pacha_fd_t fd,void *page,uint32_t bytes,uint64_t *result)
{ (void)page;assert(op==TERMD_OP_SIGNAL_TAKE && fd==70 && held && bytes==sizeof(termd_signal_request_t));*result=0;return 0; }
int64_t lpr_supervisor_kill_pid(int32_t pid,uint32_t sig,uint64_t *delivered) { (void)pid;(void)sig;(void)delivered;assert(0);return -1; }
void lpr_linux_queue_signal(uint32_t sig) { (void)sig;assert(0); }
uint64_t lpr_linux_signal_bit(uint32_t sig) { return UINT64_C(1)<<(sig-1); }
int lpr_linux_default_signal_ignored(uint32_t sig) { (void)sig;return 0; }
int64_t lpr_pacha_syscall2(uint64_t n,uint64_t a,uint64_t b) { (void)n;(void)a;(void)b;assert(0);return 0; }
int64_t lpr_pacha_status_to_errno(int64_t status) { return status; }
int64_t lpr_pacha_syscall4(uint64_t a,uint64_t b,uint64_t c,uint64_t d,uint64_t e) { (void)a;(void)b;(void)c;(void)d;(void)e;assert(0);return -1; }
int64_t lpr_close_native_fd_if_open(uint64_t fd) { (void)fd;assert(0);return -1; }
pacha_fd_t lpr_create_standalone_wire_page(void **page) { (void)page;assert(0);return -1; }
void lpr_destroy_standalone_wire_page(pacha_fd_t fd,void *page) { (void)fd;(void)page;assert(0); }
int64_t lpr_process_client_service_session(uint32_t op,uint64_t *counter,
    int64_t (*convert)(int64_t),uint64_t token,pacha_fd_t fd,void *page,uint64_t *session,pacha_fd_t *cap)
{ (void)op;(void)counter;(void)convert;(void)token;(void)fd;(void)page;(void)session;(void)cap;assert(0);return -1; }
int main(void)
{
    assert(!lpr_tty_ioctl(3,0x5607,1) && attempts==3 && sleeps==2 && !held);
    assert(lpr_tty_ioctl(3,0x5607,64)==-LPR_LINUX_ENXIO && sleeps==2 && !held);
    attempts=0;interrupt=1;
    assert(lpr_tty_ioctl(3,0x5607,2)==-LPR_LINUX_EINTR && !held);
    puts("VT wait: RPC page released, concurrent ioctl, invalid VT and interruption PASS");
}
