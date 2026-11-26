/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>

typedef uint32_t u32;
struct kobox_linux_drm_file { int owner; };
struct drm_mode_closefb { u32 fb_id, pad; };
#define DRM_IOCTL_MODE_CLOSEFB 0xc00864d0u
#define DRM_IOCTL_MODE_RMFB 0xc00464afu
static unsigned calls;
static struct kobox_linux_drm_file owner = {1}, foreign = {1}, denied;
static int live_fb = 1, plane_active = 1;
static int check_owner(struct kobox_linux_drm_file *file)
{
    return file && file->owner ? 0 : -EPERM;
}
static int private_ioctl(struct kobox_linux_drm_file *file,
                         unsigned long request, void *data)
{
    struct drm_mode_closefb *args = data;
    ++calls;
    assert(request == DRM_IOCTL_MODE_CLOSEFB && !args->pad);
    if (file != &owner || args->fb_id != 43 || !live_fb)
        return -ENOENT;
    live_fb = 0;
    /* Model Linux CLOSEFB retaining the active plane's reference. */
    if (request == DRM_IOCTL_MODE_RMFB) plane_active = 0;
    return 0;
}
#include "closefb_actual.inc"
int main(void)
{
    assert(kobox_linux_drm_close_fb(&owner, 0) == -EINVAL && !calls);
    assert(kobox_linux_drm_close_fb(NULL, 43) == -EPERM && !calls);
    assert(kobox_linux_drm_close_fb(&denied, 43) == -EPERM && !calls);
    assert(kobox_linux_drm_close_fb(&foreign, 43) == -ENOENT && live_fb);
    assert(kobox_linux_drm_close_fb(&owner, 44) == -ENOENT && live_fb);
    assert(!kobox_linux_drm_close_fb(&owner, 43) && !live_fb && plane_active);
    assert(kobox_linux_drm_close_fb(&owner, 43) == -ENOENT && plane_active);
    puts("CLOSEFB actual wrapper: 7 cases PASS (DRM semantics mocked)");
}
