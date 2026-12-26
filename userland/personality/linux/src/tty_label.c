#include "virtual.h"
#include "../../../filed/include/filed/wire.h"
#include "../../../../kobox2/linux-sandbox/kobox/boot/fs_xattr.h"
#include <string.h>
#include <sys/xattr.h>

static const char attribute[] = "security.selinux";

/* /dev/tty は制御端末を参照する。FD と slave のパスは setsid 後も元の slave を指す。 */
static int exchange_label(char *label, bool set, const struct terminal_ref *tty)
{
    struct pacha_alloc alloc = {
        {-1, 0, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_TRANSFER}, 4096
    };
    int memory = pacha_sys_memory_create(alloc);
    if (memory < 0) {
        return -ENOMEM;
    }
    unsigned char *window = file_map_window(memory, 4096);
    if (!window) {
        pacha_sys_fd_close(memory);
        return -ENOMEM;
    }
    if (set) {
        memcpy(window, label, FILE_CONTEXT_BYTES);
    }

    struct lprs_tty request = {
        .op = LPRS_TTY_LABEL,
        .target = set,
        .number = tty->number,
        .key = {tty->key[0], tty->key[1]},
    };
    struct pacha_message message;
    ipc_message(&message, &request, sizeof request);
    ipc_attach(&message, memory, PACHA_R_READ | PACHA_R_WRITE);
    struct lprs_response response = {.result = -EIO};
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof response, 0, PACHA_FOREVER};
    int error = ipc_call(job_port(), &message, limit, &box);
    if (!error && box.delivery.message.size == sizeof response) {
        memcpy(&response, box.delivery.message.data, sizeof response);
    }
    ipc_release(&box);
    if (!response.result && !set) {
        memcpy(label, window, FILE_CONTEXT_BYTES);
    }
    file_unmap_window(window, 4096);
    pacha_sys_fd_close(memory);
    return response.result;
}

static int set_label(const char *value, size_t size, unsigned flags, const struct terminal_ref *tty)
{
    if (flags & XATTR_CREATE) {
        return -EEXIST;
    }
    if (!size || size > FILE_CONTEXT_BYTES) {
        return -EINVAL;
    }
    if (value[size - 1] == 0) {
        --size;
    }
    if (!size || size >= FILE_CONTEXT_BYTES || memchr(value, 0, size)) {
        return -EINVAL;
    }
    char label[FILE_CONTEXT_BYTES] = {0};
    memcpy(label, value, size);
    return exchange_label(label, true, tty);
}

long tty_xattr(unsigned op, const struct terminal_ref *tty, const char *name, void *value, size_t size,
               unsigned flags)
{
    if (op != FS_XATTR_LIST && strcmp(name, attribute)) {
        return op == FS_XATTR_GET ? -ENODATA : -EOPNOTSUPP;
    }
    if (op == FS_XATTR_REMOVE) {
        return -EPERM;
    }
    if (op == FS_XATTR_SET) {
        return set_label(value, size, flags, tty);
    }

    char label[FILE_CONTEXT_BYTES];
    int error = exchange_label(label, false, tty);
    if (error) {
        return error;
    }
    const char *text = op == FS_XATTR_LIST ? attribute : label;
    size_t length = strlen(text) + 1;
    if (size) {
        if (size < length) {
            return -ERANGE;
        }
        memcpy(value, text, length);
    }
    return length;
}
