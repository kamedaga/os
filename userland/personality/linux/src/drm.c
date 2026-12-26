/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include "descriptors.h"
#include "../../../gpud/native/window.h"
#include <gpud/drm_kms_query.h>
#include <limits.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

struct view {
    struct view *next;
    long offset;
    int fd;
};

struct drm_file {
    struct gpu_window *window;
    struct view *views;
    int port;
    int event_fd;
    long last;
};

static int invoke_msg(int port, const struct pacha_message *req, int *fds, unsigned count)
{
    struct ipc_inbox in = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof(int), count, PACHA_FOREVER};
    int rc = -EIO;
    if (!ipc_call(port, req, limit, &in) && in.delivery.message.size == sizeof rc) {
        memcpy(&rc, in.delivery.message.data, sizeof rc);
        if (!rc && in.delivery.message.count != count) rc = -EPROTO;
        if (!rc) for (unsigned i = 0; i < count; ++i) fds[i] = ipc_detach(&in, i);
    }
    ipc_release(&in);
    return rc;
}

static int invoke(int port, int *fds, unsigned count)
{
    struct pacha_message empty = {0};
    return invoke_msg(port, &empty, fds, count);
}

static int connect_drm(struct description *s, int primary, struct ipc_inbox *source)
{
    struct drm_file *file = calloc(1, sizeof *file);
    if (!file) return -ENOMEM;
    file->event_fd = -1;
    int fds[3] = {-1, -1, -1};
    unsigned char tag = source ? (primary ? GPU_ALIAS_PRIMARY : GPU_ALIAS_RENDER) : GPU_OPEN_EVENTS;
    int port = source ? source->delivery.message.fd[1] : (primary ? LPRS_GPU_PRIMARY : LPRS_GPU_RENDER);
    struct pacha_message req;
    ipc_message(&req, &tag, sizeof tag);
    int rc = invoke_msg(port, &req, fds, source ? 2 : 3);
    if (!rc) {
        file->port = fds[0];
        file->event_fd = source ? ipc_detach(source, 2) : fds[2];
        file->window = gpu_map(fds[1]);
        pacha_sys_fd_close(fds[1]);
        if (!file->window) {
            pacha_sys_fd_close(file->port);
            pacha_sys_fd_close(file->event_fd);
            rc = -ENOMEM;
        }
    }
    if (rc) free(file);
    else s->drm = file;
    return rc;
}

int drm_open(struct description *s, int primary)
{
    return connect_drm(s, primary, NULL);
}

int drm_export(struct drm_file *f, struct pacha_message *msg)
{
    if (ipc_attach(msg, f->port, GPU_CLIENT) ||
        ipc_attach(msg, f->event_fd, GPU_FENCE | PACHA_R_TRANSFER)) return -EINVAL;
    return 0;
}

int drm_import(struct description *s, int primary, struct ipc_inbox *box)
{
    if (launch_info()->gpu < (primary ? 2 : 1)) return -EACCES;
    if (box->delivery.message.rights[1] != GPU_CLIENT ||
        box->delivery.message.rights[2] != (GPU_FENCE | PACHA_R_TRANSFER)) return -EPROTO;
    return connect_drm(s, primary, box);
}

void drm_close(struct drm_file *f)
{
    while (f->views) {
        struct view *v = f->views;
        f->views = v->next;
        pacha_sys_fd_close(v->fd);
        free(v);
    }
    if (f->event_fd >= 0) pacha_sys_fd_close(f->event_fd);
    gpu_unmap(f->window);
    pacha_sys_fd_close(f->port);
    free(f);
}

int drm_event_fd(struct drm_file *f)
{
    return f->event_fd;
}

int drm_events(struct drm_file *f, unsigned wanted)
{
    if (f->event_fd < 0) return 0;
    int result = 0;
    if (io_ready(f->event_fd, PACHA_PEER_CLOSED)) result |= POLLHUP;
    if ((wanted & (POLLIN | POLLRDNORM)) && io_ready(f->event_fd, PACHA_READABLE))
        result |= wanted & (POLLIN | POLLRDNORM);
    return result;
}

