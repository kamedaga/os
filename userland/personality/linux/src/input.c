#define _GNU_SOURCE
#include "unix.h"
#include "virtual.h"
#include <inputd/native.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/sysmacros.h>

int input_restore(struct description *s, int fd)
{
    s->input = unix_map(fd, INPUTD_RING_BYTES);
    if (!s->input) {
        pacha_sys_fd_close(fd);
        return -ENOMEM;
    }
    s->input_fd = fd;
    return 0;
}

void input_close(struct description *s)
{
    struct pacha_range range = {(uintptr_t)s->input, INPUTD_RING_BYTES};
    pacha_sys_memory_unmap(PACHA_LIBC_SELF, range);
    pacha_sys_fd_close(s->input_fd);
}

int input_open(unsigned index, int flags)
{
    if (!launch_info()->input || index >= INPUT_DEVICES) return -ENODEV;
    if (current_credentials()->user.fs) return -EACCES;
    if (reserve_handles(3)) return -EMFILE;
    struct input_open request = {index};
    struct pacha_message msg;
    ipc_message(&msg, &request, sizeof request);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof(int), 2, PACHA_FOREVER};
    int rc = ipc_call(LPRS_INPUT, &msg, limit, &box);
    int fd = -EIO;
    if (!rc && box.delivery.message.size == sizeof(int)) {
        memcpy(&rc, box.delivery.message.data, sizeof rc);
        if (rc < 0) fd = rc;
        if (!rc && box.delivery.message.count == 2) {
            fd = install_stream(INPUT_DEVICE, ipc_detach(&box, 0), flags);
            if (fd >= 0) {
                struct description *s = description_for(fd);
                s->token = index;
                rc = input_restore(s, ipc_detach(&box, 1));
                if (rc) {
                    close_stream(fd);
                    fd = rc;
                }
            }
        }
    }
    ipc_release(&box);
    return fd;
}

/* The pipe only wakes waiters. Clear a stale wakeup before checking the
 * ring again so a producer racing the drain cannot strand a complete frame. */
int input_ready(struct description *s, unsigned events)
{
    struct inputd_event_ring *ring = &s->input->ring;
    int err = inputd_ring_error(ring);
    if (err || inputd_ring_head(ring) != inputd_ring_tail(ring)) {
        int result = err ? POLLERR : 0;
        if (events & (POLLIN | POLLRDNORM)) result |= events & (POLLIN | POLLRDNORM);
        return result;
    }
    char byte;
    struct pacha_range buf = {(uintptr_t)&byte, 1};
    pacha_sys_io_read(s->handle, (struct pacha_list){(uintptr_t)&buf, 1});
    int result = io_ready(s->handle, PACHA_PEER_CLOSED) ? POLLHUP : 0;
    if (inputd_ring_error(ring)) result |= POLLERR;
    if (inputd_ring_ready(ring)) result |= events & (POLLIN | POLLRDNORM);
    return result;
}

static long read_events(struct description *s, void *buf, size_t bytes)
{
    if ((s->state->flags & O_ACCMODE) == O_WRONLY) return -EBADF;
    if (!bytes) return 0;
    size_t n = bytes / sizeof(inputd_input_event_t);
    if (!n) return -EINVAL;
    if (n > INPUTD_SHARED_EVENTS) n = INPUTD_SHARED_EVENTS;
    for (;;) {
        if (!guest_accessible(buf, n * sizeof(inputd_input_event_t), PACHA_VM_WRITE))
            return -EFAULT;
        int count = inputd_ring_read(&s->input->ring, buf, n);
        if (count > 0) return count * sizeof(inputd_input_event_t);
        if (count != -EAGAIN) return count;
        int ready = input_ready(s, POLLIN);
        if (ready & POLLIN) continue;
        if (ready & POLLHUP) return -ENODEV;
        if (s->state->flags & O_NONBLOCK) return -EAGAIN;
        int rc = wait_stream(s, 0);
        if (rc) return rc;
    }
}

static int copy_result(void *out, unsigned capacity, const void *src, size_t bytes)
{
    if (bytes > capacity) bytes = capacity;
    if (!bytes) return 0;
    if (!guest_accessible(out, bytes, PACHA_VM_WRITE)) return -EFAULT;
    memcpy(out, src, bytes);
    return bytes;
}

