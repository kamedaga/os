#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../userland/personality/linux/runtime/lpr_pipe/io.c"
#include "../userland/personality/linux/runtime/lpr_unix/socket.h"
#include <netd/ipc_protocol.h>
#define LPR_LINUX_AF_NETLINK 16
lpr_state_t lpr_state;
static lpr_socket_backend_t original, replacement;
static unsigned live, released, rpc_calls;
static int invalid, wrong_kind, page_error, rpc_error;
static netd_poll_t reply;
int lpr_fd_table_pin(lpr_fd_table_t *t,lpr_linux_fd_t fd,lpr_fd_pin_t *p) {
 (void)t;assert(fd==8);if(invalid)return -9;
 *p=(lpr_fd_pin_t){.fd=fd,.ops_id=wrong_kind?LPR_FD_OPS_PIPE:LPR_FD_OPS_SOCKET,.state=&original};live++;return 0;
}
void lpr_fd_unpin(const lpr_fd_pin_t *p){assert(p->state==&original&&live==1);live--;released++;}
void *lpr_memset(void *p,int c,size_t n){return memset(p,c,n);}
static pacha_fd_t lpr_netd_create_page(void **p){assert(live==1);if(page_error)return -12;*p=&reply;return 20;}
static void lpr_netd_destroy_page(pacha_fd_t fd,void *p){assert(live==1&&fd==20&&p==&reply);}
static int64_t lpr_netlink_readiness(lpr_socket_backend_t *s,uint32_t e,struct unix_poll_sequence *q){(void)e;(void)q;assert(s==&original&&live==1);return 1;}
static int64_t lpr_netd_call(uint64_t op,pacha_fd_t fd,uint64_t w,uint64_t *result){
 (void)op;(void)w;assert(live==1&&fd==20&&reply.handle==123);rpc_calls++;
 /* Model close+reuse during IPC. The pin retains original while slot 8 now
  * names a different endpoint; applying the reply must not touch that slot. */
 replacement.last_error=77;reply.error=5;reply.revents=8;*result=8;return rpc_error?-5:0;
}
#include "actual.inc"
int main(void){
 uint32_t events=0;original.active=1;original.handle=123;
 assert(lpr_linux_socket_poll_one(8,1,&events)==0&&events==8);
 assert(original.last_error==5&&replacement.last_error==77&&released==1&&!live);
 invalid=1;assert(lpr_linux_socket_poll_one(8,1,&events)==-9&&!live);invalid=0;
 wrong_kind=1;assert(lpr_linux_socket_poll_one(8,1,&events)==-9&&!live);wrong_kind=0;
 page_error=1;assert(lpr_linux_socket_poll_one(8,1,&events)==-12&&!live);page_error=0;
 rpc_error=1;assert(lpr_linux_socket_poll_one(8,1,&events)==-5&&!live);rpc_error=0;
 original.domain=16;assert(lpr_linux_socket_poll_one(8,1,&events)==0&&events==1&&!live);
 assert(rpc_calls==2&&released==5);puts("SOCKET_POLL_LIFETIME_PASS close/reuse across RPC, error and netlink pin release");
}
