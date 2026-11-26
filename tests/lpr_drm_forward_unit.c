#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../userland/personality/linux/runtime/lpr_filed_internal.h"
#include <unixd/transfer.h>
#include <inputd/event_ring.h>
/* Exercise the actual export/close branches. This broker has neither a GPU nor an input endpoint. */
void *lpr_memset(void *p,int c,size_t n) {return memset(p,c,n);}
static unsigned object[128],references[4],next_fd=16,fail_object;
static const uint64_t rights=PACHA_FD_RIGHT_DUP|PACHA_FD_RIGHT_TRANSFER|PACHA_FD_RIGHT_CLOSE;
int lpr_native_fd_info(uint64_t fd,struct pacha_fd_info *out) {
 if(fd>=128 || !object[fd])return 0;
 *out=(struct pacha_fd_info){.kind=object[fd]==3?PACHA_FD_KIND_VMO:PACHA_FD_KIND_CHANNEL,.rights=rights|(object[fd]==3?PACHA_FD_RIGHT_MAP_READ:0)};return 1;
}
int64_t lpr_pacha_status_to_errno(int64_t n) {return n>0?-n:n;}
int64_t lpr_pacha_syscall4(uint64_t n,uint64_t fd,uint64_t cmd,uint64_t min,uint64_t mask) {
 assert(n==PACHA_FD_SYSCALL_FCNTL && cmd==PACHA_FD_FCNTL_DUP && min==16 && mask==(rights|(object[fd]==3?PACHA_FD_RIGHT_MAP_READ:0)));
 assert(fd<128 && object[fd]);
 if(fail_object==object[fd])return PACHA_SYSCALL_ERR_ALLOC;
 assert(next_fd<90);object[next_fd]=object[fd];++references[object[fd]];return next_fd++;
}
int64_t lpr_close_native_fd_if_open(uint64_t fd) {
 assert(fd<128 && object[fd]);assert(references[object[fd]]);
 --references[object[fd]];object[fd]=0;return 0;
}
int64_t lpr_pacha_syscall3(uint64_t n,uint64_t a,uint64_t b,uint64_t c) {
 (void)n;(void)a;(void)b;(void)c;assert(0);return -1;
}
int64_t lpr_pacha_syscall1(uint64_t n,uint64_t a) {(void)n;(void)a;assert(0);return -1;}
int64_t lpr_pacha_syscall2(uint64_t n,uint64_t a,uint64_t b) {(void)n;(void)a;(void)b;assert(0);return -1;}
int64_t lpr_drm_transfer_dup_handle(uint64_t h,pacha_fd_t f,uint64_t *out) {
 (void)h;(void)f;(void)out;assert(0);return -1;
}
int64_t lpr_drm_close_handle(uint64_t h) {(void)h;assert(0);return -1;}
int64_t lpr_input_transfer_dup_handle(uint64_t h,pacha_fd_t f,uint64_t *out) {
 (void)h;(void)f;(void)out;assert(0);return -1;
}
int64_t lpr_input_close_handle(uint64_t h) {(void)h;assert(0);return -1;}
#define LPR_LINUX_EMSGSIZE 90
#include "drm_forward_actual.inc"
static lpr_drm_backend_t forward(lpr_drm_backend_t *from) {
 lpr_fd_pin_t pin={.ops_id=LPR_FD_OPS_DRM,.state=from,.effective_rights=LPR_FD_RIGHT_DUP|LPR_FD_RIGHT_STAT};
 struct unix_transfer_item item; pacha_fd_t caps[2];uint32_t count=0;
 assert(!prepare(&pin,&item,caps,2,&count) && count==2 && item.object==from->handle);
 assert(item.provider==LPR_FD_OPS_DRM && item.rights==pin.effective_rights);
 assert(!(item.flags&LPR_LINUX_O_CLOEXEC));
 return (lpr_drm_backend_t){.handle=item.object,.flags=item.flags,
  .reserved1=LPR_BACKEND_TRANSFER_LEASE,.wait_fd.raw=caps[0],.lease_fd.raw=caps[1]};
}
static lpr_input_backend_t forward_input(lpr_input_backend_t *from) {
 lpr_fd_pin_t pin={.ops_id=LPR_FD_OPS_INPUT,.state=from,.effective_rights=LPR_FD_RIGHT_DUP|LPR_FD_RIGHT_READ};
 struct unix_transfer_item item;pacha_fd_t caps[3];uint32_t count=0;
 assert(!prepare(&pin,&item,caps,3,&count) && count==3);
 assert(item.object==(from->handle|((uint64_t)from->event_index<<56)));
 assert(item.provider==LPR_FD_OPS_INPUT && item.rights==pin.effective_rights);
 assert(!(item.flags&LPR_LINUX_O_CLOEXEC));
 return (lpr_input_backend_t){.handle=from->handle,.event_index=from->event_index,.flags=item.flags,
  .reserved1=LPR_BACKEND_TRANSFER_LEASE,.wait_fd.raw=caps[0],.lease_fd.raw=caps[1],.ring_fd.raw=caps[2]};
}
int main(void) {
 object[90]=1;object[91]=2;references[1]=references[2]=1;
 lpr_drm_backend_t source={.handle=101,.flags=LPR_LINUX_O_RDWR|LPR_LINUX_O_CLOEXEC,
  .reserved1=LPR_BACKEND_TRANSFER_LEASE,.wait_fd.raw=90,.lease_fd.raw=91};
 fail_object=2;
 lpr_fd_pin_t pin={.ops_id=LPR_FD_OPS_DRM,.state=&source};
 struct unix_transfer_item item;pacha_fd_t caps[2];uint32_t count=0;
 assert(prepare(&pin,&item,caps,2,&count)<0 && !count && references[1]==1 && references[2]==1);
 fail_object=0;
 lpr_drm_backend_t middle=forward(&source),last=forward(&middle);
 assert(references[1]==3 && references[2]==3);
 assert(!lpr_ops_drm_close(&source) && references[2]==2);
 assert(!lpr_ops_drm_close(&middle) && references[2]==1);
 assert(!lpr_ops_drm_close(&last) && !references[1] && !references[2]);
 object[90]=1;object[91]=2;object[92]=3;references[1]=references[2]=references[3]=1;
 lpr_input_backend_t input={.handle=102,.event_index=1,.flags=LPR_LINUX_O_RDONLY|LPR_LINUX_O_CLOEXEC,
  .reserved1=LPR_BACKEND_TRANSFER_LEASE,.wait_fd.raw=90,.lease_fd.raw=91,.ring_fd.raw=92};
 pin=(lpr_fd_pin_t){.ops_id=LPR_FD_OPS_INPUT,.state=&input};
 pacha_fd_t input_caps[3];fail_object=2;
 assert(prepare(&pin,&item,input_caps,3,&count)<0 && !count && references[1]==1 && references[2]==1 && references[3]==1);
 fail_object=0;
 lpr_input_backend_t input_middle=forward_input(&input),input_last=forward_input(&input_middle);
 assert(references[1]==3 && references[2]==3 && references[3]==3);
 assert(!lpr_ops_input_close(&input) && references[2]==2);
 assert(!lpr_ops_input_close(&input_middle) && references[2]==1);
 assert(!lpr_ops_input_close(&input_last) && !references[1] && !references[2] && !references[3]);
 puts("DRM/input forwarding without global device clients: same lease, ring, rollback and last-close lifetime PASS");
}
