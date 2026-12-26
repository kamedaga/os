#pragma once
#include "descriptors.h"
#include <stdbool.h>
#include <sys/stat.h>

/* 起動時の標準端末だけは固定の番号を使う。 */
#define INITIAL_SLAVE "/dev/pts/0"
#define SLAVE_DIRECTORY "/dev/pts"
#define SLAVE_PREFIX SLAVE_DIRECTORY "/"

/* 読取り中にプロセスが消えても、開いた時点の内容を最後まで返す。
 * 位置だけは Linux の open file description に属し、dup と fork で共有する。 */
enum device { TEXT, DEV_NULL, DEV_ZERO, DEV_FULL, DEV_RANDOM, DEV_TTY, DEV_PTMX, DEV_TUN, DEV_DRM, DEV_INPUT, CGROUP };
struct virtual_file {
    char path[4096];
    struct stat st;
    char *data;
    size_t size, capacity;
    int error;
    enum device device;
    int attr, attr_pid, attr_tid;
    int oom_pid;
    int map_pid, map_kind;
    bool mounts, mountinfo, hostname;
    int alias;
    uint64_t cgroup_id;
    unsigned cgroup_kind;
};

#define CGROUP_ROOT "/sys/fs/cgroup"
bool cgroup_path(const char *);
int cgroup_lookup(struct virtual_file *);
int cgroup_watch(const char *path, uint64_t *id, uint64_t *sequence);
int cgroup_sequence(uint64_t id, uint64_t *sequence);
int cgroup_change(const char *, uint64_t anchor, int action);
int cgroup_membership(struct virtual_file *, int pid);
int cgroup_stat(const struct virtual_file *);
int cgroup_refresh(struct virtual_file *);
long cgroup_write_file(struct virtual_file *, const void *, size_t);

long tty_xattr(unsigned op, const struct terminal_ref *, const char *name, void *value, size_t size,
               unsigned flags);
long write_user_map(const struct virtual_file *, const void *, size_t);
long write_attribute(int attr, const void *data, size_t length);
void append_bytes(struct virtual_file *, const void *, size_t);
void append_text(struct virtual_file *, const char *, ...) __attribute__((format(printf,2,3)));
long backing_call(registers *);
void add_entry(struct virtual_file *, const char *, int);
int proc_lookup(struct virtual_file *, int follow);
void append_regions(struct virtual_file *, uintptr_t start, uintptr_t end, const char *);
void append_image(struct virtual_file *, const char *);
struct image_range {
    uintptr_t start, size;
    const char *name;
};
void append_areas(struct virtual_file *, struct image_range *, size_t);
int decimal(const char *);
int virtual_path(registers *, long *);
long virtual_io(struct description *, registers *);
void virtual_close(struct virtual_file *);
int file_limit(void);
long backing_stat(int dir, const char *path, int flags, struct stat *out);
const char *file_name(int);
int file_alias(int, int);
void append_mounts(struct virtual_file *);
int seat_path(const char *);
int seat_node(struct virtual_file *, int);
int input_node(struct virtual_file *, int follow);
int input_data_path(const char *);
int lookup_node(struct virtual_file *, int follow);
const char *working_directory(void);
int statistics(struct virtual_file *, const struct pacha_system_info *);
int resolve_path(int, const char *, char [4096]);
int selinux_mount(const char *path);
long path_statfs(const char *, void *);
