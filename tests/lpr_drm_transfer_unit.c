#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../userland/personality/linux/runtime/lpr_filed_internal.h"
#include <unixd/transfer.h>
/* Execute the actual export, import validation and reconstruction branches. */
static unsigned duplicated, leased;
void *lpr_memset(void *p,int c,size_t n) {return memset(p,c,n);}
int lpr_native_fd_info(uint64_t fd, struct pacha_fd_info *out) {
 assert(fd >= 16); *out=(struct pacha_fd_info){.rights=PACHA_FD_RIGHT_DUP|PACHA_FD_RIGHT_TRANSFER};return 1;
}
int64_t lpr_pacha_status_to_errno(int64_t v) {return v;}
int64_t lpr_pacha_syscall4(uint64_t op,uint64_t fd,uint64_t cmd,uint64_t min,uint64_t rights) {
 assert(op==PACHA_FD_SYSCALL_FCNTL && cmd==PACHA_FD_FCNTL_DUP && min==16);
 assert(fd>=16 && rights==(PACHA_FD_RIGHT_DUP|PACHA_FD_RIGHT_TRANSFER));return 40+duplicated++;
}
int64_t lpr_close_native_fd_if_open(uint64_t fd) {(void)fd;return 0;}
int64_t lpr_pacha_syscall3(uint64_t op,uint64_t ptr,uint64_t rights,uint64_t flags) {
 assert(op==PACHAOS_SYSCALL_IPC_CHANNEL_CREATE);(void)rights;(void)flags;
 uint64_t *pair=(void *)(uintptr_t)ptr;pair[0]=30;pair[1]=31;return 0;
}
int64_t lpr_pacha_syscall1(uint64_t op,uint64_t fd) {(void)op;(void)fd;return 0;}
int64_t lpr_drm_transfer_dup_handle(uint64_t handle,pacha_fd_t lease,uint64_t *out) {
 assert(lease==31);*out=handle;++leased;return 0;
}
#define LPR_LINUX_EMSGSIZE 90
#include "drm_transfer_actual.inc"
int main(void) {
 const unsigned kinds[]={LPR_DRM_NODE_RENDER,LPR_DRM_NODE_PRIMARY,LPR_DRM_NODE_UDMABUF};
 for(unsigned i=0;i<3;++i) {
  lpr_drm_backend_t source={.active=1,.node_kind=kinds[i],.handle=123,
   .flags=LPR_LINUX_O_RDWR|LPR_LINUX_O_CLOEXEC,.wait_fd.raw=20,.lease_fd.raw=21};
  for(unsigned hop=0;hop<3;++hop) {
   lpr_fd_pin_t pin={.ops_id=LPR_FD_OPS_DRM,.state=&source,.effective_rights=LPR_FD_RIGHT_STAT};
   struct unix_transfer_item item;pacha_fd_t caps[2];uint32_t count;
   assert(!prepare(&pin,&item,caps,2,&count) && count==2);
   assert(item.flags==LPR_LINUX_O_RDWR);
   lpr_drm_backend_t received={0};
   assert(!stage(&item,caps,&received));
   assert(received.node_kind==kinds[i] && received.handle==source.handle);
   assert(received.wait_fd.raw==caps[0] && received.lease_fd.raw==caps[1]);
   assert(received.reserved1&LPR_BACKEND_TRANSFER_LEASE);
   struct unix_transfer_item forged=item;forged.provider_data=3;
   lpr_drm_backend_t untouched={0};
   assert(stage(&forged,caps,&untouched)==-LPR_LINUX_EINVAL && !untouched.active);
   forged.provider_data=256;
   assert(stage(&forged,caps,&untouched)==-LPR_LINUX_EINVAL && !untouched.active);
   source=received;
  }
 }
 assert(leased==3 && duplicated==15);
 puts("LPR DRM SCM: primary/render/UDMABUF, repeated forwarding, invalid kind rejection PASS");
}
