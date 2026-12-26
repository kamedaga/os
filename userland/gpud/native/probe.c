/* SPDX-License-Identifier: MIT */
#include "window.h"
#include <pacha/capsule.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

static int invoke(int port, struct ipc_inbox *reply, unsigned count)
{
    struct pacha_message request = {0};
    struct pacha_receive limit = {sizeof(int), count, PACHA_FOREVER};
    int rc = ipc_call(port, &request, limit, reply);
    if (rc) return rc;
    if (reply->delivery.message.size != sizeof rc) return -EPROTO;
    memcpy(&rc, reply->delivery.message.data, sizeof rc);
    if (!rc && reply->delivery.message.count != count) return -EPROTO;
    return rc;
}

static int command(int port, struct gpu_window *window, uint32_t op, const void *arg,
                   size_t size, size_t aux)
{
    struct ipc_inbox reply = IPC_INBOX_INIT;
    window->ioctl = (gpud_drm_ioctl_request_t){
        .request = op, .arg_size = size, .data_size = size, .aux_size = aux,
    };
    if (size) memcpy(window->ioctl.data, arg, size);
    int rc = invoke(port, &reply, 0);
    ipc_release(&reply);
    if (rc && !(op == GPUD_DRM_IOCTL_SET_MASTER && rc == -EACCES)) fprintf(stderr, "GPU ioctl %x failed: %d\n", op, rc);
    return rc;
}

static int draw(int port, struct gpu_window *window, const gpud_drm_virtgpu_resource_create_t *res,
                volatile unsigned *pixels)
{
    /* VirGL surface → framebuffer → opaque red. Resource IDs are host-side,
     * whereas the submission and transfer reference this DRM file's handle. */
    enum { surface = 8, create = 1, framebuffer = 5, clear = 7, color0 = 4 };
    uint32_t stream[] = {
        create | (surface << 8) | (5 << 16), 1, res->res_handle, res->format, 0, 0,
        framebuffer | (3 << 16), 1, 0, 1,
        clear | (8 << 16), color0, 0x3f800000, 0, 0, 0x3f800000, 0, 0, 0,
    };
    gpud_drm_virtgpu_execbuffer_t exec = {
        .size = sizeof stream, .bo_handles = (sizeof stream + 7) & ~7u,
        .num_bo_handles = 1, .fence_fd = -1,
    };
    memcpy(window->aux, stream, sizeof stream);
    memcpy(window->aux + exec.bo_handles, &res->bo_handle, sizeof res->bo_handle);
    int rc = command(port, window, GPUD_DRM_IOCTL_VIRTGPU_EXECBUFFER, &exec, sizeof exec,
                     exec.bo_handles + sizeof res->bo_handle);
    gpud_drm_virtgpu_3d_transfer_t readback = {
        .bo_handle = res->bo_handle, .box = {.w = res->width, .h = res->height, .d = 1},
    };
    if (!rc) rc = command(port, window, GPUD_DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST,
                          &readback, sizeof readback, 0);
    gpud_drm_virtgpu_3d_wait_t wait = {.handle = res->bo_handle};
    if (!rc) rc = command(port, window, GPUD_DRM_IOCTL_VIRTGPU_WAIT, &wait, sizeof wait, 0);
    if (rc) return rc;
    for (unsigned i = 0; i < res->width * res->height; i++) {
        if (pixels[i] != 0xffff0000) {
            fprintf(stderr, "VirGL pixel %u = %08x\n", i, pixels[i]);
            return -EIO;
        }
    }
    return 0;
}