long drm_read(struct drm_file *f, struct description *s, void *buf, size_t n)
{
    if (f->event_fd < 0) return -EIO;
    if (!n) return 0;
    if (!guest_accessible(buf, n, PACHA_VM_WRITE)) return -EFAULT;
    for (;;) {
        struct pacha_range range = {(uintptr_t)buf, n};
        struct pacha_list list = {(uintptr_t)&range, 1};
        int64_t got = pacha_sys_io_read(f->event_fd, list);
        if (got >= 0) return (long)got;
        if (got != PACHA_AGAIN) return -EIO;
        if (s->state->flags & O_NONBLOCK) return -EAGAIN;
        if (job_interrupted()) return -EINTR;
        _Alignas(8) struct pacha_watch watches[] = {
            {f->event_fd, PACHA_READABLE | PACHA_PEER_CLOSED},
            {job_port(), PACHA_READABLE | PACHA_PEER_CLOSED},
        };
        struct pacha_once wait = {{(uintptr_t)watches, 2}, PACHA_FOREVER};
        runtime_unlock();
        int rc = pacha_sys_wait_once(wait);
        runtime_lock();
        if (rc < 0 && rc != PACHA_AGAIN) return -EIO;
        if (job_interrupted()) return -EINTR;
    }
}

long drm_map(struct drm_file *f, long addr, size_t length, int prot, int flags, long offset)
{
    if ((flags & MAP_TYPE) != MAP_SHARED || (prot & ~(PROT_READ | PROT_WRITE))) return -EINVAL;
    for (struct view *v = f->views; v; v = v->next)
        if (offset == v->offset)
            return memory_map_fd(v->fd, addr, length, prot, flags, 0, PROT_READ | PROT_WRITE);
    return -EINVAL;
}

static int output(uint64_t ptr, const void *src, size_t n)
{
    if (!n) return 0;
    if (!guest_accessible((void *)ptr, n, PACHA_VM_WRITE)) return -EFAULT;
    memcpy((void *)ptr, src, n);
    return 0;
}

struct version {
    int major, minor, patch, pad;
    struct { uint64_t size, ptr; } fields[3];
};

static int version(struct drm_file *f, void *arg)
{
    struct version v;
    memcpy(&v, arg, sizeof v);
    gpud_drm_version_wire_t w = {.name_capacity=v.fields[0].size, .date_capacity=v.fields[1].size,
                                 .desc_capacity=v.fields[2].size};
    f->window->ioctl.data_size = sizeof w;
    memcpy(f->window->ioctl.data, &w, sizeof w);
    int rc = invoke(f->port, NULL, 0);
    if (rc) return rc;
    memcpy(&w, f->window->ioctl.data, sizeof w);
    v.major = w.major; v.minor = w.minor; v.patch = w.patchlevel;
    char *strings[] = {w.name, w.date, w.desc};
    size_t limits[] = {sizeof w.name, sizeof w.date, sizeof w.desc};
    size_t lengths[] = {w.name_length, w.date_length, w.desc_length};
    for (int i = 0; i < 3; ++i) {
        size_t n = v.fields[i].size;
        if (n > lengths[i]) n = lengths[i];
        if (n > limits[i]) n = limits[i];
        if (output(v.fields[i].ptr, strings[i], n)) return -EFAULT;
        v.fields[i].size = lengths[i];
    }
    memcpy(arg, &v, sizeof v);
    return 0;
}

static int submit(struct drm_file *f, void *arg)
{
    gpud_drm_virtgpu_execbuffer_t e;
    memcpy(&e, f->window->ioctl.data, sizeof e);
    size_t at = ((size_t)e.size + 7) & ~7UL, handles = (size_t)e.num_bo_handles * 4;
    if ((e.flags & ~GPUD_DRM_VIRTGPU_EXECBUF_FENCE_FD_OUT) || e.num_in_syncobjs || e.num_out_syncobjs) return -EOPNOTSUPP;
    if (at > sizeof f->window->aux || handles > sizeof f->window->aux - at) return -EINVAL;
    if (!guest_accessible((void *)e.command, e.size, PACHA_VM_READ) ||
        !guest_accessible((void *)e.bo_handles, handles, PACHA_VM_READ)) return -EFAULT;
    memcpy(f->window->aux, (void *)e.command, e.size);
    if (handles) memcpy(f->window->aux + at, (void *)e.bo_handles, handles);
    e.command = e.in_syncobjs = e.out_syncobjs = 0;
    e.bo_handles = at;
    e.fence_fd = -1;
    f->window->ioctl.aux_size = at + handles;
    memcpy(f->window->ioctl.data, &e, sizeof e);
    if (!e.flags) return invoke(f->port, NULL, 0);
    f->window->ioctl.fd_flags = GPUD_DRM_IOCTL_FD_OUTPUT_NOTIFY;
    int reader;
    int rc = invoke(f->port, &reader, 1);
    if (rc) return rc;
    int fd = install_stream(PIPE_IN, reader, O_CLOEXEC);
    if (fd < 0) return fd;
    memcpy((char *)arg + offsetof(gpud_drm_virtgpu_execbuffer_t, fence_fd), &fd, sizeof fd);
    return 0;
}

