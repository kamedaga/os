#include "terminal.h"
#include "../include/lpr_supervisor/script.h"
#include "exec.h"
#include "../../filed/include/filed/derive.h"

#include <elf.h>
#include <errno.h>
#include <pacha/capsule.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>

/* FileD から直接受け取った端点だけを次の Task に渡す。
 * 呼出元から渡されるのは一回限りの引換券で、共有窓は引き継がない。 */
struct inherited_file {
    struct inherited_file *next;
    struct lprs_inherited info;
    struct ipc_inbox copy;
};

void release_files(struct inherited_file *files)
{
    while (files) {
        struct inherited_file *next = files->next;
        ipc_release(&files->copy);
        free(files);
        files = next;
    }
}

/* 旧 Task から受け付けるのは Memory と入出力オブジェクトだけ。
 * 受付端や Task 制御権を新しいプログラムへ持ち込ませない。 */
int stage_stream(struct exec_plan *plan, struct ipc_inbox *box)
{
    if (!plan || !plan->after) {
        return -ESTALE;
    }

    const struct pacha_message *msg = &box->delivery.message;
    struct lprs_inherited entry;
    memcpy(&entry, msg->data, sizeof entry);
    if (entry.record < INHERIT_STREAM || entry.record > INHERIT_CLOSE ||
        (unsigned)entry.index >= (1u << 20)) {
        return -EINVAL;
    }

    if ((entry.record == INHERIT_STREAM) != (msg->count != 0)) {
        return -EINVAL;
    }

    for (unsigned i = 0; i < msg->count; ++i) {
        struct pacha_fd_info info;
        if (pacha_sys_fd_inspect(msg->fd[i], &info) || !(info.rights & PACHA_R_TRANSFER)) {
            return -EPERM;
        }

        if (!i && info.type != PACHA_MEMORY) {
            return -EINVAL;
        }

        switch (info.type) {
        case PACHA_MEMORY:
        case PACHA_PIPE_READ:
        case PACHA_PIPE_WRITE:
        case PACHA_EVENT:
        case PACHA_TIMER:
            break;
        default:
            return -EPERM;
        }
    }

    struct inherited_file *file = calloc(1, sizeof *file);
    if (!file) {
        return -ENOMEM;
    }

    file->info = entry;
    file->copy = *box;
    file->copy.delivery.reply = PACHA_NO_FD;
    for (unsigned i = 0; i < msg->count; ++i) {
        ipc_detach(box, i);
    }

    if (plan->last_stream) {
        plan->last_stream->next = file;
    } else {
        plan->streams = file;
    }

    plan->last_stream = file;
    ++plan->stream_count;
    return 0;
}

static int prepare_files(struct exec_plan *plan, int port, const struct lprs_arguments *args)
{
    if (args->stream_count != plan->stream_count) {
        return -EINVAL;
    }
    unsigned count = args->file_count;
    if (count > sizeof args->strings / sizeof(struct lprs_exec_file)) {
        return -E2BIG;
    }

    const char *cursor = args->strings + sizeof args->strings;
    for (unsigned i = 0; i < count; ++i) {
        struct lprs_exec_file entry;
        cursor -= sizeof entry;
        memcpy(&entry, cursor, sizeof entry);

        if (entry.index < 0 || entry.index >= (1 << 20) || entry.standard < -1 ||
            entry.standard > 2) {
            return -EINVAL;
        }

        struct inherited_file *file = calloc(1, sizeof *file);
        if (!file) {
            return -ENOMEM;
        }

        file->next = plan->files;
        plan->files = file;
        file->info.index = entry.index;
        file->info.standard = entry.standard;
        file->info.ofd = entry.ofd;

        if (entry.standard < 0) {
            int error = file_inherit(port, entry.ticket, &file->copy, &file->info.handle);
            if (error) {
                return error;
            }
        }
    }

    return 0;
}