static int resource(int port, struct gpu_window *window)
{
    /* VIRGL_TEXTURE_2D, B8G8R8A8_UNORM, RENDER_TARGET. */
    gpud_drm_virtgpu_resource_create_t create = {
        .target = 2, .format = 1, .bind = 2, .width = 64, .height = 64,
        .depth = 1, .array_size = 1, .size = 16384, .stride = 256,
    };
    struct ipc_inbox reply = IPC_INBOX_INIT;
    window->ioctl = (gpud_drm_ioctl_request_t){
        .request = GPUD_DRM_IOCTL_VIRTGPU_RESOURCE_CREATE,
        .arg_size = sizeof create, .data_size = sizeof create,
    };
    memcpy(window->ioctl.data, &create, sizeof create);
    int rc = invoke(port, &reply, 0);
    ipc_release(&reply);
    if (rc) return rc;
    memcpy(&create, window->ioctl.data, sizeof create);
    if (!create.bo_handle || !create.res_handle) return -EPROTO;

    gpud_drm_virtgpu_map_t map = {.handle = create.bo_handle};
    window->ioctl = (gpud_drm_ioctl_request_t){
        .request = GPUD_DRM_IOCTL_VIRTGPU_MAP, .arg_size = sizeof map, .data_size = sizeof map,
    };
    memcpy(window->ioctl.data, &map, sizeof map);
    rc = invoke(port, &reply, 1);
    if (!rc) {
        unsigned rw = PACHA_VM_READ | PACHA_VM_WRITE;
        struct pacha_mapping m = {
            .address = 0x60000000, .bytes = 16384, .source = reply.delivery.message.fd[0],
            .placement = PACHA_HINT, .protection = rw, .ceiling = rw,
        };
        struct pacha_value addr;
        rc = pacha_sys_memory_map(PACHA_LIBC_SELF, (struct pacha_list){(uintptr_t)&m, 1}, &addr, 1);
        if (!rc) {
            volatile unsigned *pixels = (void *)addr.value;
            for (unsigned i = 0; i < 4096; ++i) pixels[i] = i;
            for (unsigned i = 0; i < 4096; ++i)
                if (pixels[i] != i) rc = -EIO;
            if (!rc) rc = draw(port, window, &create, pixels);
            int unmap = pacha_sys_memory_unmap(PACHA_LIBC_SELF, (struct pacha_range){addr.value, m.bytes});
            if (!rc) rc = unmap;
        }
    }
    ipc_release(&reply);
    if (!rc) fprintf(stderr, "GPU client: VirGL 64x64 clear verified\n");
    return rc;
}


int main(void)
{
    struct ipc_inbox reply = IPC_INBOX_INIT;
    int rc = invoke(5, &reply, 2);
    if (rc) goto done;
    int port = ipc_detach(&reply, 0);
    struct gpu_window *window = gpu_map(reply.delivery.message.fd[1]);
    ipc_release(&reply);
    if (!window) return 1;
    gpud_drm_virtgpu_get_caps_t caps = {.cap_set_id = 1, .cap_set_ver = 1, .size = 256};
    window->ioctl = (gpud_drm_ioctl_request_t){
        .request = GPUD_DRM_IOCTL_VIRTGPU_GET_CAPS, .arg_size = sizeof caps,
        .data_size = sizeof caps, .aux_size = caps.size,
    };
    memcpy(window->ioctl.data, &caps, sizeof caps);
    rc = invoke(port, &reply, 0);
    if (!rc) {
        uint32_t version;
        memcpy(&version, window->aux, sizeof version);
        if (!version) rc = -EPROTO;
        else fprintf(stderr, "GPU client: virgl capset=%u version=%u\n", caps.cap_set_id, version);
    }
    if (!rc) rc = resource(port, window);
#ifndef PRIMARY_DISPLAY
    if (!rc && command(port, window, GPUD_DRM_IOCTL_SET_MASTER, NULL, 0, 0) != -EACCES)
        rc = -EPROTO;
#endif
    gpu_unmap(window);
    if (rc) pacha_sys_fd_close(port);
done:
    ipc_release(&reply);
    if (rc) fprintf(stderr, "GPU client: error=%d\n", rc);
    if (rc || capsule_ready()) return 1;
    /* 両方のセッションを保持し、終了時の呼出端の回収も検査する。 */
    pacha_sys_wait_sleep((struct pacha_value){PACHA_FOREVER});
    return 0;
}