static int ids(uint64_t ptr, const void *src, unsigned count, unsigned capacity, size_t bytes)
{
    return output(ptr, src, (count < capacity ? count : capacity) * bytes);
}

/* Linux のポインタを gpud に送らず、照会時の配列長だけを渡す。
 * 応答の件数が増えても元の容量を超えて書き戻さない。 */
static int kms_query(struct drm_file *f, void *arg, const struct gpud_kms_query_shape *shape)
{
    gpud_drm_ioctl_request_t *q = &f->window->ioctl;
    unsigned char input[sizeof(gpud_drm_mode_card_res_t)];
    if (shape->scalar_size != q->arg_size || shape->scalar_size > sizeof input ||
        shape->inline_size > sizeof q->data) return -EINVAL;
    memcpy(input, q->data, shape->scalar_size);
    q->data_size = shape->inline_size;
    for (unsigned i = 0; i < shape->vectors; ++i) {
        const struct gpud_kms_vector *v = shape->vector + i;
        uint32_t capacity;
        memcpy(&capacity, input + v->count, 4);
        if (capacity > v->limit) return -EOVERFLOW;
        memset(q->data + v->pointer, 0, 8);
        if (v->second_pointer) memset(q->data + v->second_pointer, 0, 8);
    }
    int rc = invoke(f->port, NULL, 0);
    if (rc) return rc;
    for (unsigned i = 0; i < shape->vectors; ++i) {
        const struct gpud_kms_vector *v = shape->vector + i;
        uint32_t count, capacity;
        uint64_t ptr;
        memcpy(&count, q->data + v->count, 4);
        memcpy(&capacity, input + v->count, 4);
        if (count > capacity) count = v->partial ? capacity : 0;
        memcpy(&ptr, input + v->pointer, 8);
        memcpy(q->data + v->pointer, &ptr, 8);
        size_t stride = v->second_pointer ? 4 : v->stride;
        if (output(ptr, q->data + v->inline_array, count * stride)) return -EFAULT;
        if (v->second_pointer) {
            memcpy(&ptr, input + v->second_pointer, 8);
            memcpy(q->data + v->second_pointer, &ptr, 8);
            if (output(ptr, q->data + v->second_array, count * 8UL)) return -EFAULT;
        }
    }
    memcpy(arg, q->data, shape->scalar_size);
    return 0;
}

static int connector(struct drm_file *f, void *arg)
{
    gpud_drm_ioctl_request_t *q = &f->window->ioctl;
    gpud_drm_kms_connector_wire_t w = {0};
    gpud_drm_mode_get_connector_t in;
    memcpy(&in, q->data, sizeof in);
    w.value = in;
    w.value.modes_ptr = w.value.props_ptr = w.value.prop_values_ptr = w.value.encoders_ptr = 0;
    if (in.count_modes > GPUD_DRM_KMS_MODE_CAPACITY || in.count_props > GPUD_DRM_KMS_PROPERTY_CAPACITY ||
        in.count_encoders > GPUD_DRM_KMS_ENCODER_CAPACITY) return -EOVERFLOW;
    q->data_size = sizeof w;
    memcpy(q->data, &w, sizeof w);
    int rc = invoke(f->port, NULL, 0);
    if (rc) return rc;
    memcpy(&w, q->data, sizeof w);
    if (ids(in.modes_ptr,w.modes,w.value.count_modes,in.count_modes,sizeof *w.modes) ||
        ids(in.props_ptr,w.props,w.value.count_props,in.count_props,4) ||
        ids(in.prop_values_ptr,w.prop_values,w.value.count_props,in.count_props,8) ||
        ids(in.encoders_ptr,w.encoders,w.value.count_encoders,in.count_encoders,4)) return -EFAULT;
    w.value.modes_ptr = in.modes_ptr;
    w.value.props_ptr = in.props_ptr;
    w.value.prop_values_ptr = in.prop_values_ptr;
    w.value.encoders_ptr = in.encoders_ptr;
    memcpy(arg, &w.value, sizeof w.value);
    return 0;
}

