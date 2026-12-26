#define _GNU_SOURCE
#include "seccomp.h"
#include "virtual.h"
#include "../../../filed/include/filed/credential_memory.h"
#include <pacha/channel.h>
#include <stdio.h>
#include <string.h>
#include <dirent.h>

/* 画像を入れ替える前に argv を送る。先頭に実行パスを置き、argv[0] と
 * 異なる場合にも exe と cmdline がそれぞれ正しい値を返せるようにする。 */
static int exchange(const void *input, size_t size, void *output, size_t bytes)
{
    struct pacha_message msg;
    ipc_message(&msg, input, size);
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_receive limit = {bytes, 0, PACHA_FOREVER};
    int rc = ipc_call(job_port(), &msg, limit, &box);
    if (!rc && box.delivery.message.size == bytes) memcpy(output, box.delivery.message.data, bytes);
    else rc = -EIO;
    ipc_release(&box);
    return rc;
}

void publish_program(const char *path, char *const argv[])
{
    char image[LPRS_IMAGE_TEXT];
    size_t size = 0;
    for (const char *part = path; part && size < sizeof image; part = argv ? *argv++ : NULL) {
        size_t n = strnlen(part, sizeof image - size - 1);
        memcpy(image + size, part, n);
        size += n;
        image[size++] = 0;
    }
    struct lprs_path msg = {.request.op = LPRS_PROC_WRITE};
    for (size_t offset = 0; offset < size;) {
        size_t count = size - offset;
        if (count > sizeof msg.path) count = sizeof msg.path;
        msg.request.target = offset;
        msg.request.value = size;
        memcpy(msg.path, image + offset, count);
        struct lprs_response result;
        if (exchange(&msg, sizeof msg, &result, sizeof result) || result.result) break;
        offset += count;
    }
}

static int image_text(int pid, char *data)
{
    int used = 0, image_id = 0;
    while (used < LPRS_IMAGE_TEXT) {
        struct lprs_request req = {LPRS_PROC_READ, pid, used};
        struct lprs_path msg;
        if (exchange(&req, sizeof req, &msg, sizeof msg)) return -EIO;
        int n = msg.request.value;
        if (n < 0) return n;
        if (used && image_id != msg.request.target) return -EAGAIN;
        image_id = msg.request.target;
        if ((size_t)n > sizeof msg.path || n > LPRS_IMAGE_TEXT - used) return -EIO;
        memcpy(data + used, msg.path, n);
        used += n;
        if ((size_t)n < sizeof msg.path) break;
    }
    return used;
}

void append_regions(struct virtual_file *v, uintptr_t start, uintptr_t end, const char *name)
{
    while (start < end) {
        struct pacha_region region;
        if (pacha_sys_memory_query(PACHA_LIBC_SELF, (struct pacha_value){start}, &region)) {
            start += 4096;
            continue;
        }
        uint64_t stop = region.end < end ? region.end : end;
        if (stop <= start) break;
        /* 同じ写像内でのページ単位の分割を Linux の別々の VMA にしない。 */
        while (stop < end) {
            struct pacha_region next;
            if (pacha_sys_memory_query(PACHA_LIBC_SELF, (struct pacha_value){stop}, &next) ||
                next.start != stop || next.end <= stop || next.protection != region.protection ||
                next.private_copy != region.private_copy ||
                next.offset != region.offset + stop - region.start) break;
            stop = next.end < end ? next.end : end;
        }
        int prot = region.protection;
        append_text(v, "%08lx-%08lx %c%c%c%c %08lx 00:00 0 %s\n", start, stop,
                    prot & 1 ? 'r' : '-', prot & 2 ? 'w' : '-', prot & 4 ? 'x' : '-',
                    region.private_copy ? 'p' : 's', region.offset + start - region.start, name);
        start = stop;
    }
}

