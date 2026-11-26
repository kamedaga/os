#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../userland/personality/linux/runtime/lpr_pipe/io.c"
#include "../userland/personality/linux/runtime/lpr_unix/socket.h"
lpr_state_t lpr_state;
static uint8_t kind, subtype;
static unsigned pins, unpins, calls, batches, live;
static int expected_provider, provider_error, invalid, mixed;
static lpr_pipe_backend_t pipe_state = {.active=1,.native.raw=100};
static lpr_event_backend_t event_state;
static lpr_socket_backend_t socket_state;
void lpr_fd_arrays_init(void) {}
int lpr_fd_table_pin(lpr_fd_table_t *t,lpr_linux_fd_t fd,lpr_fd_pin_t *p) {
 (void)t;pins++;if(invalid)return -9;
 event_state.subtype=subtype;
 *p=(lpr_fd_pin_t){.fd=fd,.ops_id=mixed && fd==9?LPR_FD_OPS_UNIX:kind,.state=kind==LPR_FD_OPS_EVENT?(void *)&event_state:(void *)&pipe_state};live++;return 0;
}
void lpr_fd_unpin(const lpr_fd_pin_t *p) {(void)p;assert(live);live--;unpins++;}
static int64_t provider(int id) {assert(live==(mixed?1u:0u));assert(expected_provider==id);calls++;return provider_error? -9:1;}
#define U32_PROVIDER(name,id) uint32_t name(uint64_t fd,uint32_t events) {(void)fd;(void)events;return (uint32_t)provider(id);}
#define I64_PROVIDER(name,id) int64_t name(uint64_t fd,uint32_t events) {(void)fd;(void)events;return provider(id);}
uint32_t lpr_linux_inotify_poll_events(uint64_t f,uint32_t e,unsigned *w) {(void)f;(void)e;(void)w;return (uint32_t)provider(103);}
uint32_t lpr_linux_eventfd_poll_events(uint64_t f,uint32_t e,unsigned *w) {(void)f;(void)e;(void)w;return (uint32_t)provider(100);}
U32_PROVIDER(lpr_linux_timerfd_poll_events,101)
U32_PROVIDER(lpr_linux_signalfd_poll_events,102)
U32_PROVIDER(lpr_sync_file_poll_events,LPR_FD_OPS_SYNC_FILE)
U32_PROVIDER(lpr_linux_tty_poll_events,LPR_FD_OPS_TTY)
I64_PROVIDER(lpr_drm_poll_events,LPR_FD_OPS_DRM)
I64_PROVIDER(lpr_audio_poll_events,LPR_FD_OPS_AUDIO)
I64_PROVIDER(lpr_input_poll_events,LPR_FD_OPS_INPUT)
I64_PROVIDER(lpr_filed_poll_events,LPR_FD_OPS_FILED)
I64_PROVIDER(lpr_cgroup_poll,LPR_FD_OPS_CGROUP)
int64_t lpr_epoll_poll_events(uint64_t f,uint32_t e,unsigned *w) {(void)f;(void)e;(void)w;return provider(LPR_FD_OPS_EPOLL);}
int64_t lpr_unix_socket_poll(uint64_t f,uint32_t e) {(void)f;(void)e;return provider(LPR_FD_OPS_UNIX);}
static int64_t lpr_linux_socket_poll_one(uint64_t f,uint32_t e,uint32_t *out) {(void)f;(void)e;int64_t s=provider(LPR_FD_OPS_SOCKET);if(s<0)return s;*out=(uint32_t)s;return 0;}
lpr_socket_backend_t *lpr_socket_backend(uint64_t f) {(void)f;return &socket_state;}
int64_t lpr_pacha_syscall2(uint64_t nr,uint64_t raw,uint64_t count) {
 assert(nr==PACHAOS_SYSCALL_FD_POLL);assert(live==count);batches++;
 struct pacha_pollfd *p=(void *)(uintptr_t)raw;
 for(unsigned i=0;i<count;i++){assert(p[i].fd==100);p[i].revents=PACHA_FD_EVENT_READABLE;}
 return (int64_t)count;
}
#include "actual.inc"
static void one(uint8_t k,uint8_t sub,int expected) {
 kind=k;subtype=sub;expected_provider=expected;calls=pins=unpins=0;
 lpr_linux_pollfd_t p={.fd=8,.events=LPR_LINUX_POLLIN};
 assert(lpr_linux_poll_scan(&p,1,1,0)==1 && p.revents==LPR_LINUX_POLLIN);
 assert(pins==1 && unpins==1 && !live);
 assert(calls==(k!=LPR_FD_OPS_DEVICE && k!=LPR_FD_OPS_PIPE));
}
int main(void) {
 for(unsigned s=0;s<4;s++)one(LPR_FD_OPS_EVENT,s,100+s);
 const uint8_t kinds[]={LPR_FD_OPS_CGROUP,LPR_FD_OPS_SYNC_FILE,LPR_FD_OPS_TTY,LPR_FD_OPS_DRM,LPR_FD_OPS_AUDIO,LPR_FD_OPS_INPUT,LPR_FD_OPS_FILED,LPR_FD_OPS_DEVICE,LPR_FD_OPS_EPOLL,LPR_FD_OPS_UNIX,LPR_FD_OPS_SOCKET,LPR_FD_OPS_PIPE};
 for(unsigned i=0;i<sizeof(kinds);i++)one(kinds[i],0,kinds[i]);
 lpr_linux_pollfd_t p={.fd=-1,.events=1,.revents=99};pins=0;
 assert(!lpr_linux_poll_scan(&p,1,1,0) && !pins && !p.revents);
 p.fd=8;invalid=1;
 assert(lpr_linux_poll_scan(&p,1,1,0)==1 && p.revents==LPR_LINUX_POLLNVAL && !live);invalid=0;
 /* A provider noticing close after classification retains its EBADF mapping. */
 kind=LPR_FD_OPS_UNIX;expected_provider=kind;provider_error=1;
 assert(lpr_linux_poll_scan(&p,1,1,0)==1 && p.revents==LPR_LINUX_POLLNVAL && !live);provider_error=0;
 kind=LPR_FD_OPS_PIPE;pins=unpins=batches=0;
 lpr_linux_pollfd_t many[257];for(unsigned i=0;i<257;i++)many[i]=(lpr_linux_pollfd_t){.fd=8,.events=1};
 assert(lpr_linux_poll_scan(many,257,1,0)==257 && pins==257 && unpins==257 && batches==2 && !live);
 /* Pending pipe pins can span another provider's query without a table lock. */
 mixed=1;expected_provider=LPR_FD_OPS_UNIX;pins=unpins=batches=calls=0;
 lpr_linux_pollfd_t interleaved[]={{.fd=8,.events=1},{.fd=9,.events=1},{.fd=-1,.events=1},{.fd=8,.events=1}};
 assert(lpr_linux_poll_scan(interleaved,4,1,0)==3 && pins==3 && unpins==3 && batches==1 && calls==1 && !live);
 puts("POLL_DISPATCH_PASS one classification, all providers/subtypes, invalid/closed FD, retained pipe batches");
}