static int prime_handle(struct drm_file *f, unsigned op, void *arg)
{
    struct gpu_prime_handle prime;
    memcpy(&prime, f->window->ioctl.data, sizeof prime);
    unsigned char tag = op == GPU_HANDLE_TO_FD ? GPU_PRIME_EXPORT : GPU_PRIME_PREPARE_IMPORT;
    struct pacha_message msg;
    ipc_message(&msg, &tag, sizeof tag);
    if (op == GPU_HANDLE_TO_FD) {
        int client;
        int rc = invoke_msg(f->port, &msg, &client, 1);
        if (rc) return rc;
        int fd = install_stream(DMA_BUF, client, prime.flags);
        if (fd < 0) return fd;
        prime.fd = fd;
    } else {
        if (prime.flags) return -EINVAL;
        struct description *s = description_for(prime.fd);
        if (!s || s->kind != DMA_BUF) return -EBADF;
        int rc = invoke_msg(f->port, &msg, NULL, 0);
        if (rc) return rc;
        ipc_message(&msg, f->window->aux, sizeof(struct gpu_import_ticket));
        rc = invoke_msg(s->handle, &msg, NULL, 0);
        if (rc) return rc;
        memcpy(&prime.handle, f->window->ioctl.data, sizeof prime.handle);
    }
    memcpy(arg, &prime, sizeof prime);
    return 0;
}