static void status(struct virtual_file *v, const struct lprs_proc *p, int tid)
{
    const char *state = p->state == 'Z' ? "zombie" : p->state == 'T' ? "stopped" : "running";
    append_text(v, "Name:\t%s\nState:\t%c (%s)\nTgid:\t%d\nPid:\t%d\nPPid:\t%d\n",
                p->name, p->state, state, p->pid, tid, p->parent);
    const struct file_credentials *ids;
    struct lprs_identity info;
    if (read_credentials(p->pid, tid, &ids, &info)) {
        v->error = -ENOENT;
        return;
    }
    int maps = current_user_maps();
    if (maps < 0) {
        credential_unmap(ids, ids->count);
        v->error = maps;
        return;
    }
    struct file_ids u = ids->user, g = ids->group;
    append_text(v, "Uid:\t%u\t%u\t%u\t%u\nGid:\t%u\t%u\t%u\t%u\nGroups:\t",
                mapped_id(maps, USER_MAP_UID, u.real), mapped_id(maps, USER_MAP_UID, u.effective),
                mapped_id(maps, USER_MAP_UID, u.saved), mapped_id(maps, USER_MAP_UID, u.fs),
                mapped_id(maps, USER_MAP_GID, g.real), mapped_id(maps, USER_MAP_GID, g.effective),
                mapped_id(maps, USER_MAP_GID, g.saved), mapped_id(maps, USER_MAP_GID, g.fs));
    for (unsigned i = 0; i < ids->count; ++i)
        append_text(v, "%u ", mapped_id(maps, USER_MAP_GID, ids->groups[i]));
    append_text(v, "\nThreads:\t%d\n", p->threads);
    const struct linux_caps *c = info.private_users ? &info.local_caps : &ids->caps;
    append_text(v, "CapInh:\t%016lx\nCapPrm:\t%016lx\nCapEff:\t%016lx\n"
                "CapBnd:\t%016lx\nCapAmb:\t%016lx\nNoNewPrivs:\t%u\n",
                c->inheritable, c->permitted, c->effective, c->bounding, c->ambient, c->no_new_privs);
    unsigned mode, count;
    if (p->pid == process_id() && seccomp_status(tid, &mode, &count))
        append_text(v, "Seccomp:\t%u\nSeccomp_filters:\t%u\n", mode, count);
    credential_unmap(ids, ids->count);
}

static int descriptors(struct virtual_file *v, const char *path, int follow)
{
    if (!*path) {
        v->st.st_mode = S_IFDIR | 0500;
        for (int i = 0; i < file_limit(); ++i) {
            if (native_file(i) < 0 && !description_for(i)) continue;
            char name[16];
            snprintf(name, sizeof name, "%d", i);
            add_entry(v, name, DT_LNK);
        }
        return 0;
    }
    if (*path != '/') return -ENOENT;
    int fd = decimal(path + 1);
    if (fd < 0 || (native_file(fd) < 0 && !description_for(fd))) return -ENOENT;
    v->st.st_mode = S_IFLNK | 0700;
    if (follow) {
        v->alias = fd;
        return 0;
    }
    append_text(v, "%s", file_name(fd));
    return 0;
}

static int attributes(struct virtual_file *v, int pid, int tid, const char *rest)
{
    static const char *const names[ATTR_COUNT] = {
        [ATTR_CURRENT] = "current",
        [ATTR_PREVIOUS] = "prev",
        [ATTR_EXEC] = "exec",
        [ATTR_FSCREATE] = "fscreate",
        [ATTR_KEYCREATE] = "keycreate",
        [ATTR_SOCKCREATE] = "sockcreate",
    };
    if (!*rest) {
        v->st.st_mode = S_IFDIR | 0555;
        for (int i = 1; i < ATTR_COUNT; ++i) {
            add_entry(v, names[i], DT_REG);
        }
        return v->error;
    }
    if (*rest++ != '/') {
        return -ENOENT;
    }

    int attr = 1;
    while (attr < ATTR_COUNT && strcmp(rest, names[attr])) {
        ++attr;
    }
    if (attr == ATTR_COUNT) {
        return -ENOENT;
    }

    const struct file_credentials *ids;
    int error = read_credentials(pid, tid, &ids, NULL);
    if (error) {
        return error;
    }
    const char *values[ATTR_COUNT] = {
        [ATTR_CURRENT] = ids->security.context,
        [ATTR_PREVIOUS] = ids->labels.previous,
        [ATTR_EXEC] = ids->labels.exec,
        [ATTR_FSCREATE] = ids->security.fscreate,
        [ATTR_KEYCREATE] = ids->labels.keycreate,
        [ATTR_SOCKCREATE] = ids->labels.sockcreate,
    };
    v->attr = attr;
    v->attr_pid = pid;
    v->attr_tid = tid;
    v->st.st_mode = S_IFREG | (attr == ATTR_PREVIOUS ? 0444 : 0666);
    if (*values[attr]) {
        append_bytes(v, values[attr], strlen(values[attr]) + 1);
    }
    credential_unmap(ids, ids->count);
    return v->error;
}

static int proc_info(int pid, int tid, struct lprs_proc *p)
{
    struct lprs_request req = {LPRS_PROC_INFO, pid, tid};
    if (exchange(&req, sizeof req, p, sizeof *p)) return -EIO;
    return p->pid < 0 ? p->pid : 0;
}