void take_file(struct inherited_file **files, struct ipc_inbox *request)
{
    struct inherited_file *file = *files;
    struct pacha_message reply;
    if (!file) {
        ipc_message(&reply, NULL, 0);
        ipc_reply(request, &reply);
        return;
    }

    ipc_message(&reply, &file->info, sizeof file->info);
    if (file->info.record != INHERIT_FILE) {
        const struct pacha_message *copy = &file->copy.delivery.message;
        for (unsigned i = 0; i < copy->count; ++i) {
            ipc_attach(&reply, copy->fd[i], copy->rights[i]);
        }
    } else if (file->info.standard < 0) {
        const uint32_t *fds = file->copy.delivery.message.fd;
        ipc_attach(&reply, fds[0], PACHA_R_CALL);
        ipc_attach(&reply, fds[1], PACHA_R_READ | PACHA_R_WRITE);
    }

    if (!ipc_reply(request, &reply)) {
        *files = file->next;
        file->next = NULL;
        release_files(file);
    }
}

static void close_image(struct executable *image)
{
    if (image->bytes) {
        file_unmap_window(image->bytes, image->length);
    }

    if (image->memory >= 0) {
        pacha_sys_fd_close(image->memory);
    }

    if (image->file.fd >= 0) {
        file_close(&image->file);
    }
}

void discard_exec(struct exec_plan *plan)
{
    if (!plan) {
        return;
    }

    discard_exec(plan->script);
    release_files(plan->files);
    release_files(plan->streams);
    close_image(&plan->app);
    release_credentials(plan->before);
    release_credentials(plan->after);
    free(plan);
}

static int attributes(struct open_file *file, const struct file_credentials *ids,
                      bool interpreter, struct fs_exec_attributes *out)
{
    struct fs_exec_request query = {
        .no_new_privs = ids->caps.no_new_privs,
        .interpreter = interpreter,
    };
    strcpy(query.target, ids->labels.exec);
    memcpy(file->window, &query, sizeof query);

    struct file_request request = {.op = FILE_EXEC_ATTRIBUTES};
    int error = file_call(file, request, NULL);
    if (error) {
        return error;
    }

    memcpy(out, file->window, sizeof *out);
    return 0;
}

/* ELF の一時領域も Workload の予算に含める。旧 Task が受け取るのは
 * 読取り専用の写像だけで、元のファイル端点は Supervisor に残る。 */
static int read_image(struct executable *image)
{
    size_t size = image->attributes.size;
    if (size < 2 || size > INT32_MAX) {
        return -ENOEXEC;
    }

    image->length = (size + 4095) & ~(size_t)4095;
    struct pacha_alloc allocation = {
        {LPRS_FACTORY, 0, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_TRANSFER},
        image->length,
    };

    image->memory = pacha_sys_memory_create(allocation);
    if (image->memory < 0) {
        return -ENOMEM;
    }

    image->bytes = file_map_window(image->memory, image->length);
    if (!image->bytes) {
        return -ENOMEM;
    }

    size_t offset = 0;
    while (offset < size) {
        long n = file_read(&image->file, image->bytes + offset, size - offset, offset);
        if (n < 0) {
            return n;
        }

        if (!n || (size_t)n > size - offset) {
            return -EIO;
        }

        offset += n;
    }

    if (!memcmp(image->bytes, "#!", 2)) {
        return 0;
    }
    if (size < sizeof(Elf64_Ehdr) || memcmp(image->bytes, ELFMAG, SELFMAG)) {
        return -ENOEXEC;
    }

    return 0;
}

static int open_image(struct executable *image, const struct credentials *caller,
                      const struct lprs_image_path *path, bool interpreter)
{
    int port =
        file_issue(LPRS_FILES, caller->memory, caller->ids->count, FILE_DERIVE_EXEC, NULL);
    if (port < 0) {
        return port;
    }

    struct open_file file;
    struct ipc_inbox directory = IPC_INBOX_INIT;
    uint64_t handle = 0;
    int error = 0;
    if (path->directory.first || path->directory.second) {
        error = file_inherit(port, path->directory, &directory, &handle);
    }

    if (!error) {
        error = file_openat(port, handle, path->name, path->flags, 0, 1, &file);
    }
    ipc_release(&directory);
    pacha_sys_fd_close(port);

    if (error) {
        return error;
    }

    image->file = file;
    error = attributes(&image->file, caller->ids, interpreter, &image->attributes);
    if (error) {
        return error;
    }

    return read_image(image);
}

