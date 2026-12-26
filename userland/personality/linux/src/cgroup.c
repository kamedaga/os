#define _GNU_SOURCE
#include "virtual.h"
#include "../../../filed/include/filed/wire.h"
#include <dirent.h>
#include <string.h>

bool cgroup_path(const char *path)
{
    size_t n = sizeof CGROUP_ROOT - 1;
    return !strncmp(path, CGROUP_ROOT, n) && (!path[n] || path[n] == '/');
}

static int entries(struct virtual_file *v, const char *page, size_t size)
{
    while (size) {
        unsigned kind = (unsigned char)*page++;
        --size;
        size_t n = strnlen(page, size);
        if (!n || n == size || kind >= LPRS_CGROUP_KIND_COUNT) return -EIO;
        add_entry(v, page, kind == LPRS_CGROUP_DIRECTORY ? DT_DIR : DT_REG);
        page += n + 1;
        size -= n + 1;
    }
    return v->error;
}

static int exchange(struct lprs_cg *req, const void *input, struct virtual_file *output)
{
    if (req->length >= 4096) return -E2BIG;
    struct pacha_alloc alloc = {{-1, 0, PACHA_R_READ | PACHA_R_WRITE | PACHA_R_TRANSFER}, 4096};
    int memory = pacha_sys_memory_create(alloc);
    if (memory < 0) return -ENOMEM;
    char *page = (void *)file_map_window(memory, 4096);
    if (!page) {
        pacha_sys_fd_close(memory);
        return -ENOMEM;
    }
    if (input) memcpy(page, input, req->length);
    req->op = LPRS_CGROUP;
    int rc;
    do {
        struct pacha_message msg;
        ipc_message(&msg, req, sizeof *req);
        ipc_attach(&msg, memory, PACHA_R_READ | PACHA_R_WRITE);
        struct ipc_inbox box = IPC_INBOX_INIT;
        struct pacha_receive limit = {sizeof *req, 0, PACHA_FOREVER};
        rc = ipc_call(job_port(), &msg, limit, &box);
        if (!rc && box.delivery.message.size == sizeof *req) {
            memcpy(req, box.delivery.message.data, sizeof *req);
            rc = req->length > 4096 ? -EIO : req->result;
        } else rc = -EIO;
        ipc_release(&box);
        if (rc || !output) break;
        if (req->action == LPRS_CGROUP_LIST) rc = entries(output, page, req->length);
        else {
            append_bytes(output, page, req->length);
            rc = output->error;
        }
    } while (!rc && req->offset);
    file_unmap_window(page, 4096);
    pacha_sys_fd_close(memory);
    return rc;
}

int cgroup_watch(const char *path, uint64_t *id, uint64_t *sequence)
{
    const char *name = path + sizeof CGROUP_ROOT - 1;
    struct lprs_cg r = {.action = LPRS_CGROUP_LOOKUP, .length = strlen(name)};
    int rc = exchange(&r, name, NULL);
    if (rc) return rc;
    if (r.kind != LPRS_CGROUP_EVENTS) return -EOPNOTSUPP;
    *id = r.id;
    *sequence = r.sequence;
    return 0;
}

/* 監視中の照会はパスやデータ用の共有ページを必要としない。 */
int cgroup_sequence(uint64_t id, uint64_t *sequence)
{
    struct lprs_cg req = {.op = LPRS_CGROUP, .action = LPRS_CGROUP_STAT, .id = id,
                          .kind = LPRS_CGROUP_EVENTS};
    struct pacha_message msg;
    ipc_message(&msg, &req, sizeof req);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {sizeof req, 0, PACHA_FOREVER};
    int rc = ipc_call(job_port(), &msg, limit, &box);
    if (!rc && box.delivery.message.size == sizeof req) {
        memcpy(&req, box.delivery.message.data, sizeof req);
        rc = req.result;
        if (!rc) *sequence = req.sequence;
    } else rc = -EIO;
    ipc_release(&box);
    return rc;
}

int cgroup_lookup(struct virtual_file *v)
{
    const char *name = v->path + sizeof CGROUP_ROOT - 1;
    struct lprs_cg r = {.action = LPRS_CGROUP_LOOKUP, .length = strlen(name),
                        .anchor = v->cgroup_id};
    int rc = exchange(&r, name, NULL);
    if (rc) return rc;
    v->device = CGROUP;
    v->cgroup_id = r.id;
    v->cgroup_kind = r.kind;
    v->st.st_ino = (r.id + 1) * 8 + r.kind;
    if (r.kind == LPRS_CGROUP_DIRECTORY) v->st.st_mode = S_IFDIR | 0755;
    else if (r.kind == LPRS_CGROUP_PROCS || r.kind == LPRS_CGROUP_SUBTREE_CONTROL)
        v->st.st_mode = S_IFREG | 0644;
    else v->st.st_mode = S_IFREG | 0444;
    return 0;
}

int cgroup_change(const char *path, uint64_t anchor, int action)
{
    const char *name = path + sizeof CGROUP_ROOT - 1;
    struct lprs_cg r = {.action = action, .length = strlen(name), .anchor = anchor};
    return exchange(&r, name, NULL);
}

int cgroup_membership(struct virtual_file *v, int pid)
{
    struct lprs_cg r = {.action = LPRS_CGROUP_PATH, .pid = pid};
    append_text(v, "0::");
    int rc = exchange(&r, NULL, v);
    if (rc) return rc;
    append_text(v, "%s\n", r.removed ? " (deleted)" : "");
    return v->error;
}

int cgroup_stat(const struct virtual_file *v)
{
    struct lprs_cg r = {.action = LPRS_CGROUP_STAT, .id = v->cgroup_id, .kind = v->cgroup_kind};
    return exchange(&r, NULL, NULL);
}

int cgroup_refresh(struct virtual_file *v)
{
    int action = S_ISDIR(v->st.st_mode) ? LPRS_CGROUP_LIST : LPRS_CGROUP_READ;
    struct lprs_cg r = {.action = action, .id = v->cgroup_id, .kind = v->cgroup_kind};
    v->size = 0;
    v->error = 0;
    return exchange(&r, NULL, v);
}

long cgroup_write_file(struct virtual_file *v, const void *data, size_t size)
{
    if (size >= 4096) return -E2BIG;
    struct lprs_cg r = {.action = LPRS_CGROUP_WRITE, .id = v->cgroup_id,
                        .kind = v->cgroup_kind, .length = size};
    int rc = exchange(&r, data, NULL);
    return rc ? rc : (long)size;
}
