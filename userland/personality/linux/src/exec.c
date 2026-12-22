#define _GNU_SOURCE
#include <fcntl.h>
#include "virtual.h"
#include "../../../filed/include/filed/wire.h"
#include <string.h>
#include <stdlib.h>

static size_t page_bytes(size_t length)
{
    return (length + 4095) & ~(size_t)4095;
}

/* 渡した領域に対する書き込みは送信前に終える。 */
static int send_input(int op, int target, const void *data, size_t length,
                      struct ipc_inbox *box, struct pacha_receive limit)
{
    if (reserve_handles(3)) {
        return -EMFILE;
    }

    size_t bytes = page_bytes(length);
    struct pacha_alloc allocation = {
        {PACHA_NO_FD, 0, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_TRANSFER},
        bytes,
    };

    int fd = pacha_sys_memory_create(allocation);
    if (fd < 0) {
        return -ENOMEM;
    }

    void *window = file_map_window(fd, bytes);
    if (!window) {
        pacha_sys_fd_close(fd);
        return -ENOMEM;
    }

    memcpy(window, data, length);
    file_unmap_window(window, bytes);

    struct lprs_request request = {.op = op, .target = target};
    struct pacha_message msg;
    ipc_message(&msg, &request, sizeof request);
    ipc_attach(&msg, fd, PACHA_R_READ);

    int error = ipc_call(job_port(), &msg, limit, box);
    pacha_sys_fd_close(fd);

    return error ? -EIO : 0;
}

int __pacha_files_offer(int, struct file_ticket *);

int exec_image(const char *path, int dir, unsigned flags, int interpreter,
               struct lprs_load_result *image, const void **view)
{
    size_t length = strnlen(path, FILE_PATH_MAX);
    if (length == FILE_PATH_MAX) {
        return -ENAMETOOLONG;
    }

    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof *image, 1, PACHA_FOREVER};

    struct lprs_image_path input = {.flags = flags};
    memcpy(input.name, path, length + 1);
    if (*path != '/' && dir != AT_FDCWD) {
        int native = native_file(dir);
        if (native < 3) {
            return -EBADF;
        }
        int error = __pacha_files_offer(native, &input.directory);
        if (error) {
            return error;
        }
    }

    int error = send_input(LPRS_LOAD_IMAGE, interpreter, &input, sizeof input, &box, limit);
    const struct pacha_message *reply = &box.delivery.message;

    if (!error && reply->size != sizeof *image) {
        error = -EPROTO;
    }

    if (!error) {
        memcpy(image, reply->data, sizeof *image);
        error = image->result;
    }

    if (!error && (reply->count != 1 || reply->rights[0] != PACHA_R_READ)) {
        error = -EPROTO;
    }

    if (!error) {
        *view = file_readonly_window(reply->fd[0], page_bytes(image->size));
        if (!*view) {
            error = -ENOMEM;
        }
    }

    ipc_release(&box);
    return error;
}

void exec_unmap(const void *view, size_t length)
{
    file_unmap_window((void *)view, page_bytes(length));
}

static int append_strings(char *const list[], struct lprs_arguments *args, unsigned *count,
                          size_t *used)
{
    for (unsigned i = 0; list && list[i]; ++i) {
        if (args->argc + args->envc >= LPRS_ARG_COUNT) {
            return -E2BIG;
        }

        size_t available = sizeof args->strings - *used;
        size_t size = strnlen(list[i], available);
        if (size == available) {
            return -E2BIG;
        }

        memcpy(args->strings + *used, list[i], size + 1);
        *used += size + 1;
        ++*count;
    }

    return 0;
}

int exec_replace(const char *path, char *const argv[], char *const env[])
{
    struct lprs_arguments *args = calloc(1, sizeof *args);
    if (!args) {
        return -ENOMEM;
    }

    strcpy(args->path, path);
    strcpy(args->cwd, working_directory());
    save_limits(args);
    args->blocked = signal_mask();

    size_t used = 0;
    int error = append_strings(argv, args, &args->argc, &used);
    if (!error) {
        error = append_strings(env, args, &args->envc, &used);
    }

    if (!error) {
        error = pack_exec_files(args, used);
    }

    struct ipc_inbox box = IPC_INBOX_INIT;
    struct lprs_response response;
    struct pacha_receive limit = {sizeof response, 0, PACHA_FOREVER};

    if (!error) {
        error = send_input(LPRS_REPLACE_IMAGE, 0, args, sizeof *args, &box, limit);
    }

    free(args);

    /* 成功した場合、旧 Task はこの呼出しから復帰しない。 */
    if (!error && box.delivery.message.size == sizeof response) {
        memcpy(&response, box.delivery.message.data, sizeof response);
        error = response.result;
    }

    ipc_release(&box);
    return error ? error : -EIO;
}

int resume_exec(registers *context)
{
    const struct lprs_arguments *args = (const void *)LPRS_EXEC_ARGS;
    if (args->argc > LPRS_ARG_COUNT || args->envc > LPRS_ARG_COUNT - args->argc) {
        return -E2BIG;
    }

    if (!memchr(args->path, 0, sizeof args->path) || !memchr(args->cwd, 0, sizeof args->cwd)) {
        return -EINVAL;
    }

    char *strings[LPRS_ARG_COUNT + 2] = {0};
    char **env = strings + args->argc + 1;
    const char *cursor = args->strings;
    if (args->file_count > sizeof args->strings / sizeof(struct lprs_exec_file)) {
        return -E2BIG;
    }

    size_t reserved = args->file_count * sizeof(struct lprs_exec_file);
    const char *end = cursor + sizeof args->strings - reserved;

    for (unsigned i = 0; i < args->argc + args->envc; ++i) {
        const char *nul = memchr(cursor, 0, end - cursor);
        if (!nul) {
            return -EINVAL;
        }

        unsigned index = i < args->argc ? i : i + 1;
        strings[index] = (char *)cursor;
        cursor = nul + 1;
    }

    restore_limits(args);
    int error = restore_exec_files(args);
    if (error) {
        return error;
    }

    restore_cwd(args->cwd);
    restore_signals(launch_info());
    return load_program(context, args->path, strings, env);
}
