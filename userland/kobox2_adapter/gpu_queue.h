/* SPDX-License-Identifier: MIT */
#ifndef PACHA_KOBOX_GPU_QUEUE_H
#define PACHA_KOBOX_GPU_QUEUE_H

#include <pacha/abi.h>
#include "../gpud/gpu_channel.h"
#include "gpu_event_message.h"
#include "gpu_queue_message.h"
#include "gpu_session_service.h"
#include <kobox2/gpu_sync_file.h>

struct ph_gpu_queue {
    kb2_gpu_sync_file_request_t sync_file;
    uint64_t sync_file_exported;
    int sync_file_result;
    uint64_t cpu_sync_token, cpu_sync_flags;
    int cpu_sync_result;

    struct ph_gpu_session_service service;
    struct kobox_linux_drm_service *active_service;
    struct gpud_gpu_channel channel;
    kb2_vq_atomic_ops_t atomics;
    kb2_vq_segment_t segments[GPUD_GPU_QUEUE_SIZE];
    kb2_vq_chain_t request;
    void *mapping;
    uint64_t channel_id;
    uint64_t release_mapping_id;
    uint64_t release_correlation;
    uint64_t backlight_correlation, backlight_request;
    int backlight_result;
    struct kobox_linux_drm_event_host event_host;
    atomic_uint event_admitted;
    atomic_uint fence_pending;
    atomic_uint_fast64_t event_pending;
    atomic_uint_fast64_t event_cookies[GPUD_GPU_NATIVE_SESSION_LIMIT];
    atomic_int event_error;
    uint64_t event_cookie, event_session, event_sequence;
    size_t event_size, event_message_size;
    unsigned char event_data[PH_GPU_DRM_EVENT_BYTES];
    unsigned char event_message[PH_GPU_DRM_EVENT_MESSAGE_BYTES];
    unsigned int active_lane;
    unsigned int next_lane;
    unsigned int armed_lanes;
    pacha_fd_t event_fd;
    int bound, event_active, event_fences;
};

int ph_gpu_queue_init(struct ph_gpu_queue *queue,
                      struct gpud_gpu_sessions *sessions,
                      uint64_t client_id,
                      uint64_t channel_id,
                      const kb2_vq_atomic_ops_t *atomics,
                      struct ph_lifecycle_service *service);
int ph_gpu_queue_init_profile(struct ph_gpu_queue *queue,
                      struct gpud_gpu_sessions *sessions,
                      uint64_t client_id, uint64_t channel_id,
                      uint32_t profile_kind,
                      const kb2_vq_atomic_ops_t *atomics,
                      struct ph_lifecycle_service *service);
/* After Linux device quiesce removed every DRM waitqueue observer and the
 * lifecycle receiver joined. */
int ph_gpu_queue_finish(struct ph_gpu_queue *queue);

#endif