int thread_name(char *name, bool set)
{
    if (!name) return -EFAULT;
    if (set) {
        struct lprs_path msg = {.request.op = LPRS_SET_COMM};
        /* 短い文字列の終端直後が未マップでも読み越さない。 */
        bool readable = guest_accessible(name, LPRS_COMM_BYTES - 1, PACHA_VM_READ);
        for (unsigned i = 0; i < LPRS_COMM_BYTES - 1; ++i) {
            if (!readable && !guest_accessible(name + i, 1, PACHA_VM_READ)) return -EFAULT;
            msg.path[i] = name[i];
            if (!msg.path[i]) break;
        }
        struct lprs_response reply;
        if (exchange(&msg, sizeof msg, &reply, sizeof reply)) return -EIO;
        return reply.result;
    }
    if (!guest_accessible(name, LPRS_COMM_BYTES, PACHA_VM_WRITE)) return -EFAULT;
    struct lprs_proc p;
    int rc = proc_info(process_id(), thread_id(), &p);
    if (!rc) memcpy(name, p.name, sizeof p.name);
    return rc;
}

static int task_directory(struct virtual_file *v, const struct lprs_proc *p, const char *rest)
{
    if (!*rest) {
        v->st.st_mode = S_IFDIR | 0555;
        int tid = 0;
        while ((tid = job_call(LPRS_THREAD_NEXT, p->pid, tid)) > 0) {
            char id[16];
            snprintf(id, sizeof id, "%d", tid);
            add_entry(v, id, DT_DIR);
            if (v->error) return v->error;
        }
        return tid;
    }
    if (*rest++ != '/') return -ENOENT;
    size_t len = strcspn(rest, "/");
    if (len > 10) return -ENOENT;
    char id[11] = {0};
    memcpy(id, rest, len);
    int tid = decimal(id);
    if (tid < 1 || job_call(LPRS_THREAD_NEXT, p->pid, tid - 1) != tid) return -ENOENT;
    rest += len;
    if (!*rest) {
        v->st.st_mode = S_IFDIR | 0555;
        add_entry(v, "attr", DT_DIR);
        add_entry(v, "status", DT_REG);
        add_entry(v, "comm", DT_REG);
    } else if (!strncmp(rest, "/attr", 5)) {
        return attributes(v, p->pid, tid, rest + 5);
    } else if (!strcmp(rest, "/status") || !strcmp(rest, "/comm")) {
        struct lprs_proc task;
        int rc = proc_info(p->pid, tid, &task);
        if (rc) return rc;
        if (!strcmp(rest, "/status")) status(v, &task, tid);
        else append_text(v, "%s\n", task.name);
    } else return -ENOENT;
    return v->error;
}

static int user_map_file(struct virtual_file *v, int pid, int kind)
{
    int maps = job_call(LPRS_USER_MAP, pid, 0);
    if (maps < 0) return maps;
    v->map_kind = kind;
    v->map_pid = pid;
    v->st.st_mode = S_IFREG | 0644;
    if (kind == USER_MAP_DENY_GROUPS)
        append_text(v, "%s\n", maps & USER_MAP_DENY_GROUPS ? "deny" : "allow");
    else if (!(maps & USER_MAP_PRIVATE))
        append_text(v, "%10u %10u %10u\n", 0u, 0u, UINT32_MAX);
    else if (maps & kind)
        append_text(v, "%10u %10u %10u\n", 0u, 0u, 1u);
    return v->error;
}

long write_user_map(const struct virtual_file *v, const void *buf, size_t bytes)
{
    /* 受理するのは単一の root 写像か、setgroups の不可逆な禁止のみ。 */
    if (!bytes || bytes > 64) return -EINVAL;
    char line[65];
    memcpy(line, buf, bytes);
    size_t n = bytes;
    if (line[n - 1] == '\n') --n;
    if (memchr(line, 0, n)) return -EINVAL;
    line[n] = 0;
    if (v->map_kind == USER_MAP_DENY_GROUPS) {
        if (strcmp(line, "deny")) return -EPERM;
    } else {
        const char *p = line;
        for (int i = 0; i < 3; ++i) {
            if (i && *p != ' ' && *p != '\t') return -EINVAL;
            p += strspn(p, " \t");
            if (*p++ != (i == 2 ? '1' : '0')) return -EPERM;
        }
        if (p[strspn(p, " \t")]) return -EINVAL;
    }
    int rc = job_call(LPRS_USER_MAP, v->map_pid, v->map_kind);
    return rc ? rc : (long)bytes;
}