/* set-ID は最後の ELF から、SELinux の遷移先は最初の実行対象から得る。 */
static const struct executable *entrypoint(const struct exec_plan *plan)
{
    while (plan->script) {
        plan = plan->script;
    }
    return &plan->app;
}

static int prepare_transition(struct exec_plan *plan, bool threaded)
{
    const struct file_credentials *old = plan->before->ids;
    struct file_credentials next = *old;
    int error = exec_credentials(&next, &plan->app.attributes);
    if (error) {
        return error;
    }

    const char *domain = entrypoint(plan)->attributes.context;
    if (*domain) {
        strcpy(next.security.context, domain);
    }
    /* 通常の exec と同じ結果なら LPR 内で交換できる。
     * 新しく取得する権限は旧 Task に返さない。 */
    struct file_credentials ordinary = *old;
    credentials_after_exec(&ordinary);

    bool gain = next.caps.permitted & ~old->caps.permitted;
    const Elf64_Ehdr *elf = (const void *)plan->app.bytes;
    bool replace = threaded || elf->e_type == ET_EXEC;
    if (!replace && !gain && !memcmp(&next, &ordinary, sizeof next)) {
        return 0;
    }

    plan->after = allocate_credentials(old->count);
    if (!plan->after) {
        return -ENOMEM;
    }

    *plan->after->ids = next;
    memcpy(plan->after->ids->groups, old->groups, old->count * sizeof(uint32_t));
    return 0;
}

static int copy_path(int fd, struct lprs_image_path *path)
{
    size_t size = (sizeof *path + 4095) & ~(size_t)4095;
    const void *view = file_readonly_window(fd, size);
    if (!view) {
        return -EFAULT;
    }

    memcpy(path, view, sizeof *path);
    file_unmap_window((void *)view, size);
    if (!memchr(path->name, 0, sizeof path->name)) {
        return -ENAMETOOLONG;
    }
    return 0;
}

static int read_program(struct exec_plan *plan, int fd, int role, bool initial,
                        bool threaded)
{
    struct lprs_image_path path;
    int error = copy_path(fd, &path);
    if (error) {
        return error;
    }
    strcpy(plan->path, path.name[0] ? path.name : "execveat");
    error = open_image(&plan->app, plan->before, &path, role != IMAGE_PROGRAM);
    if (error) {
        return error;
    }

    if (!memcmp(plan->app.bytes, "#!", 2)) {
        if (role == IMAGE_LOADER || plan->depth >= 4) {
            return -ENOEXEC;
        }
        return 0;
    }
    if (role == IMAGE_LOADER) {
        return 0;
    }
    if (initial) {
        /* PID 1 は起動元が指定した主体で作成済み。別の主体での
         * 実行だけが許されたイメージをそのまま起動しない。 */
        const char *target = entrypoint(plan)->attributes.context;
        if (*target && strcmp(target, plan->before->ids->security.context)) {
            return -EACCES;
        }
        return 0;
    }
    return prepare_transition(plan, threaded);
}

void load_image(struct exec_plan **pending, struct credentials *caller, bool initial,
                int role, bool threaded, struct ipc_inbox *box)
{
    struct exec_plan *plan = calloc(1, sizeof *plan);
    struct lprs_load_result reply = {.result = -ENOMEM};
    struct pacha_message response;

    if (role == IMAGE_PROGRAM) {
        discard_exec(*pending);
        *pending = NULL;
    }

    bool script = false;
    if (plan) {
        plan->app.file.fd = -1;
        plan->app.memory = -1;
        plan->before = retain_credentials(caller);
        reply.result = 0;
        if (role == IMAGE_SCRIPT_INTERPRETER) {
            struct exec_plan *prior = *pending;
            if (!prior || prior->before != caller || memcmp(prior->app.bytes, "#!", 2)) {
                reply.result = -ESTALE;
            } else {
                plan->depth = prior->depth + 1;
                plan->script = prior;
                *pending = NULL;
            }
        } else if (role != IMAGE_PROGRAM && role != IMAGE_LOADER) {
            reply.result = -EINVAL;
        }

        if (!reply.result) {
            int fd = box->delivery.message.fd[0];
            reply.result = read_program(plan, fd, role, initial, threaded);
        }
        if (!reply.result) {
            script = !memcmp(plan->app.bytes, "#!", 2);
            reply.size = plan->app.attributes.size;
            reply.replace = plan->after != NULL;
        }
    }

    ipc_message(&response, &reply, sizeof reply);
    if (!reply.result) {
        ipc_attach(&response, plan->app.memory, PACHA_R_READ);
    }

    int error = ipc_reply(box, &response);
    if (!error && (reply.replace || script)) {
        *pending = plan;
        return;
    }
    discard_exec(plan);
}

