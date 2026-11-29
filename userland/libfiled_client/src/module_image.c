#include "filed_client/module_image.h"
#include "filed_client/client.h"
#include "filed/ipc_protocol.h"
#include "pacha/ipc.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <sys/stat.h>

static uint64_t rd64(const unsigned char *p)
{
    uint64_t value=0;
    for(unsigned i=0;i<8;++i) value|=(uint64_t)p[i]<<(8*i);
    return value;
}
static int close_handle(pacha_fd_t endpoint,uint64_t handle)
{
    kb2_fs_request_t r={.opcode=KB2_FILESYSTEM_OP_CLOSE,.handle=handle};
    kb2_fs_response_t response={0};
    int status=filedfs_call(endpoint,&r,NULL,NULL,NULL,0,NULL,0,&response,NULL,0,NULL,NULL);
    return status ? status : response.result<0 ? (int)response.result : 0;
}
/* A module image belongs to its caller. Reading large files into that
 * allocation avoids retaining a second, pager-backed copy after loading. */
static int read_module_bytes(pacha_fd_t endpoint, uint64_t handle,
    unsigned char *out, size_t size)
{
    for (size_t offset=0; offset<size;) {
        size_t chunk=size-offset;
        if (chunk>256*1024) chunk=256*1024;
        kb2_fs_request_t request={.opcode=KB2_FILESYSTEM_OP_PREAD,
            .handle=handle,.offset=(int64_t)offset,.length=chunk};
        kb2_fs_response_t response={0};
        int error=filedfs_call(endpoint,&request,NULL,NULL,NULL,0,out+offset,
            chunk,&response,NULL,0,NULL,NULL);
        if (error) return error;
        if (response.result<0) return (int)response.result;
        if (!response.result) return -EIO;
        if ((uint64_t)response.result!=response.data_length ||
            response.data_length>chunk) return -EPROTO;
        offset+=(size_t)response.data_length;
    }
    return 0;
}
static int load_module_image(pacha_fd_t endpoint,const char *path,
    const char *name,size_t max_bytes,struct filed_client_module_image *out,
    int optional)
{
    if(endpoint<16 || !path || !name || !out || !max_bytes) return -22;
    memset(out,0,sizeof(*out));
    kb2_fs_request_t r={.opcode=KB2_FILESYSTEM_OP_OPENAT2,.flags=02000000};
    kb2_fs_response_t response={0};
    int status=filedfs_call(endpoint,&r,path,NULL,NULL,0,NULL,0,&response,NULL,0,NULL,NULL);
    if(!status && response.result<0) status=(int)response.result;
    if(status) {
        if (!optional || status != -ENOENT)
            printf("[module-image] OPEN %s status=%d\n",path,status);
        return status;
    }
    uint64_t handle=response.handle;
    unsigned char stat[KB2_FILESYSTEM_STATX_SIZE];
    r=(kb2_fs_request_t){.opcode=KB2_FILESYSTEM_OP_STATX,.handle=handle,
        .flags=0x1000,.mask=0x7ff};
    status=filedfs_call(endpoint,&r,NULL,NULL,NULL,0,stat,sizeof(stat),&response,NULL,0,NULL,NULL);
    if(!status && response.result<0) status=(int)response.result;
    if(!status && response.data_length!=sizeof(stat)) {
        printf("[module-image] STATX %s length=%llu expected=%zu\n",path,
            (unsigned long long)response.data_length,sizeof(stat));
        status=-71;
    }
    if(status) printf("[module-image] STATX %s status=%d\n",path,status);
    uint64_t size=!status ? rd64(stat+KB2_FILESYSTEM_STATX_SIZE_OFFSET) : 0;
    if(!status && (!size || size>max_bytes || size>SIZE_MAX-4095)) status=-7;
    /* FileD serves larger regular file snapshots through its pager. */
    if (!status && size>64*1024 && S_ISREG(stat[KB2_FILESYSTEM_STATX_MODE_OFFSET] |
            (uint16_t)stat[KB2_FILESYSTEM_STATX_MODE_OFFSET+1]<<8)) {
        unsigned char *bytes=malloc((size_t)size);
        status=bytes ? read_module_bytes(endpoint,handle,bytes,(size_t)size) : -ENOMEM;
        int closed=close_handle(endpoint,handle);
        if (!status) status=closed;
        if (status) {
            printf("[module-image] read %s status=%d\n",path,status);
            free(bytes);
        } else *out=(struct filed_client_module_image){.data=bytes,.size=(size_t)size,.name=name};
        return status;
    }
    pacha_fd_t image=-1;size_t count=1;uint64_t vmo_offset=0;
    if(!status) {
        r=(kb2_fs_request_t){.opcode=KB2_FILESYSTEM_OP_FILE_VMO,.handle=handle,.length=size};
        status=filedfs_call(endpoint,&r,NULL,NULL,NULL,0,NULL,0,&response,NULL,0,&image,&count);
        if(!status && response.result<0) status=(int)response.result;
        if(!status && (count!=1 || (uint64_t)response.result!=size || (response.handle&4095))) status=-5;
        if(status) printf("[module-image] FILE_VMO %s status=%d count=%zu result=%lld handle=%llu\n",
            path,status,count,(long long)response.result,
            (unsigned long long)response.handle);
    }
    if (!status) vmo_offset=response.handle;
    int closed=close_handle(endpoint,handle);
    if(!status) status=closed;
    if(status) { if(image>=16) (void)pacha_fd_close(image); return status; }
    size_t mapped=((size_t)size+4095)&~(size_t)4095;
    /* FILE_VMO is a private file image. Large images may be pager backed;
     * their capability intentionally forbids MAP_SHARED. */
    const void *bytes=pacha_mmap(image,mapped,PACHA_PROT_READ,PACHA_MMAP_PRIVATE,vmo_offset);
    if(!bytes) { (void)pacha_fd_close(image);return -12; }
    unsigned char *copy=malloc((size_t)size);
    if(copy) memcpy(copy,bytes,(size_t)size);
    (void)pacha_munmap((void *)bytes,mapped);
    (void)pacha_fd_close(image);
    if(!copy) return -12;
    *out=(struct filed_client_module_image){.data=copy,.size=(size_t)size,.name=name};
    return 0;
}
int filed_client_load_module_image_limited(pacha_fd_t endpoint,const char *path,
    const char *name,size_t max_bytes,struct filed_client_module_image *out)
{
    return load_module_image(endpoint,path,name,max_bytes,out,0);
}
int filed_client_load_optional_module_image_limited(pacha_fd_t endpoint,const char *path,
    const char *name,size_t max_bytes,struct filed_client_module_image *out)
{
    return load_module_image(endpoint,path,name,max_bytes,out,1);
}
int filed_client_load_module_image(pacha_fd_t endpoint,const char *path,const char *name,
    struct filed_client_module_image *out)
{
    return filed_client_load_module_image_limited(endpoint,path,name,
        FILED_CLIENT_MODULE_MAX_BYTES,out);
}
void filed_client_release_module_image(struct filed_client_module_image *image)
{
    if(image) { free(image->data);memset(image,0,sizeof(*image)); }
}
