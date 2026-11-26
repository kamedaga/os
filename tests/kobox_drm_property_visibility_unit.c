#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t u32;typedef uint64_t u64;
#define U32_MAX UINT32_MAX
#define GFP_KERNEL 0
#define DRM_IOCTL_MODE_OBJ_GETPROPERTIES 1
#define DRM_IOCTL_MODE_GETPROPERTY 2
#define kfree free
struct kobox_linux_drm_file {int owner;};
struct kobox_linux_drm_property_value {u32 property_id;u64 value;};
struct drm_mode_obj_get_properties {u64 props_ptr,prop_values_ptr;u32 count_props,obj_id,obj_type;};
struct drm_mode_get_property {u32 prop_id;char name[32];};
static const char *names[]={"FB_ID","IN_FENCE_FD","CRTC_ID","OUT_FENCE_PTR","WRITEBACK_OUT_FENCE_PTR","rotation"};
static unsigned native_count=6,grow,fail_alloc,fail_property;
static void *kcalloc(size_t n,size_t size,int flags) {(void)flags;return fail_alloc?NULL:calloc(n,size);}
static int check_owner(struct kobox_linux_drm_file *file) {return file->owner?0:-EPERM;}
static int private_ioctl(struct kobox_linux_drm_file *file,unsigned cmd,void *raw) {
 assert(file->owner);
 if(cmd==DRM_IOCTL_MODE_OBJ_GETPROPERTIES) {
  struct drm_mode_obj_get_properties *p=raw;assert(p->obj_id==37 && p->obj_type==0xcc);
  unsigned capacity=p->count_props;p->count_props=native_count;
  if(p->props_ptr && grow){p->count_props=native_count+1;return 0;}
  if(capacity>=native_count && p->props_ptr)
   for(unsigned i=0;i<native_count;i++) {
    ((u32*)(uintptr_t)p->props_ptr)[i]=100+i;
    ((u64*)(uintptr_t)p->prop_values_ptr)[i]=200+i;
   }
  return 0;
 }
 assert(cmd==DRM_IOCTL_MODE_GETPROPERTY);
 struct drm_mode_get_property *p=raw;assert(p->prop_id>=100 && p->prop_id<106);
 if(fail_property)return -EIO;
 strcpy(p->name,names[p->prop_id-100]);return 0;
}
#include "property_visibility_actual.inc"
int main(void) {
 struct kobox_linux_drm_file file={1};u32 count=99;
 struct kobox_linux_drm_property_value out[6]={{0}};
 assert(!kobox_linux_drm_object_properties(&file,37,0xcc,NULL,0,&count) && count==3);
 assert(!kobox_linux_drm_object_properties(&file,37,0xcc,out,1,&count) && count==3);
 assert(out[0].property_id==100 && out[0].value==200 && !out[1].property_id);
 assert(!kobox_linux_drm_object_properties(&file,37,0xcc,out,6,&count) && count==3);
 assert(out[1].property_id==102 && out[1].value==202 && out[2].property_id==105 && out[2].value==205);
 count=99;grow=1;
 assert(kobox_linux_drm_object_properties(&file,37,0xcc,out,6,&count)==-EAGAIN && count==99);grow=0;
 fail_alloc=1;assert(kobox_linux_drm_object_properties(&file,37,0xcc,out,6,&count)==-ENOMEM);fail_alloc=0;
 fail_property=1;assert(kobox_linux_drm_object_properties(&file,37,0xcc,out,6,&count)==-EIO);fail_property=0;
 file.owner=0;assert(kobox_linux_drm_object_properties(&file,37,0xcc,out,6,&count)==-EPERM);file.owner=1;
 native_count=0;assert(!kobox_linux_drm_object_properties(&file,37,0xcc,NULL,0,&count) && !count);
 assert(kobox_linux_drm_object_properties(&file,37,0xcc,NULL,1,&count)==-EINVAL);
 puts("DRM property visibility: count/fill/truncation, live IDs, errors and scalar-only capability PASS");
}