static int request(struct drm_file *f, unsigned op, void *arg)
{
    gpud_drm_ioctl_request_t *q = &f->window->ioctl;
    size_t n = (op >> 16) & 0x3fff;
    if (n > sizeof q->data || ((op >> 8) & 255) != 'd') return -ENOTTY;
    unsigned rights = (op >> 30 & 1 ? PACHA_VM_READ : 0) | (op >> 31 ? PACHA_VM_WRITE : 0);
    if (!guest_accessible(arg, n, rights)) return -EFAULT;
    q->handle = 0;
    q->request = op;
    q->arg_size = n;
    q->data_size = n;
    q->aux_size = 0;
    q->fd_flags = 0;
    q->reserved0 = 0;
    if (n && (rights & PACHA_VM_READ)) memcpy(q->data, arg, n);
    struct gpud_kms_query_shape shape;
    if (gpud_kms_query_shape(op, &shape)) return kms_query(f, arg, &shape);
    switch (op) {
    case GPU_HANDLE_TO_FD: case GPU_FD_TO_HANDLE: return prime_handle(f, op, arg);
    case GPU_VERSION: return version(f, arg);
    case GPUD_DRM_IOCTL_MODE_GETCONNECTOR: return connector(f, arg);
    case GPUD_DRM_IOCTL_MODE_DIRTYFB: {
        gpud_drm_mode_fb_dirty_t dirty;
        memcpy(&dirty, q->data, sizeof dirty);
        if (dirty.num_clips > GPUD_DRM_MODE_DIRTY_MAX_CLIPS ||
            !!dirty.num_clips != !!dirty.clips_ptr) return -EINVAL;
        /* Linux drm_clip_rect は 16 ビット、gpud の座標は 32 ビット。 */
        struct clip { uint16_t x1, y1, x2, y2; };
        const struct clip *clips = (void *)dirty.clips_ptr;
        if (dirty.num_clips &&
            !guest_accessible(clips, dirty.num_clips * sizeof *clips, PACHA_VM_READ)) return -EFAULT;
        q->aux_size = dirty.num_clips * sizeof(gpud_drm_mode_rectangle_t);
        for (unsigned i = 0; i < dirty.num_clips; ++i) {
            struct clip clip;
            memcpy(&clip, clips + i, sizeof clip);
            gpud_drm_mode_rectangle_t rect = {clip.x1, clip.y1, clip.x2, clip.y2};
            memcpy(f->window->aux + i * sizeof rect, &rect, sizeof rect);
        }
        dirty.clips_ptr = 0;
        memcpy(q->data, &dirty, sizeof dirty);
        return invoke(f->port, NULL, 0);
    }
    case GPUD_DRM_IOCTL_MODE_GETCRTC:
        q->data_size = sizeof(gpud_drm_kms_crtc_wire_t);
        memset(q->data, 0, sizeof(uint64_t));
        break;
    case GPUD_DRM_IOCTL_MODE_GETPROPBLOB: {
        gpud_drm_kms_property_blob_wire_t w = {0};
        memcpy(&w.value, q->data, sizeof w.value);
        uint64_t ptr = w.value.data;
        uint32_t capacity = w.value.length;
        if (capacity > sizeof f->window->aux) return -EOVERFLOW;
        bool large = capacity > sizeof w.data;
        w.value.data = 0;
        q->data_size = large ? sizeof w.value : sizeof w;
        q->aux_size = large ? capacity : 0;
        memcpy(q->data, &w, q->data_size);
        int rc = invoke(f->port, NULL, 0);
        if (rc) return rc;
        memcpy(&w, q->data, sizeof w);
        const void *bytes = large ? f->window->aux : w.data;
        if (w.value.length == capacity && output(ptr, bytes, capacity)) return -EFAULT;
        w.value.data = ptr;
        memcpy(arg, &w.value, sizeof w.value);
        return 0;
    }
    case GPUD_DRM_IOCTL_MODE_SETCRTC: {
        gpud_drm_kms_crtc_wire_t w = {0};
        memcpy(&w.value, q->data, sizeof w.value);
        size_t len = (size_t)w.value.count_connectors * 4;
        void *ptr = (void *)w.value.set_connectors_ptr;
        if (len > sizeof w.connectors || !guest_accessible(ptr, len, PACHA_VM_READ)) return -EFAULT;
        if (len) memcpy(w.connectors, ptr, len);
        w.value.set_connectors_ptr = !!len;
        q->data_size = sizeof w;
        memcpy(q->data, &w, sizeof w);
        return invoke(f->port, NULL, 0);
    }
    case GPUD_DRM_IOCTL_VIRTGPU_GETPARAM: {
        uint64_t ptr;
        memcpy(&ptr, q->data+8, 8);
        memset(q->data+8, 0, 8);
        int rc = invoke(f->port, NULL, 0);
        return rc ? rc : output(ptr, q->data+8, 8);
    }
    case GPUD_DRM_IOCTL_VIRTGPU_GET_CAPS: {
        gpud_drm_virtgpu_get_caps_t caps;
        memcpy(&caps, q->data, sizeof caps);
        if (caps.size > sizeof f->window->aux) return -EINVAL;
        memset(q->data+8, 0, 8);
        q->aux_size = caps.size;
        int rc = invoke(f->port, NULL, 0);
        return rc ? rc : output(caps.addr, f->window->aux, caps.size);
    }
    case GPUD_DRM_IOCTL_VIRTGPU_EXECBUFFER: return submit(f, arg);
    case GPUD_DRM_IOCTL_MODE_MAP_DUMB:
    case GPUD_DRM_IOCTL_VIRTGPU_MAP: {
        if (f->last > LONG_MAX - 4096) return -EOVERFLOW;
        struct view *v = malloc(sizeof *v);
        if (!v) return -ENOMEM;
        int rc = invoke(f->port, &v->fd, 1);
        if (rc) { free(v); return rc; }
        v->offset = f->last += 4096;
        v->next = f->views;
        f->views = v;
        size_t at = op == GPUD_DRM_IOCTL_MODE_MAP_DUMB ? offsetof(gpud_drm_mode_map_dumb_t, offset) : 0;
        memcpy((char *)arg + at, &v->offset, sizeof v->offset);
        return 0;
    }
    }
    int rc = invoke(f->port, NULL, 0);
    if (!rc && n && (rights & PACHA_VM_WRITE)) memcpy(arg, q->data, n);
    return rc;
}

long drm_ioctl(struct drm_file *f, unsigned op, void *arg)
{
    int rc = request(f, op, arg);
    if (rc && op == GPUD_DRM_IOCTL_VIRTGPU_EXECBUFFER) fprintf(stderr, "DRM ioctl %x: %d\n", op, rc);
    return rc;
}