/* 権限遷移のときは、ゲストからリンカーのパスを受け取らない。 */
static int interpreter_path(const struct executable *image, const char **path)
{
    const Elf64_Ehdr *elf = (const void *)image->bytes;
    size_t size = image->attributes.size;

    if (elf->e_phentsize != sizeof(Elf64_Phdr) || elf->e_phoff > size) {
        return -ENOEXEC;
    }

    if (elf->e_phoff % 8 || elf->e_phnum > (size - elf->e_phoff) / sizeof(Elf64_Phdr)) {
        return -ENOEXEC;
    }

    const Elf64_Phdr *headers = (const void *)(image->bytes + elf->e_phoff);
    for (unsigned i = 0; i < elf->e_phnum; ++i) {
        const Elf64_Phdr *entry = &headers[i];
        if (entry->p_type != PT_INTERP) {
            continue;
        }

        if (*path || entry->p_offset >= size || entry->p_filesz > size - entry->p_offset) {
            return -ENOEXEC;
        }

        const char *name = (const char *)image->bytes + entry->p_offset;
        if (entry->p_filesz < 2 || name[0] != '/' || name[entry->p_filesz - 1]) {
            return -ENOEXEC;
        }

        *path = name;
    }

    return 0;
}

static int grant_session(struct capsule_spec *spec, bool terminal, int files, int requests)
{
    int error = grant_stdio(spec, terminal, true);
    if (error) {
        return error;
    }

    error = capsule_grant(spec, files, LPRS_FILES, PACHA_R_CALL);
    if (error) {
        return error;
    }

    return capsule_grant(spec, requests, LPRS_PROCESS, LPRS_CLIENT);
}

static int spawn_image(struct exec_plan *plan, struct lprs_start *start,
                       const struct executable *loader, const struct lprs_arguments *args,
                       struct replacement *out)
{
    struct pacha_pair pair;
    int error = ipc_pair(8, LPRS_CLIENT | PACHA_R_TRANSFER, LPRS_PORT_RIGHTS, &pair);
    if (error) {
        return -EMFILE;
    }

    int files = file_connection(plan->after);
    if (files < 0) {
        pacha_sys_fd_close(pair.first);
        pacha_sys_fd_close(pair.second);
        return files;
    }

    uint64_t previous = plan->before->ids->caps.permitted;
    uint64_t current = plan->after->ids->caps.permitted;
    bool changed_domain = strcmp(plan->before->ids->security.context,
                                 plan->after->ids->security.context) != 0;
    start->gained_caps = changed_domain || (current & ~previous) != 0;
    start->program_size = plan->app.attributes.size;
    start->loader_size = loader->attributes.size;

    struct capsule_blob blobs[] = {
        {LPRS_HEADER, start, sizeof *start},
        {LPRS_EXEC_ARGS, args, sizeof *args},
        {LPRS_PACKED, plan->app.bytes, start->program_size},
        {LPRS_PACKED + plan->app.length, loader->bytes, start->loader_size},
    };

    struct capsule_placement placement = {LPRS_JOB, LPRS_FACTORY};
    struct capsule_spec spec = {
        .name = plan->path,
        .elf = (const void *)LPRS_IMAGE,
        .size = start->image_bytes,
        .inherit_affinity = 1,
        .placement = &placement,
        .self_rights = PACHA_R_SPAWN | PACHA_R_EXEC | PACHA_R_INSPECT | PACHA_R_SIGNAL,
        .blobs = blobs,
        .blob_count = start->loader_size ? 4 : 3,
        .file_port = LPRS_FILES,
    };

