#pragma once
#include "descriptors.h"
#include <stdbool.h>
#include <sys/stat.h>

/* 各 Supervisor が一つの slave を公開する。制御端末を譲った後も同じ名前で参照できる。 */
#define PTY_SLAVE_PATH "/dev/pts/0"

/* 読取り中にプロセスが消えても、開いた時点の内容を最後まで返す。
 * 位置だけは Linux の open file description に属し、dup と fork で共有する。 */
enum device { TEXT, DEV_NULL, DEV_ZERO, DEV_FULL, DEV_RANDOM, DEV_TTY };
struct virtual_file {
    char path[4096];
    struct stat st;
    char *data;
    size_t size, capacity;
    int error;
    enum device device;
    int attr, attr_pid, attr_tid;
    int alias;
};

long tty_xattr(unsigned op, bool controlling, const char *name, void *value, size_t size,
               unsigned flags);
long write_attribute(int attr, const void *data, size_t length);
void append_bytes(struct virtual_file *, const void *, size_t);
void append_text(struct virtual_file *, const char *, ...) __attribute__((format(printf,2,3)));
long backing_call(registers *);
void add_entry(struct virtual_file *, const char *, int);
int proc_lookup(struct virtual_file *, int follow);
void append_regions(struct virtual_file *, uintptr_t start, uintptr_t end, const char *);
void append_image(struct virtual_file *, const char *);
void append_areas(struct virtual_file *);
int decimal(const char *);
int virtual_path(registers *, long *);
long virtual_io(struct description *, registers *);
void virtual_close(struct virtual_file *);
int file_limit(void);
long backing_stat(int dir, const char *path, int flags, struct stat *out);
const char *file_name(int);
int file_alias(int, int);
void append_mounts(struct virtual_file *);
int lookup_node(struct virtual_file *, int follow);
const char *working_directory(void);
int statistics(struct virtual_file *, const struct pacha_system_info *);
int resolve_path(int, const char *, char [4096]);
int selinux_mount(const char *path);
long path_statfs(const char *, void *);