int proc_lookup(struct virtual_file *v, int follow)
{
    const char *item = v->path + sizeof "/proc/" - 1;
    const char *slash = strchr(item, '/');
    size_t n = slash ? (size_t)(slash - item) : strlen(item);
    if (n == 11 && !memcmp(item, "thread-self", n)) {
        if (!slash && !follow) {
            v->st.st_mode = S_IFLNK | 0777;
            append_text(v, "%d/task/%d", process_id(), thread_id());
            return v->error;
        }
        char path[sizeof v->path];
        int len = snprintf(path, sizeof path, "/proc/%d/task/%d%s",
                           process_id(), thread_id(), slash ? slash : "");
        if (len < 0 || (size_t)len >= sizeof path) return -ENAMETOOLONG;
        strcpy(v->path, path);
        return proc_lookup(v, follow);
    }
    if (!n || n > 10) return -ENOENT;
    char number[11] = {0};
    memcpy(number, item, n);
    int pid = decimal(number);
    if (!strcmp(number, "self")) {
        pid = process_id();
        if (!slash && !follow) {
            v->st.st_mode = S_IFLNK | 0777;
            append_text(v, "%d", pid);
            return 0;
        }
    }
    if (pid < 1) return -ENOENT;
    struct lprs_proc p;
    int info_error = proc_info(pid, 0, &p);
    if (info_error) return info_error;
    v->st.st_uid = p.uid;
    v->st.st_gid = p.gid;
    v->st.st_mode = S_IFREG | 0444;
    if (!slash) {
        v->st.st_mode = S_IFDIR | 0555;
        const char *files[] = {"stat", "status", "comm", "cmdline", "mounts", "mountinfo", "cgroup",
                               "oom_score_adj", "uid_map", "gid_map", "setgroups", NULL};
        for (int i = 0; files[i]; ++i) add_entry(v, files[i], DT_REG);
        add_entry(v, "attr", DT_DIR);
        add_entry(v, "task", DT_DIR);
        add_entry(v, "exe", DT_LNK);
        if (pid == process_id()) add_entry(v, "cwd", DT_LNK);
        if (pid == process_id()) {
            add_entry(v, "fd", DT_DIR);
            add_entry(v, "maps", DT_REG);
        }
        return 0;
    }
    const char *name = slash + 1;
    if (!strncmp(name, "attr", 4)) {
        int tid = !strcmp(number, "self") ? thread_id() : pid;
        return attributes(v, pid, tid, name + 4);
    }
    if (!strncmp(name, "task", 4)) return task_directory(v, &p, name + 4);
    if (!strcmp(name, "uid_map")) return user_map_file(v, pid, USER_MAP_UID);
    if (!strcmp(name, "gid_map")) return user_map_file(v, pid, USER_MAP_GID);
    if (!strcmp(name, "setgroups")) return user_map_file(v, pid, USER_MAP_DENY_GROUPS);
    if (!strcmp(name, "oom_score_adj")) {
        v->st.st_mode = S_IFREG | 0644;
        v->oom_pid = pid;
        return 0;
    }
    if (!strcmp(name, "cgroup")) return cgroup_membership(v, pid);
    if (!strcmp(name, "status")) status(v, &p, pid);
    else if (!strcmp(name, "comm")) append_text(v, "%s\n", p.name);
    else if (!strcmp(name, "stat")) {
        /* Linux のフィールド 14・15 は USER_HZ、20 はスレッド数。 */
        append_text(v, "%d (%s) %c %d %d %d 0 -1 0 0 0 0 0 %lu %lu 0 0 20 0 %d",
                    pid, p.name, p.state, p.parent, p.group, p.sid,
                    p.user_ns / 10000000, p.kernel_ns / 10000000, p.threads);
        for (int i = 21; i <= 52; ++i) append_text(v, " 0");
        append_text(v, "\n");
    } else if (!strcmp(name, "mounts") || !strcmp(name, "mountinfo")) {
        v->mounts = true;
        v->mountinfo = !strcmp(name, "mountinfo");
        append_mounts(v);
    } else if (!strncmp(name, "fd", 2) && pid == process_id()) {
        return descriptors(v, name + 2, follow);
    } else if (!strcmp(name, "cwd") && pid == process_id()) {
        v->st.st_mode = S_IFLNK | 0777;
        append_text(v, "%s", working_directory());
    } else if (!strcmp(name, "cmdline") || !strcmp(name, "exe") ||
               (!strcmp(name, "maps") && pid == process_id())) {
        char text[LPRS_IMAGE_TEXT];
        int bytes = image_text(pid, text);
        if (bytes < 0) return bytes;
        if (!bytes || text[bytes - 1]) return -ENOENT;
        size_t path = strlen(text) + 1;
        if (!strcmp(name, "exe")) {
            v->st.st_mode = S_IFLNK | 0777;
            append_bytes(v, text, path - 1);
        } else if (!strcmp(name, "maps")) {
            append_image(v, text);
        } else if (p.state != 'Z') append_bytes(v, text + path, bytes - path);
    } else return -ENOENT;
    return v->error;
}
