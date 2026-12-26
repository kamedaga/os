#pragma once

#include "session_credentials.h"
#include "../../../kobox2/linux-sandbox/kobox/boot/fs_exec_attributes.h"
#include "../../filed/include/filed/client.h"

/* Supervisor だけが実行用ハンドルと変更後の資格情報を所有する。 */
struct executable {
    struct open_file file;
    struct fs_exec_attributes attributes;
    unsigned char *bytes;
    int memory;
    int rx_memory;
    unsigned rx_offset, rx_length;
    size_t length;
};

struct inherited_file;
struct exec_plan;
int stage_stream(struct exec_plan *, struct ipc_inbox *);
void release_files(struct inherited_file *files);
void take_file(struct inherited_file **files, struct ipc_inbox *request);

struct exec_plan {
    struct inherited_file *files;
    struct inherited_file *streams;
    struct inherited_file *last_stream;
    unsigned stream_count;
    /* #! をたどる間も元の inode と先頭行を保持する。 */
    struct exec_plan *script;
    unsigned depth;
    struct executable app;
    struct credentials *before;
    struct credentials *after;
    char path[FILE_PATH_MAX];
};

int exec_credentials(struct file_credentials *next, const struct fs_exec_attributes *file);
void discard_exec(struct exec_plan *plan);
void load_image(struct exec_plan **pending, struct credentials *caller,
                bool initial, int role, bool threaded, const struct lprs_path *input,
                struct ipc_inbox *box);

struct replacement {
    uint64_t blocked;
    int task;
    int port;
};

int start_replacement(struct exec_plan *plan, const struct lprs_start *start,
                      int args_fd, int names_fd, struct replacement *out);