    struct capsule_task child = CAPSULE_TASK_INIT;
    error = prepare_files(plan, files, args);
    if (error) {
        pacha_sys_fd_close(pair.first);
        pacha_sys_fd_close(pair.second);
        pacha_sys_fd_close(files);
        return error;
    }

    struct inherited_file **tail = &plan->files;
    while (*tail) {
        tail = &(*tail)->next;
    }
    *tail = plan->streams;
    plan->streams = NULL;

    error = grant_session(&spec, start->terminal, files, pair.first);
    if (!error) {
        error = capsule_task_spawn(&spec, &child);
    }

    pacha_sys_fd_close(pair.first);
    pacha_sys_fd_close(files);

    if (error) {
        pacha_sys_fd_close(pair.second);
        return -EAGAIN;
    }

    out->task = child.task;
    out->port = pair.second;
    return 0;
}

/* 権限を伴うスクリプトの実行では、旧 Task が選んだ別の
 * インタプリタや追加オプションへ新しい主体を渡さない。 */
static bool take_argument(const char **next, const char *end, const char *expected)
{
    size_t length = strlen(expected) + 1;
    if ((size_t)(end - *next) < length || memcmp(*next, expected, length)) {
        return false;
    }
    *next += length;
    return true;
}

static int check_scripts(const struct exec_plan *plan, const struct lprs_arguments *args)
{
    const char *next = args->strings;
    const char *end = next + sizeof args->strings;
    unsigned count = 1;
    if (!plan->script) {
        return 0;
    }
    if (!take_argument(&next, end, plan->path)) {
        return -EACCES;
    }
    while (plan->script) {
        const struct exec_plan *script = plan->script;
        struct script_line line;
        int error = parse_script(&line, script->app.bytes, script->app.attributes.size);
        if (error) {
            return error;
        }
        if (*line.option) {
            if (!take_argument(&next, end, line.option)) {
                return -EACCES;
            }
            ++count;
        }
        if (strcmp(line.program, plan->path) || !take_argument(&next, end, script->path)) {
            return -EACCES;
        }
        ++count;
        plan = script;
    }
    return count <= args->argc ? 0 : -EACCES;
}

int start_replacement(struct exec_plan *plan, const struct lprs_start *start, int args_fd,
                      struct replacement *out)
{
    const char *path = NULL;
    int error = interpreter_path(&plan->app, &path);
    if (error) {
        return error;
    }

    struct executable loader = {.file.fd = -1, .memory = -1};
    if (path) {
        struct lprs_image_path interpreter = {0};
        if (strnlen(path, sizeof interpreter.name) == sizeof interpreter.name) {
            return -ENAMETOOLONG;
        }
        strcpy(interpreter.name, path);
        error = open_image(&loader, plan->after, &interpreter, true);
        if (error) {
            close_image(&loader);
            return error;
        }
    }

    /* 検査後の属性変更があれば、最初の判定を使って起動しない。 */
    for (struct exec_plan *step = plan; step && !error; step = step->script) {
        struct fs_exec_attributes current;
        error = attributes(&step->app.file, step->before->ids, step->script != NULL, &current);
        if (!error && memcmp(&current, &step->app.attributes, sizeof current)) {
            error = -EAGAIN;
        }
    }

    size_t bytes = (sizeof(struct lprs_arguments) + 4095) & ~(size_t)4095;
    /* 検査と新 Task へのコピーには同じ内容を使う。 */
    struct lprs_arguments *args = NULL;
    if (!error) {
        args = malloc(sizeof *args);
        if (!args) {
            error = -ENOMEM;
        }
    }
    if (!error) {
        const void *view = file_readonly_window(args_fd, bytes);
        if (!view) {
            error = -EFAULT;
        } else {
            memcpy(args, view, sizeof *args);
            file_unmap_window((void *)view, bytes);
        }
    }

    if (!error) {
        error = check_scripts(plan, args);
    }
    if (!error) {
        struct lprs_start header = *start;
        uint64_t unmaskable = (UINT64_C(1) << (SIGKILL - 1)) | (UINT64_C(1) << (SIGSTOP - 1));
        header.signal_mask = args->blocked & ~unmaskable;
        out->blocked = header.signal_mask;
        error = spawn_image(plan, &header, &loader, args, out);
    }

    free(args);
    close_image(&loader);
    return error;
}