/* Linux x86-64 evdev ioctls. Limit every variable-length request to its
 * actual bitmap, including when the guest supplies a larger _IOC_SIZE. */
static long evdev_ioctl(struct description *s, unsigned cmd, void *out)
{
    struct input_stream *stream = s->input;
    const struct input_identity *id = &stream->identity;
    unsigned size = (cmd >> 16) & 0x3fff, nr = cmd & 255;
    if (cmd == 0x400445a0u) { /* EVIOCSCLOCKID */
        int clock;
        if (!guest_accessible(out, sizeof clock, PACHA_VM_READ)) return -EFAULT;
        memcpy(&clock, out, sizeof clock);
        if (clock != CLOCK_MONOTONIC && clock != CLOCK_REALTIME) return -EINVAL;
        __atomic_store_n(&stream->clock_id, clock, __ATOMIC_RELEASE);
        return 0;
    }
    if ((cmd & 0xc000ff00u) != 0x80004500u) return -ENOTTY;
    int version = 0x010001;
    if (cmd == 0x80044501u || cmd == 0x80084502u) {
        const void *data = nr == 1 ? (const void *)&version : (const void *)id;
        int rc = copy_result(out, size, data, size);
        return rc < 0 ? rc : 0;
    }
    uint64_t zero = 0;
    switch (nr) {
    case 6: {
        size_t len = strnlen(id->name, sizeof id->name);
        return copy_result(out, size, id->name, len + (len < sizeof id->name));
    }
    case 7: {
        const char *phys = s->token ? "virtio1/input0" : "virtio0/input0";
        return copy_result(out, size, phys, strlen(phys) + 1);
    }
    case 8: return -ENOENT;
    case 9: return copy_result(out, size, &id->properties, sizeof id->properties);
    case 0x18: {
        uint64_t pressed[12];
        for (unsigned i = 0; i < 12; ++i)
            pressed[i] = __atomic_load_n(&stream->pressed[i], __ATOMIC_ACQUIRE);
        return copy_result(out, size, pressed, sizeof pressed);
    }
    case 0x19: case 0x1a: case 0x1b: return copy_result(out, size, &zero, sizeof zero);
    case 0x20: return copy_result(out, size, &id->types, sizeof id->types);
    case 0x21: return copy_result(out, size, id->keys, sizeof id->keys);
    case 0x22: return copy_result(out, size, &id->relative, sizeof id->relative);
    case 0x23: return copy_result(out, size, &stream->position.axes, sizeof stream->position.axes);
    case 0x40: case 0x41: { /* EVIOCGABS(ABS_X / ABS_Y) */
        unsigned axis = nr - 0x40;
        if (!(stream->position.axes & (1u << axis))) return -EINVAL;
        struct {
            int32_t value;
            struct input_axis range;
        } info = {
            __atomic_load_n(&stream->position.value[axis], __ATOMIC_ACQUIRE),
            stream->position.range[axis],
        };
        int rc = copy_result(out, size, &info, sizeof info);
        return rc < 0 ? rc : 0;
    }
    default:
        if (nr >= 0x23 && nr <= 0x3f) return copy_result(out, size, &zero, sizeof zero);
        return -EINVAL;
    }
}

long input_call(struct description *s, registers *r)
{
    switch (r->rax) {
    case SYS_fcntl: return stream_call(s, r);
    case SYS_fstat: {
        struct stat *out = (void *)r->rsi;
        if (!guest_accessible(out, sizeof *out, PACHA_VM_WRITE)) return -EFAULT;
        *out = (struct stat){.st_mode = S_IFCHR | 0600, .st_rdev = makedev(13, 64 + s->token),
                             .st_ino = 64 + s->token, .st_nlink = 1, .st_blksize = 4096};
        return 0;
    }
    case SYS_read: return read_events(s, (void *)r->rsi, r->rdx);
    case SYS_ioctl: return evdev_ioctl(s, r->rsi, (void *)r->rdx);
    case SYS_lseek: return -ESPIPE;
    default: return -EINVAL;
    }
}
