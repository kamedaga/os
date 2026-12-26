#include "unix.h"
#include "virtual.h"
#include "../../../filed/include/filed/wire.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(struct lprs_inherited) <= PACHA_IPC_BYTES, "Descriptor record too large");

/* Supervisor が新 Task の開始まで参照を保つ。途中で失敗しても
 * 旧 Task の FD は閉じない。 */
int stage_record(struct lprs_arguments *args, struct lprs_inherited record,
                 struct pacha_message *msg)
{
    record.op = LPRS_STAGE_STREAM;
    memcpy(msg->data, &record, sizeof record);
    msg->size = sizeof record;

    struct ipc_inbox box = IPC_INBOX_INIT;
    struct lprs_response reply = {.result = -EIO};
    struct pacha_receive limit = {sizeof reply, 0, PACHA_FOREVER};
    int error = ipc_call(job_port(), msg, limit, &box);
    if (!error && box.delivery.message.size == sizeof reply) {
        memcpy(&reply, box.delivery.message.data, sizeof reply);
    }
    ipc_release(&box);

    if (!reply.result) {
        ++args->stream_count;
    }
    return reply.result;
}

int stage_close(struct lprs_arguments *args, struct description *s)
{
    struct lprs_inherited entry = {
        .ofd = s->origin,
        .record = INHERIT_CLOSE,
        .kind = s->kind,
        .token = s->token,
    };
    return stage_record(args, entry, &(struct pacha_message){0});
}

static int attach_handle(struct pacha_message *message, int fd)
{
    struct pacha_fd_info info;
    if (pacha_sys_fd_inspect(fd, &info) || !(info.rights & PACHA_R_TRANSFER)) {
        return -EBADF;
    }
    return ipc_attach(message, fd, info.rights) ? -EMFILE : 0;
}

/* proc の内容は open 時点のスナップショット。新しい権限で読み直さない。 */
static int save_snapshot(struct virtual_file *file, struct lprs_inherited *entry,
                         struct pacha_message *message)
{
    size_t size = sizeof *file + file->size;
    size_t bytes = (size + 4095) & ~(size_t)4095;
    struct pacha_alloc allocation = {
        {-1, 0, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_TRANSFER | PACHA_R_INSPECT},
        bytes,
    };
    int fd = pacha_sys_memory_create(allocation);
    if (fd < 0) {
        return -ENOMEM;
    }
    struct virtual_file *copy = unix_map(fd, bytes);
    if (!copy) {
        pacha_sys_fd_close(fd);
        return -ENOMEM;
    }

    *copy = *file;
    copy->data = NULL;
    if (file->size) {
        memcpy(copy + 1, file->data, file->size);
    }
    file_unmap_window(copy, bytes);
    entry->handle = size;
    ipc_attach(message, fd, PACHA_R_READ | PACHA_R_TRANSFER | PACHA_R_INSPECT);
    return fd;
}

int stage_description(struct lprs_arguments *args, struct description *s, int index, int alias)
{
    struct lprs_inherited entry = {
        .record = INHERIT_STREAM,
        .index = index,
        .kind = s->kind,
        .token = s->token,
        .clock = s->clock,
        .ofd = file_identity(index),
    };
    struct pacha_message message = {0};

    if (alias >= 0) {
        entry.record = INHERIT_ALIAS;
        entry.source = alias;
        return stage_record(args, entry, &message);
    }

    int error = attach_handle(&message, s->state_fd);
    if (!error && s->kind == DMA_BUF) {
        /* gpud の呼出端には INSPECT 権限がない。 */
        if (ipc_attach(&message, s->handle, PACHA_R_CALL | PACHA_R_TRANSFER)) error = -EMFILE;
    } else if (!error && s->handle >= 0 && s->kind != QUEUE) {
        error = attach_handle(&message, s->handle);
    }
    if (!error && s->kind == FIFO && s->writer >= 0) {
        error = attach_handle(&message, s->writer);
    }
    if (!error && s->input) error = attach_handle(&message, s->input_fd);
    if (!error && s->monitor) {
        error = attach_handle(&message, s->monitor_fd);
    }
    if (error) {
        return error;
    }

    int snapshot = -1;
    if (s->file) {
        snapshot = save_snapshot(s->file, &entry, &message);
        if (snapshot < 0) {
            return snapshot;
        }
    }

    error = stage_record(args, entry, &message);
    if (snapshot >= 0) {
        pacha_sys_fd_close(snapshot);
    }
    return error;
}

static struct virtual_file *read_snapshot(int fd, size_t size)
{
    if (size < sizeof(struct virtual_file) || size > INT32_MAX) {
        return NULL;
    }

    size_t bytes = (size + 4095) & ~(size_t)4095;
    const struct virtual_file *copy = file_readonly_window(fd, bytes);
    if (!copy) {
        return NULL;
    }
    struct virtual_file *file = malloc(sizeof *file);
    if (file) {
        *file = *copy;
        file->path[sizeof file->path - 1] = 0;
        file->size = size - sizeof *file;
        file->capacity = file->size;
        file->data = malloc(file->size + 1);
        if (file->data) {
            memcpy(file->data, copy + 1, file->size);
            file->data[file->size] = 0;
        } else {
            free(file);
            file = NULL;
        }
    }
    file_unmap_window((void *)copy, bytes);
    return file;
}

static bool valid_count(enum kind kind, unsigned count)
{
    switch (kind) {
    case QUEUE:
    case SIGNALS:
    case LOCAL_SOCKET:
        return count == 1;
    case FIFO:
        return count == 2 || count == 3;
    case INPUT_DEVICE:
    case NOTIFY:
        return count == 3;
    case PIPE_IN:
    case PIPE_OUT:
    case TIMER:
    case COUNTER:
    case MEMFILE:
    case DMA_BUF:
    case VIRTUAL:
    case TERMINAL:
    case NETWORK_TUN:
    case NETWORK_SOCKET:
    case PIDFD:
        return count == 2;
    }
    return false;
}

int restore_description(const struct lprs_inherited *entry, struct ipc_inbox *box)
{
    unsigned count = box->delivery.message.count;
    if (!valid_count(entry->kind, count)) {
        return -EPROTO;
    }

    int handle = -1;
    if (count >= 2 && entry->kind != VIRTUAL) {
        handle = ipc_detach(box, 1);
    }

    int fd = import_stream_at(entry->index, entry->kind, handle, 0, ipc_detach(box, 0));
    if (fd < 0) {
        return fd;
    }

    struct description *s = description_for(fd);
    if (s->kind == PIPE_IN || s->kind == PIPE_OUT || s->kind == MEMFILE || s->kind == DMA_BUF ||
        s->kind == COUNTER || s->kind == TIMER || s->kind == SIGNALS || s->kind == TERMINAL ||
        s->kind == NOTIFY) {
        s->origin = entry->ofd;
    }
    s->clock = entry->clock;
    s->token = entry->token;
    if (s->kind == FIFO) {
        s->writer = count == 3 ? ipc_detach(box, 2) : -1;
    } else if (s->kind == INPUT_DEVICE) {
        int rc = input_restore(s, ipc_detach(box, 2));
        if (rc) return rc;
    } else if (s->kind == NOTIFY) {
        s->monitor_fd = ipc_detach(box, 2);
        s->monitor = unix_map(s->monitor_fd, monitor_bytes());
        if (!s->monitor) {
            return -ENOMEM;
        }
        monitor_link(s);
    } else if (s->kind == VIRTUAL) {
        s->file = read_snapshot(box->delivery.message.fd[1], entry->handle);
        if (!s->file) {
            return -ENOMEM;
        }
    }
    return fd;
}
