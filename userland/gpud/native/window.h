/* SPDX-License-Identifier: MIT */
#pragma once
#include <gpud/drm_protocol.h>
#include <kobox2/gpu_drm_virtgpu_layout.h>
#include <pacha/channel.h>
#include <pachaos/start.h>

enum { GPU_WINDOW = 4096 + KB2_GPU_DRM_VIRTGPU_MAX_CAPSET_BYTES };
enum { GPU_VERSION = 0xc0406400u, GPU_GET_CAP = 0xc010640cu, GPU_GEM_CLOSE = 0x40086409u, GPU_SET_CAP = 0x4010640du };
enum gpu_open_request { GPU_OPEN_EVENTS = 1, GPU_ALIAS_RENDER, GPU_ALIAS_PRIMARY,
                        GPU_PRIME_EXPORT, GPU_PRIME_PREPARE_IMPORT };
struct gpu_import_ticket { uint64_t words[2]; };
struct gpu_prime_handle { uint32_t handle, flags; int32_t fd; };
enum { GPU_HANDLE_TO_FD = 0xc00c642d, GPU_FD_TO_HANDLE = 0xc00c642e };
#define GPU_CLIENT (PACHA_R_CALL | PACHA_R_TRANSFER)
#define GPU_FENCE (PACHA_R_READ | PACHA_R_WAIT | PACHA_R_INSPECT | PACHA_R_DUP)
#define GPU_DATA (PACHA_R_READ | PACHA_R_WRITE)
struct gpu_window {
    gpud_drm_ioctl_request_t ioctl;
    _Alignas(4096) unsigned char aux[KB2_GPU_DRM_VIRTGPU_MAX_CAPSET_BYTES];
};
_Static_assert(sizeof(struct gpu_window) == GPU_WINDOW, "GPU window extent");

static inline struct gpu_window *gpu_map(int fd)
{
    unsigned rw = PACHA_VM_READ | PACHA_VM_WRITE;
    struct pacha_mapping map = {
        .address = 0x60000000, .bytes = GPU_WINDOW, .source = fd,
        .placement = PACHA_HINT, .protection = rw, .ceiling = rw,
    };
    struct pacha_value address;
    struct pacha_list maps = {(uintptr_t)&map, 1};
    if (pacha_sys_memory_map(PACHA_LIBC_SELF, maps, &address, 1)) return NULL;
    return (void *)address.value;
}

static inline int gpu_unmap(struct gpu_window *window)
{
    return pacha_sys_memory_unmap(PACHA_LIBC_SELF,
        (struct pacha_range){(uintptr_t)window, GPU_WINDOW});
}
